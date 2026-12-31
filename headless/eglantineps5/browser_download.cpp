// EglantinePS5 - A file that is behind a web page, downloaded to this console; see browser_download.h.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "browser_download.h"

#include "../app_name.h"
#include "../browser_download/fetch.h"
#include "../browser_download/link.h"
#include "../browser_download/protocol.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstring>
#include <random>
#include <set>
#include <utility>

#ifndef TR
#define TR(text) text // marks a text for the translations (pe/core/strings.hpp)
#endif

namespace Eden {
namespace {

using BrowserJobs::Job;
using Clock = std::chrono::steady_clock;

constexpr std::uint64_t kRewind = 64 * 1024;  // compared again before a download goes on
constexpr std::uint64_t kSpare = 64ull << 20; // left free on the drive
constexpr int kTries = 5;                     // in a row, without a byte in between
constexpr std::size_t kMostCandidates = 12;
constexpr int kMostProbes = 24;
constexpr std::size_t kMostHelper = 4u << 20;
#ifdef BROWSER_TEST_SECOND
constexpr int kSecond = BROWSER_TEST_SECOND; // the host test's seconds are shorter
#else
constexpr int kSecond = 1000;
#endif

void Log(const char* format, ...) __attribute__((format(printf, 1, 2)));
void Log(const char* format, ...) {
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    std::fprintf(stderr, "[Tengu] browser download: %s\n", text);
}

long long Since(Clock::time_point from) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - from).count();
}

void Wipe(std::string& text) {
    std::fill(text.begin(), text.end(), '\0');
    text.clear();
}

bool Begins(const std::string& text, const char* with) { return text.compare(0, std::strlen(with), with) == 0; }

std::string InAWhile(long seconds) {
    if (seconds <= 0) return "later";
    if (seconds < 90) return "in about a minute";
    if (seconds < 5400) return "in about " + std::to_string((seconds + 59) / 60) + " minutes";
    return "in about " + std::to_string((seconds + 3599) / 3600) + " hours";
}

// What a file's first bytes say it is; "" for none of the three.
std::string KindOf(const std::string& head) {
    if (Begins(head, "PK\3\4")) return "zip";
    if (Begins(head, "7z\xBC\xAF\x27\x1C")) return "7z";
    if (Begins(head, "Rar!\x1A\x07")) return "rar";
    return {};
}

bool Allows(const std::string& extensions, const std::string& kind) {
    return !kind.empty() && ("," + extensions + ",").find("," + kind + ",") != std::string::npos;
}

bool BeginsWithTag(const std::string& head) {
    const std::size_t first = head.find_first_not_of(" \r\n\t\xEF\xBB\xBF");
    return first != std::string::npos && head[first] == '<';
}

// The later pieces of a file cut up (x.7z.002) begin with nothing one could know.
bool IsLaterPiece(const std::string& name, const std::string& extensions) {
    int part = 0;
    return link_extension(name.c_str(), extensions.c_str(), &part) && part > 1 && link_digit(name.back());
}

// A name any drive takes, and that stays in its folder.
std::string SafeName(const std::string& name) {
    std::string safe;
    for (const char c : name)
        safe += static_cast<unsigned char>(c) < 32 || c == 127 || std::strchr("/\\:*?\"<>|", c) ? '_' : c;
    while (!safe.empty() && (safe.front() == '.' || safe.front() == ' ')) safe.erase(0, 1);
    while (!safe.empty() && (safe.back() == '.' || safe.back() == ' ')) safe.pop_back();
    if (safe.size() > 180) {
        const std::size_t dot = safe.rfind('.');
        const std::string end = dot != std::string::npos && safe.size() - dot <= 8 ? safe.substr(dot) : std::string{};
        std::size_t keep = 180 - end.size();
        while (keep > 0 && (static_cast<unsigned char>(safe[keep]) & 0xC0) == 0x80) --keep; // no half letter
        safe = safe.substr(0, keep) + end;
    }
    return safe.empty() ? "download" : safe;
}

std::string JobId() {
    std::uint64_t value = static_cast<std::uint64_t>(std::chrono::system_clock::now().time_since_epoch().count());
    try {
        std::random_device device;
        value ^= static_cast<std::uint64_t>(device()) << 32 | device();
    } catch (...) {
    }
    char text[24];
    std::snprintf(text, sizeof(text), "job-%016llx", static_cast<unsigned long long>(value));
    return text;
}

struct File {
    std::FILE* file = nullptr;
    ~File() { (void)Close(); }
    bool Close() {
        const bool good = !file || std::fclose(file) == 0;
        file = nullptr;
        return good;
    }
};

// A part opened to be written from `from` on, what was behind it cut off.
bool OpenAt(File& out, const std::string& path, std::uint64_t from) {
    (void)out.Close();
    out.file = std::fopen(path.c_str(), from > 0 ? "r+b" : "wb");
    if (!out.file || from == 0) return out.file != nullptr;
    return ::ftruncate(::fileno(out.file), static_cast<off_t>(from)) == 0 &&
           ::fseeko(out.file, static_cast<off_t>(from), SEEK_SET) == 0;
}

bool SendAll(int connection, const char* data, std::size_t size) {
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;
#endif
    while (size > 0) {
        const ssize_t now = ::send(connection, data, size, kFlags);
        if (now <= 0) return false;
        data += now;
        size -= static_cast<std::size_t>(now);
    }
    return true;
}

} // namespace

// ---- the connection to the helper ----------------------------------------------------------------

class BrowserDownload::Line {
public:
    ~Line() { (void)Close(); }

    // Sends the program to the loader. *program: whether there was one to send.
    bool Open(const std::string& helper, int port, bool* program) {
        std::string bytes;
        if (std::FILE* file = std::fopen(helper.c_str(), "rb")) {
            char buffer[16384];
            std::size_t got;
            while (bytes.size() <= kMostHelper && (got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) bytes.append(buffer, got);
            std::fclose(file);
        }
        *program = !bytes.empty() && bytes.size() <= kMostHelper;
        if (!*program) return false;
        socket_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (socket_ < 0) return false;
        const timeval limit{10, 0};
        (void)::setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
        (void)::setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
#ifdef SO_NOSIGPIPE
        const int on = 1;
        (void)::setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
        sockaddr_in at{};
#if defined(__FreeBSD__) || defined(__PROSPERO__)
        at.sin_len = sizeof(at);
#endif
        at.sin_family = AF_INET;
        at.sin_port = htons(static_cast<std::uint16_t>(port));
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const bool sent = ::connect(socket_, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0 &&
                          SendAll(socket_, bytes.data(), bytes.size());
        gone_ = !sent;
        return sent;
    }

    bool Say(const std::string& line) {
        const std::string text = line + "\n";
        return socket_ >= 0 && !gone_ && SendAll(socket_, text.data(), text.size());
    }

    // The next line; false when none came within `ms`, or never will (gone()).
    bool Hear(std::string* line, int ms) {
        for (;;) {
            if (const std::size_t end = waiting_.find('\n'); end != std::string::npos) {
                line->assign(waiting_, 0, end);
                waiting_.erase(0, end + 1);
                return true;
            }
            if (gone_ || socket_ < 0) return false;
            pollfd wait{socket_, POLLIN, 0};
            if (::poll(&wait, 1, ms) <= 0) return false;
            char buffer[4096];
            const ssize_t got = ::recv(socket_, buffer, sizeof(buffer), 0);
            if (got <= 0 || waiting_.size() > 64 * 1024) gone_ = true;
            else waiting_.append(buffer, static_cast<std::size_t>(got));
        }
    }

    // The helper exits; waited for, so that nothing of it is left. false when it did not.
    bool Close() {
        if (socket_ < 0) return true;
        (void)Say("bye");
        std::string line;
        for (int tenth = 0; tenth < 50 && !gone_; ++tenth) (void)Hear(&line, 100);
        ::close(socket_);
        socket_ = -1;
        Wipe(waiting_);
        return gone_;
    }
    bool gone() const { return gone_ && waiting_.find('\n') == std::string::npos; }

private:
    int socket_ = -1;
    bool gone_ = false;
    std::string waiting_;
};

// ---- the caller's side -----------------------------------------------------------------------------

BrowserDownload::~BrowserDownload() {
    stop_ = true;
    Join();
    Forget();
}

// The part of a download that was not paused on purpose goes with its page.
void BrowserDownload::Forget() {
    if (!Get().retry || job_id_.empty()) return;
    if (!BrowserJobs::Delete(want_.work_folder, job_id_)) Log("a job's folder could not be deleted");
    job_id_.clear();
    const std::lock_guard lock(lock_);
    status_.retry = false;
}

void BrowserDownload::Configure(Setup setup) { setup_ = std::move(setup); }

const char* BrowserDownload::Explain() {
    return TR("The PS5's browser opens the page. Do what the page asks for, such as a wait or a check that you are human, then "
           "press its download button. The browser may say that it cannot save the file. That is fine: " EDEN_APP_NAME " takes over "
           "and comes back by itself. To come back yourself, press the PS button and choose " EDEN_APP_NAME ". While this runs, "
           EDEN_APP_NAME " looks in the browser for the file's address, and for nothing else.");
}

bool BrowserDownload::UsesBrowser(const std::string& page) { return !Mega::IsMega(page); }

bool BrowserDownload::Busy() const {
    const State state = Get().state;
    return state == State::opening || state == State::waiting || state == State::returning || state == State::downloading;
}

std::vector<Job> BrowserDownload::CleanUp(const std::string& work_folder) {
    if (Busy() || Get().state == State::finished) return {};
    return BrowserJobs::Clean(work_folder, static_cast<std::int64_t>(std::time(nullptr)), Get().retry ? job_id_ : "");
}

bool BrowserDownload::DeletePaused(const std::string& work_folder, const std::string& id) {
    if (Busy() || Get().state == State::finished) return false;
    if (id == job_id_) {
        job_id_.clear();
        Set(State::idle);
    }
    return BrowserJobs::Delete(work_folder, id);
}

BrowserDownload::Status BrowserDownload::Get() const {
    const std::lock_guard lock(lock_);
    return status_;
}

void BrowserDownload::Set(State state) {
    const std::lock_guard lock(lock_);
    status_.state = state;
}

void BrowserDownload::Join() {
    if (running_) (void)pthread_join(thread_, nullptr);
    running_ = false;
}

bool BrowserDownload::Run(void (BrowserDownload::*work)()) {
    struct Call {
        BrowserDownload* self;
        void (BrowserDownload::*work)();
    };
    Join();
    stop_ = pause_ = reopen_ = false;
    auto call = std::make_unique<Call>(Call{this, work});
    pthread_attr_t attributes;
    bool made = pthread_attr_init(&attributes) == 0;
    if (made) {
        made = pthread_attr_setstacksize(&attributes, 1u << 20) == 0 &&
               pthread_create(&thread_, &attributes, [](void* user) -> void* {
                   const std::unique_ptr<Call> mine(static_cast<Call*>(user));
                   try {
                       (mine->self->*mine->work)();
                   } catch (const std::exception& error) {
                       Log("stopped: %s", error.what());
                       mine->self->Fail(Reason::write, "Something went wrong. Try again.");
                   }
                   return nullptr;
               }, call.get()) == 0;
        pthread_attr_destroy(&attributes);
    }
    running_ = made;
    if (made) (void)call.release();
    else Fail(Reason::write, "The download could not start. Try again.");
    return made;
}

bool BrowserDownload::Start(const Want& want) {
    if (Busy()) return false;
    Join();
    Forget();
    want_ = want;
    sources_.clear();
    job_id_.clear();
    {
        const std::lock_guard lock(lock_);
        status_ = {};
        status_.state = State::opening;
    }
    return Run(&BrowserDownload::Look);
}

bool BrowserDownload::Reopen() {
    if (Get().state != State::waiting) return false;
    reopen_ = true;
    return true;
}

bool BrowserDownload::Choose(std::size_t index) {
    {
        const std::lock_guard lock(lock_);
        const bool again = status_.state == State::failed && status_.retry;
        if ((status_.state != State::found && status_.state != State::paused && !again) || index >= sources_.size())
            return false;
        status_.retry = false;
        status_.state = State::downloading;
        status_.reason = Reason::none;
        status_.message.clear();
        status_.wait = 0;
        status_.received = 0;
        status_.size = status_.found[index].size;
        chosen_ = index;
    }
    return Run(&BrowserDownload::Load);
}

void BrowserDownload::Pause() {
    if (Get().state != State::downloading) return;
    pause_ = true;
    stop_ = true;
}

void BrowserDownload::Cancel() {
    if (Busy()) {
        pause_ = false;
        stop_ = true;
        return; // the thread cleans up and says "cancelled"
    }
    Join();
    // It may have ended just now; whatever there is of it goes.
    if (!job_id_.empty() && !BrowserJobs::Delete(want_.work_folder, job_id_)) Log("a job's folder could not be deleted");
    job_id_.clear();
    sources_.clear();
    const std::lock_guard lock(lock_);
    status_ = {};
    status_.state = State::cancelled;
}

void BrowserDownload::Done() {
    if (Get().state != State::finished) return;
    Join();
    if (!BrowserJobs::Delete(want_.work_folder, job_id_)) Log("the finished job's folder could not be deleted");
    job_id_.clear();
    sources_.clear();
    const std::lock_guard lock(lock_);
    status_ = {};
}

bool BrowserDownload::Again() {
    if (Get().state != State::finished) return false;
    Join();
    if (!BrowserJobs::Delete(want_.work_folder, job_id_)) Log("the finished job's folder could not be deleted");
    job_id_.clear();
    const std::lock_guard lock(lock_);
    status_.state = State::found;
    status_.file.clear();
    status_.received = 0;
    return true;
}

void BrowserDownload::Fail(Reason reason, const std::string& message, long wait) {
    const std::lock_guard lock(lock_);
    status_.state = stop_ ? State::cancelled : State::failed;
    status_.reason = stop_ ? Reason::none : reason;
    status_.message = stop_ ? std::string{} : message;
    status_.wait = stop_ ? 0 : wait;
    if (!stop_) Log("no file: %s", message.c_str());
}

bool BrowserDownload::Sleep(int ms) {
    for (int slept = 0; slept < ms && !stop_; slept += 100) (void)::usleep(100000);
    return !stop_;
}

bool BrowserDownload::Roomy(std::uint64_t bytes) const {
    struct statvfs info {};
    if (statvfs(want_.work_folder.c_str(), &info) != 0 || info.f_frsize == 0 || info.f_blocks == 0) return true; // unknown
    return static_cast<std::uint64_t>(info.f_bavail) * info.f_frsize >= bytes + kSpare;
}

// ---- what is behind an address ---------------------------------------------------------------------

struct BrowserDownload::Probed {
    enum class Is : std::uint8_t { archive, page, refused, form, gone, forbidden, other, too_large, silent };
    Is is = Is::silent;
    Source source;
    Candidate candidate;
};

// Asks for the first bytes only: an archive's say what it is, and a page is told apart from it.
BrowserDownload::Probed BrowserDownload::Probe(const std::string& url) {
    struct Asked {
        BrowserDownload* self;
        std::string head;
    } asked{this, {}};
    fetch_answer answer;
    fetch_request request{};
    request.url = url.c_str();
    request.range = 1;
    request.to = 63;
    request.timeout_ms = 20000;
    request.user = &asked;
    request.sink = [](void* user, const void* data, size_t size) -> int {
        auto& to = static_cast<Asked*>(user)->head;
        to.append(static_cast<const char*>(data), std::min<std::size_t>(size, 64 - to.size()));
        return to.size() < 64; // a server that sends the whole file is left here
    };
    request.stop = [](void* user) -> int { return static_cast<Asked*>(user)->self->stop_ ? 1 : 0; };
    const int end = fetch_run(&request, &answer);

    Probed probed;
    using Is = Probed::Is;
    Candidate& candidate = probed.candidate;
    link_parts parts;
    char said[LINK_NAME] = "";
    candidate.host = answer.host;
    if (link_split(url.c_str(), &parts)) {
        (void)link_name(url.c_str(), &parts, said, sizeof(said));
        if (candidate.host.empty()) candidate.host = parts.host;
    }
    // The server's own word first, then the link's, then the address it led to.
    std::string name = answer.name;
    int part = 0;
    for (const char* other : {static_cast<const char*>(said), static_cast<const char*>(answer.url_name)})
        if (name.empty() && link_extension(other, want_.extensions.c_str(), &part)) name = other;
    if (name.empty()) name = said[0] ? said : "download";
    const std::string kind = KindOf(asked.head);
    const bool page = std::strcmp(answer.type, "text/html") == 0 || std::strcmp(answer.type, "application/xhtml+xml") == 0 ||
                      BeginsWithTag(asked.head);
    const bool known = link_extension(name.c_str(), want_.extensions.c_str(), &part) != 0;
    if (end == FETCH_FORBIDDEN || end == FETCH_REDIRECTS) probed.is = Is::forbidden;
    else if (answer.status == 0 || (end != FETCH_DONE && asked.head.size() < 64)) probed.is = Is::silent;
    else if (answer.status == 401 || answer.status == 403 || answer.status == 429) probed.is = Is::refused;
    else if (answer.status == 405) probed.is = Is::form;
    else if (answer.status == 404 || answer.status == 410) probed.is = Is::gone;
    else if (answer.status != 200 && answer.status != 206) probed.is = Is::other;
    else if (page && kind.empty()) probed.is = Is::page;
    else if (!Allows(want_.extensions, kind) && !IsLaterPiece(name, want_.extensions)) probed.is = Is::other;
    else if (answer.total > want_.max_bytes) probed.is = Is::too_large;
    else {
        probed.is = Is::archive;
        if (!known) name += "." + kind;
    }
    candidate.name = SafeName(name);
    candidate.size = answer.total;
    candidate.part = part;
    candidate.expected = !want_.file_name.empty() && link_same_name(candidate.name.c_str(), want_.file_name.c_str());
    probed.source.url = url;
    probed.source.etag = answer.etag;
    static const char* const kNames[] = {"an archive", "a web page", "refused", "wants a form", "gone",
                                         "a forbidden address", "something else", "too large", "no answer"};
    Log("%s: %s (HTTP %d, %s, %llu bytes) is %s", candidate.host.c_str(), candidate.name.c_str(), answer.status, answer.type,
        static_cast<unsigned long long>(answer.total), kNames[static_cast<int>(probed.is)]);
    return probed;
}

void BrowserDownload::Add(const Probed& probed) {
    const std::lock_guard lock(lock_);
    for (const Candidate& known : status_.found)
        if (known.name == probed.candidate.name && known.size == probed.candidate.size && known.host == probed.candidate.host) return;
    if (status_.found.size() >= kMostCandidates) return;
    status_.found.push_back(probed.candidate);
    sources_.push_back(probed.source);
}

// ---- looking for the file --------------------------------------------------------------------------

void BrowserDownload::Look() {
    (void)BrowserJobs::Clean(want_.work_folder, static_cast<std::int64_t>(std::time(nullptr)));
    if (const Mega::Link mega = Mega::Parse(want_.page); mega.kind != Mega::Link::Kind::none) return LookAtMega(mega);
    link_parts parts;
    if (!link_split(want_.page.c_str(), &parts) || !link_public_host(parts.host))
        return Fail(Reason::bad_page, "This is not the address of a secure page on the internet.");
    // Many "pages" are the file: then no browser is needed.
    Probed page = Probe(want_.page);
    if (stop_) return Fail(Reason::none, {});
    if (page.is == Probed::Is::archive) {
        page.candidate.own_site = true;
        Add(page);
        return Set(State::found);
    }
    if (page.is == Probed::Is::too_large) return Fail(Reason::too_large, "This file is larger than allowed.");
    if (page.is == Probed::Is::gone) return Fail(Reason::gone, "The page is not there any more.");
    LookInBrowser(parts.host);
}

void BrowserDownload::LookInBrowser(const std::string& host) {
    using Is = Probed::Is;
    Line line;
    std::string text;
    bool program = false;
    if (!line.Open(setup_.helper, setup_.loader_port, &program))
        return Fail(Reason::no_loader, !program ? "The browser's helper program is missing from the app's folder. Install " EDEN_APP_NAME " again." :
                                                  "This needs the console's ELF loader (port " + std::to_string(setup_.loader_port) +
                                                      "), and it does not answer. Load it and try again, or use a phone or a PC.");
    std::string name = want_.file_name;
    for (char& c : name)
        if (static_cast<unsigned char>(c) < 32) c = ' ';
    if (name.size() >= LINK_NAME) name.clear();
    (void)(line.Say(BROWSER_HELLO) && (name.empty() || line.Say("name " + name)) && line.Say("extensions " + want_.extensions) &&
           line.Say("app " + std::to_string(::getpid())) && line.Say("seconds " + std::to_string(want_.seconds > 0 ? std::min(want_.seconds, BROWSER_LONG) : BROWSER_SECONDS)) && line.Say("go"));
    // It remembers the links that are there already; only then the page may be opened.
    bool armed = false;
    for (int waited = 0; waited < 400 && !armed && !line.gone() && !stop_; ++waited)
        while (!armed && line.Hear(&text, 100)) {
            armed = Begins(text, "armed ");
            if (Begins(text, "note ")) Log("helper: %s", text.c_str() + 5);
        }
    if (stop_) return Fail(Reason::none, {});
    if (!armed) return Fail(Reason::no_loader, "The console's ELF loader did not start the browser's helper. Try again.");
    const auto open = [this] {
        const std::string first = want_.first ? want_.first() : std::string{};
        return setup_.open && setup_.open(first.empty() ? want_.page : first);
    };
    if (!open())
        return Fail(Reason::not_opened, "The PS5's browser did not open. Use a phone or a PC.");
    Set(State::waiting);
    Log("the page on %s is open", host.c_str());

    const std::string site = link_site(host.c_str());
    const Clock::time_point opened = Clock::now();
    Clock::time_point good_at{}, refused_at{}, back_at{}, front_asked{};
    bool good = false, refused = false, back = false, behind = false, watching = false, built = false;
    int passes_good = 0, passes_back = 0, passes_refused = 0, probes = 0, quiet = 0;
    std::set<Is> seen;
    std::string over;
    std::vector<Probed> weak;
    while (!stop_ && over.empty()) {
        Wipe(text);
        if (line.Hear(&text, 200)) quiet = 0;
        // Counted in waits, not by the clock: the console may have stood this app still for a while.
        else if (line.gone() || ++quiet > 100) {
            over = "helper";
            break;
        }
        if (Begins(text, "found ") && probes < kMostProbes) {
            ++probes;
            const std::string url = text.substr(6);
            link_parts parts;
            // Checked again here: the helper is not taken at its word.
            if (link_kind_of(url.c_str(), want_.extensions.c_str(), static_cast<std::int64_t>(std::time(nullptr))) != LINK_NOT &&
                link_split(url.c_str(), &parts)) {
                Probed probed = Probe(url);
                probed.candidate.own_site = link_own_files(site.c_str(), parts.host) || link_nameless(url.c_str(), &parts);
                const bool strong = want_.file_name.empty() ? probed.candidate.own_site : probed.candidate.expected;
                if (probed.is != Is::archive) {
                    seen.insert(probed.is);
                    if (strong && probed.is == Is::refused && !refused) {
                        refused = true;
                        refused_at = Clock::now();
                    }
                } else if (strong) {
                    Add(probed);
                    if (!good) good_at = Clock::now();
                    good = true;
                } else {
                    weak.push_back(probed); // from elsewhere, perhaps an advertisement: it ends no wait
                }
            }
        } else if (text == "watching") {
            watching = true;
        } else if (text == "built") {
            built = true;
            const std::lock_guard lock(lock_);
            status_.builds_file = true;
        } else if (Begins(text, "pass ")) {
            passes_good += good;
            passes_back += back;
            passes_refused += refused;
        } else if (Begins(text, "nothing ")) {
            over = text.substr(8);
        } else if (Begins(text, "note ")) {
            Log("helper: %s", text.c_str() + 5);
        }

        if (reopen_.exchange(false)) {
            back = false;
            (void)open();
        }
        if (setup_.front && Since(front_asked) >= 500) {
            front_asked = Clock::now();
            const int front = setup_.front();
            if (front == 0) {
                behind = true;
                back = false;
            } else if (front == 1 && behind && !back) {
                back = true;
                back_at = Clock::now();
                passes_back = 0;
            }
        }
        // Once more through all of the browser's memory, for a second file; then it is enough.
        if (good && (passes_good >= 2 || Since(good_at) > 12 * kSecond)) break;
        if (good || !over.empty()) continue;
        if (back && Since(back_at) > 3 * kSecond && (passes_back >= 2 || Since(back_at) > 15 * kSecond)) over = "back";
        else if (refused && passes_refused >= 2 && Since(refused_at) > 8 * kSecond) over = "refused";
        else if (!watching && Since(opened) > 30 * kSecond) over = "unseen";
    }
    // The addresses are read and tried by now: nothing below needs the page.
    Set(State::returning);
    Return(line, behind);
    if (!line.Close()) Log("the helper did not say goodbye");
    if (stop_) {
        sources_.clear();
        const std::lock_guard lock(lock_);
        status_.found.clear();
        status_.state = State::cancelled;
        return;
    }
    if (!good)
        for (const Probed& probed : weak) Add(probed);
    if (!sources_.empty()) return Set(State::found);

    Log("the watching ended: %s", over.c_str());
    if (over == "helper") return Fail(Reason::not_opened, "The browser's helper stopped answering. Try again.");
    if (over == "unseen" || over == "twice" || over == "unreadable")
        return Fail(Reason::not_opened, "The PS5's browser could not be watched. Use a phone or a PC.");
    if (seen.count(Is::too_large)) return Fail(Reason::too_large, "This file is larger than allowed.");
    if (seen.count(Is::refused))
        return Fail(Reason::needs_browser, "This site gives the file only to a browser that is signed in there, so it cannot be "
                                           "downloaded here. Use a phone or a PC.");
    if (seen.count(Is::form))
        return Fail(Reason::needs_browser, "This site sends the file through a form, so it cannot be downloaded here. Use a phone or a PC.");
    if (built)
        return Fail(Reason::built_in_page, "This page makes the file inside the browser, so it cannot be downloaded here. Use a phone or a PC.");
    if (seen.count(Is::gone)) return Fail(Reason::gone, "The file's link had run out. Try again.");
    if (seen.count(Is::silent)) return Fail(Reason::network, "The file's server did not answer. Try again later.");
    if (seen.count(Is::other)) return Fail(Reason::not_archive, "What the page gives is not a zip, 7z or rar file.");
    if (over == "back") return Fail(Reason::nothing, "No download was seen on the page. Press its download button before you come back.");
    Fail(Reason::timed_out, "No download was seen on the page in time. Try again, or use a phone or a PC.");
}

// The browser away and the launcher in front: one way after the other until it is.
void BrowserDownload::Return(Line& line, bool seen_behind) {
    const auto front = [&] { return setup_.front ? setup_.front() : -1; };
    bool there = false, closed = false;
    for (int way = 1; way <= 3 && !line.gone(); ++way) {
        if (!line.Say("back " + std::to_string(way))) break;
        std::string text;
        for (int waited = 0; waited < 80 && !line.gone() && !Begins(text, "did "); ++waited) {
            Wipe(text);
            (void)line.Hear(&text, 100);
        }
        if (way == 1) closed = Begins(text, "did 1 0 ");
        for (int tenth = 0; tenth < 25 && !(there = front() == 1); ++tenth) (void)::usleep(100000);
        Log("back, way %d: %s; the launcher is %s", way, Begins(text, "did ") ? text.c_str() + 4 : "no answer",
            there ? "in front" : front() == 0 ? "behind" : "somewhere, the console does not say");
        if (there && seen_behind) break;
        // The console never told the launcher was behind, so it cannot tell that it is back: with the
        // browser closed that is as good as it gets.
        if (closed && (!seen_behind || front() < 0)) {
            there = true;
            break;
        }
    }
    const std::lock_guard lock(lock_);
    status_.by_hand = !there;
}

// ---- Mega ------------------------------------------------------------------------------------------

// The answer's text; "" when none came. A refusal by HTTP is put in Mega's own numbers.
std::string BrowserDownload::AskMega(const Mega::Link& link, const std::string& question) {
    static std::atomic<std::uint32_t> sequence{static_cast<std::uint32_t>(std::time(nullptr)) & 0xffffff};
    struct Asked {
        BrowserDownload* self;
        std::string body;
    };
    for (int again = 0; again < 4; ++again) {
        if (again > 0 && !Sleep((1 << again) * kSecond / 2)) return {};
        Asked asked{this, {}};
        const std::string url = Mega::ApiUrl(link, ++sequence);
        fetch_answer answer;
        fetch_request request{};
        request.url = url.c_str();
        request.body = question.c_str();
        request.timeout_ms = 30000;
        request.user = &asked;
        request.sink = [](void* user, const void* data, size_t size) -> int {
            auto& to = static_cast<Asked*>(user)->body;
            to.append(static_cast<const char*>(data), size);
            return to.size() <= (16u << 20);
        };
        request.stop = [](void* user) -> int { return static_cast<Asked*>(user)->self->stop_ ? 1 : 0; };
        const int end = fetch_run(&request, &answer);
        Log("Mega's API: HTTP %d, %zu bytes", answer.status, asked.body.size());
        if (stop_) return {};
        if (answer.status == 509) return "-17";
        if (end != FETCH_DONE || answer.status >= 500) continue;
        if (answer.status != 200) return "?"; // among others 402: Mega wants a proof of work first
        std::string number = asked.body;
        if (number.size() > 2 && number.front() == '[' && number.back() == ']') number = number.substr(1, number.size() - 2);
        const bool busy = number == "-3" || number == "-4" || number == "-6";
        if (!busy || again == 3) return asked.body;
    }
    return {};
}

static std::pair<BrowserDownload::Reason, std::string> Said(Mega::Trouble trouble, long wait) {
    using Reason = BrowserDownload::Reason;
    switch (trouble) {
    case Mega::Trouble::limit: return {Reason::limit, "Mega's transfer limit is reached. It can be tried again " + InAWhile(wait) + "."};
    case Mega::Trouble::gone: return {Reason::gone, "Mega does not have this file any more."};
    case Mega::Trouble::blocked: return {Reason::gone, "Mega has blocked this link."};
    case Mega::Trouble::key: return {Reason::bad_page, "This Mega link's key does not open the file. The link is not whole."};
    case Mega::Trouble::again: return {Reason::network, "Mega is busy. Try again later."};
    default: return {Reason::network, "Mega gave an answer this version does not understand. Use a phone or a PC."};
    }
}

void BrowserDownload::LookAtMega(const Mega::Link& link) {
    if (link.kind == Mega::Link::Kind::broken)
        return Fail(Reason::bad_page, "This Mega link is not whole: the part behind # is its key.");
    const bool folder = link.kind == Mega::Link::Kind::folder;
    const std::string body = AskMega(link, folder ? Mega::AskFolder() : Mega::AskFile(link, {}));
    if (stop_) return Fail(Reason::none, {});
    if (body.empty()) return Fail(Reason::network, "Mega did not answer. Try again later.");
    std::vector<Mega::File> files;
    int error = 0;
    long wait = 0;
    if (folder) {
        error = Mega::ReadFolder(body, link, &files);
    } else {
        const Mega::Answer answer = Mega::ReadFile(body, link.file_key);
        error = answer.error;
        wait = answer.wait;
        files.push_back({{}, answer.name, answer.size, link.file_key});
    }
    if (error != 0) {
        Log("Mega's answer: %d", error);
        const auto [reason, message] = Said(Mega::Meaning(error), wait);
        return Fail(reason, message, wait);
    }
    bool large = false;
    std::vector<Candidate> found;
    for (const Mega::File& file : files) {
        int part = 0;
        if (!link_extension(file.name.c_str(), want_.extensions.c_str(), &part)) continue;
        if (file.size > want_.max_bytes) {
            large = true;
            continue;
        }
        const bool expected = !want_.file_name.empty() && link_same_name(file.name.c_str(), want_.file_name.c_str());
        found.push_back({"mega.nz", SafeName(file.name), file.size, part, expected, true});
        Source source;
        source.mega = true;
        source.file = file;
        sources_.push_back(source);
    }
    if (found.empty()) {
        if (large) return Fail(Reason::too_large, "This file is larger than allowed.");
        return Fail(Reason::not_archive, folder ? "There is no zip, 7z or rar file in this Mega folder." :
                                                  "This Mega file is not a zip, 7z or rar file.");
    }
    const std::lock_guard lock(lock_);
    status_.found = std::move(found); // all of a folder's: the player picks
    status_.state = State::found;
}

// ---- the download ----------------------------------------------------------------------------------

// Ended before the file was whole: kept when it can go on later, else gone.
void BrowserDownload::Stopped(Job& job, Reason reason, const std::string& message, long wait) {
    const bool cancelled = stop_ && !pause_;
    // Only a deliberate pause is kept on disk. What a dropped connection (or a limit, or a link
    // that ran out) left stays for another try while the page is open.
    const bool pausing = !cancelled && pause_;
    const bool retry = !cancelled && !pause_ &&
                       (reason == Reason::network || reason == Reason::limit || reason == Reason::gone);
    job.paused = pausing && job.done > 0;
    const bool kept = job.done > 0 && (pausing || retry) && BrowserJobs::Save(want_.work_folder, job);
    if (!kept) {
        if (!BrowserJobs::Delete(want_.work_folder, job.id)) Log("a job's folder could not be deleted");
        job_id_.clear();
    }
    const std::lock_guard lock(lock_);
    // Paused before the first byte: nothing is kept, and choosing again begins anew.
    status_.state = cancelled ? State::cancelled : pause_ ? State::paused : State::failed;
    status_.retry = retry;
    status_.reason = stop_ ? Reason::none : reason;
    status_.message = stop_ ? std::string{} : message;
    status_.wait = stop_ ? 0 : wait;
    status_.received = kept ? job.done : 0;
    Log("%s: %s at %llu bytes%s%s", job.name.c_str(), cancelled ? "cancelled" : job.paused ? "paused" : "ended",
        static_cast<unsigned long long>(job.done), status_.message.empty() ? "" : ": ", status_.message.c_str());
}

void BrowserDownload::Finish(Job& job) {
    const std::string part = BrowserJobs::PartPath(want_.work_folder, job);
    std::string head(64, '\0');
    {
        File in;
        in.file = std::fopen(part.c_str(), "rb");
        head.resize(in.file ? std::fread(head.data(), 1, head.size(), in.file) : 0);
    }
    if (!Allows(want_.extensions, KindOf(head)) && !IsLaterPiece(job.name, want_.extensions)) {
        job.done = 0;
        return Stopped(job, Reason::not_archive, "What arrived is not a zip, 7z or rar file. It was deleted.");
    }
    const bool taken = job.name == "state.txt" || job.name == "file.part";
    const std::string path = BrowserJobs::Folder(want_.work_folder, job) + "/" + (taken ? "_" : "") + job.name;
    if (std::rename(part.c_str(), path.c_str()) != 0) {
        job.done = 0;
        return Stopped(job, Reason::write, "The file could not be written.");
    }
    const std::lock_guard lock(lock_);
    status_.state = State::finished;
    status_.file = path;
    status_.received = status_.size = job.done;
    Log("%s from %s is whole, %llu bytes", job.name.c_str(), job.host.c_str(), static_cast<unsigned long long>(job.done));
}

void BrowserDownload::Load() {
    const Source source = sources_[chosen_];
    const Candidate candidate = Get().found[chosen_];
    const std::uint64_t page = link_print(want_.page.c_str());
    const auto same = [&](const Job& kept) {
        return kept.page == page && kept.name == candidate.name && kept.size == candidate.size &&
               kept.kind == (source.mega ? "mega" : "https");
    };
    Job job;
    // The one being tried again, then the paused ones.
    if (!job_id_.empty() && BrowserJobs::Load(want_.work_folder, job_id_, &job) && !same(job)) job = {};
    if (!same(job)) job = {};
    for (const Job& kept : BrowserJobs::Clean(want_.work_folder, static_cast<std::int64_t>(std::time(nullptr)), job.id))
        if (job.id.empty() && same(kept)) job = kept;
    if (job.id.empty()) {
        job.id = JobId();
        job.name = candidate.name;
        job.host = candidate.host;
        job.tag = want_.tag;
        job.kind = source.mega ? "mega" : "https";
        job.page = page;
        job.size = candidate.size;
        job.etag = source.etag;
    }
    job.paused = false;
    job_id_ = job.id;
    if (!BrowserJobs::MakeRoot(want_.work_folder) ||
        (::mkdir(BrowserJobs::Folder(want_.work_folder, job).c_str(), 0777) != 0 && errno != EEXIST) ||
        !BrowserJobs::Save(want_.work_folder, job)) {
        job.done = 0;
        return Stopped(job, Reason::write, "The download's folder could not be written.");
    }
    const std::uint64_t missing = job.size > job.done ? job.size - job.done : 0;
    if (!Roomy(missing))
        return Stopped(job, Reason::no_space, "There is not enough free space: " + std::to_string((missing + kSpare) >> 20) + " MB are needed.");
    source.mega ? LoadMega(source, job) : LoadPlain(source, job);
}

void BrowserDownload::LoadPlain(const Source& source, Job& job) {
    struct Transfer {
        BrowserDownload* self;
        Job* job;
        File out;
        std::string tail; // what the file ends with, compared with what comes again
        std::size_t compared = 0;
        std::uint64_t start = 0;
        bool again = false, page = false, large = false, full = false, moved = false;
        int status = 0;
    };
    const std::string path = BrowserJobs::PartPath(want_.work_folder, job);
    for (int tries = 0; tries < kTries;) {
        if (tries > 0 && !Sleep((1 << tries) * kSecond)) return Stopped(job, Reason::none, {});
        Transfer t{this, &job, {}, {}};
        if (job.done > 0) {
            t.start = job.done > kRewind ? job.done - kRewind : 0;
            t.tail.resize(static_cast<std::size_t>(job.done - t.start));
            File in;
            in.file = std::fopen(path.c_str(), "rb");
            if (!in.file || ::fseeko(in.file, static_cast<off_t>(t.start), SEEK_SET) != 0 ||
                std::fread(t.tail.data(), 1, t.tail.size(), in.file) != t.tail.size()) {
                job.done = t.start = 0;
                t.tail.clear();
            }
        }
        if (!OpenAt(t.out, path, job.done)) {
            job.done = 0;
            return Stopped(job, Reason::write, "The file could not be written.");
        }
        fetch_answer answer;
        fetch_request request{};
        request.url = source.url.c_str();
        request.range = job.done > 0;
        request.from = t.start;
        request.user = &t;
        request.begin = [](void* user, const fetch_answer* a) -> int {
            auto& t = *static_cast<Transfer*>(user);
            Job& job = *t.job;
            t.status = a->status;
            if (a->status != 200 && a->status != 206) return 0;
            t.page = std::strcmp(a->type, "text/html") == 0;
            if (t.page) return 0;
            const bool other = (job.size != 0 && a->total != 0 && a->total != job.size) ||
                               (!job.etag.empty() && a->etag[0] != '\0' && job.etag != a->etag);
            // Another file by now, or a server that does not go on: from the start.
            t.again = job.done > 0 && (other || !a->partial || a->from != t.start);
            if (other) {
                job.size = a->total;
                job.etag = a->etag;
            }
            if (job.size == 0) job.size = a->total;
            t.large = a->total > t.self->want_.max_bytes;
            const std::lock_guard lock(t.self->lock_);
            t.self->status_.size = job.size;
            return !t.large && !t.again;
        };
        request.sink = [](void* user, const void* data, size_t size) -> int {
            auto& t = *static_cast<Transfer*>(user);
            const char* from = static_cast<const char*>(data);
            if (t.compared < t.tail.size()) {
                const std::size_t now = std::min(size, t.tail.size() - t.compared);
                t.again = std::memcmp(from, t.tail.data() + t.compared, now) != 0;
                if (t.again) return 0;
                t.compared += now;
                from += now;
                size -= now;
            }
            if (size == 0) return 1;
            t.large = t.job->done + size > t.self->want_.max_bytes;
            if (t.large) return 0;
            t.full = std::fwrite(from, 1, size, t.out.file) != size;
            if (t.full) return 0;
            t.job->done += size;
            t.moved = true;
            const std::lock_guard lock(t.self->lock_);
            t.self->status_.received = t.job->done;
            return 1;
        };
        request.stop = [](void* user) -> int { return static_cast<Transfer*>(user)->self->stop_ ? 1 : 0; };
        const int end = fetch_run(&request, &answer);
        if (!t.out.Close() || t.full) {
            job.done = 0;
            return Stopped(job, Roomy(0) ? Reason::write : Reason::no_space, "The file could not be written. The drive may be full.");
        }
        if (stop_) return Stopped(job, Reason::none, {});
        if (t.large) return Stopped(job, Reason::too_large, "This file is larger than allowed.");
        if (t.again || t.status == 416) {
            job.done = 0;
            ++tries;
            continue;
        }
        if (t.page || t.status == 401 || t.status == 403 || t.status == 404 || t.status == 410)
            return job.done > 0 ? Stopped(job, Reason::gone, "The file's link has run out. Open the page again to go on.") :
                                  Stopped(job, Reason::needs_browser, "The file's link works only in the browser, or only once. Use a phone or a PC.");
        if (end == FETCH_FORBIDDEN || end == FETCH_REDIRECTS)
            return Stopped(job, Reason::needs_browser, "The file's server sent the download to an address that is not allowed.");
        if (end == FETCH_DONE && (t.status == 200 || t.status == 206) && (job.size == 0 || job.done == job.size)) return Finish(job);
        tries = t.moved ? 1 : tries + 1;
        Log("%s: broke off at %llu bytes (HTTP %d, end %d)", job.name.c_str(), static_cast<unsigned long long>(job.done), t.status, end);
    }
    Stopped(job, Reason::network, "The connection broke off. Try again to go on.");
}

void BrowserDownload::LoadMega(const Source& source, Job& job) {
    struct Transfer {
        BrowserDownload* self;
        Job* job;
        Mega::Decryptor* open;
        File out;
        std::uint64_t at;
        std::vector<std::uint8_t> plain;
        bool full = false, wrong = false, moved = false;
        int status = 0;
    };
    const Mega::Link link = Mega::Parse(want_.page);
    const std::string path = BrowserJobs::PartPath(want_.work_folder, job);
    for (int tries = 0; tries < kTries;) {
        if (tries > 0 && !Sleep((1 << tries) * kSecond)) return Stopped(job, Reason::none, {});
        // The file's address holds for a while only: asked for each time.
        const std::string body = AskMega(link, Mega::AskFile(link, source.file.node));
        if (stop_) return Stopped(job, Reason::none, {});
        if (body.empty()) {
            ++tries;
            continue;
        }
        const Mega::Answer where = Mega::ReadFile(body, source.file.key);
        if (where.error != 0) {
            Log("Mega's answer: %d", where.error);
            const auto [reason, message] = Said(Mega::Meaning(where.error), where.wait);
            return Stopped(job, reason, message, where.wait);
        }
        if (where.size != job.size) {
            job.done = 0;
            return Stopped(job, Reason::gone, "The file on Mega is another one by now. Open the link again.");
        }
        Mega::Decryptor open(source.file.key);
        if (job.done > 0 && !open.GoOn(job.done, job.mark)) {
            job.done = 0;
            (void)open.GoOn(0, std::string(32, '0'));
        }
        Transfer t{this, &job, &open, {}, job.done, {}};
        if (!OpenAt(t.out, path, job.done)) {
            job.done = 0;
            return Stopped(job, Reason::write, "The file could not be written.");
        }
        // A part is asked for in the address itself, as Mega's own clients do.
        const std::string url = where.url + (job.done > 0 ? "/" + std::to_string(job.done) + "-" + std::to_string(job.size - 1) : "");
        fetch_answer answer;
        fetch_request request{};
        request.url = url.c_str();
        request.user = &t;
        request.begin = [](void* user, const fetch_answer* a) -> int {
            auto& t = *static_cast<Transfer*>(user);
            t.status = a->status;
            // Part or whole, it has to be as long as what is missing.
            const bool fine = a->status == 200 || a->status == 206;
            t.wrong = fine && a->length != 0 && a->length != t.job->size - t.at;
            return fine && !t.wrong;
        };
        request.sink = [](void* user, const void* data, size_t size) -> int {
            auto& t = *static_cast<Transfer*>(user);
            t.wrong = size > t.job->size - t.at;
            if (t.wrong) return 0;
            const auto* from = static_cast<const std::uint8_t*>(data);
            t.plain.assign(from, from + size);
            t.full = !t.open->Feed(t.plain.data(), size) || std::fwrite(t.plain.data(), 1, size, t.out.file) != size;
            if (t.full) return 0;
            t.at += size;
            t.moved = true;
            const std::lock_guard lock(t.self->lock_);
            t.self->status_.received = t.at;
            return 1;
        };
        request.stop = [](void* user) -> int { return static_cast<Transfer*>(user)->self->stop_ ? 1 : 0; };
        const int end = fetch_run(&request, &answer);
        if (!t.out.Close() || t.full) {
            job.done = 0;
            return Stopped(job, Roomy(0) ? Reason::write : Reason::no_space, "The file could not be written. The drive may be full.");
        }
        if (end == FETCH_DONE && t.at == job.size && (t.status == 200 || t.status == 206)) {
            job.done = job.size;
            if (open.Whole()) return Finish(job);
            job.done = 0;
            return Stopped(job, Reason::damaged, "The file arrived damaged: its checksum is wrong. It was deleted. Try again.");
        }
        // To go on from: only whole pieces, whose checksum is known.
        job.done = open.border();
        job.mark = open.mark();
        if (stop_) return Stopped(job, Reason::none, {});
        if (t.status == 509)
            return Stopped(job, Reason::limit, "Mega's transfer limit is reached. It can be tried again " + InAWhile(answer.limit_left) + ".",
                           answer.limit_left);
        if (end == FETCH_FORBIDDEN) {
            job.done = 0;
            return Stopped(job, Reason::network, "Mega gave an address that is not secure. Use a phone or a PC.");
        }
        if (t.wrong) job.done = 0; // a server that does not go on: from the start
        tries = t.moved && !t.wrong ? 1 : tries + 1;
        Log("%s: broke off at %llu bytes (HTTP %d, end %d)", job.name.c_str(), static_cast<unsigned long long>(t.at), t.status, end);
    }
    Stopped(job, Reason::network, "The connection broke off. Try again to go on.");
}

} // namespace Eden
