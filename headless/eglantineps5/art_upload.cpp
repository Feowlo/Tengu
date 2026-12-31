// EglantinePS5 - A picture sent to the console from a phone or a PC; see art_upload.h.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "art_upload.h"
#include "../app_name.h"
#include "../page_helper/page_protocol.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <utility>

namespace Eden {

void WipeText(std::string& text) {
    text.resize(text.capacity());
    volatile char* wipe = text.data();
    for (std::size_t i = 0; i < text.size(); ++i) wipe[i] = 0;
    text.clear();
}

// One browser's connection: straight from the socket, or through the helper.
class PageLink {
public:
    virtual ~PageLink() = default;
    // What the browser sent next; 0 when nothing more comes (it closed, went quiet, or the page closes).
    virtual std::size_t Read(char* data, std::size_t size) = 0;
    virtual bool Write(const std::string& data) = 0;
};

namespace {

constexpr int kFirstPort = 47815; // a few tried in turn: another app may hold one
constexpr int kPorts = 8;
constexpr std::size_t kMaxHeader = 16 * 1024;
constexpr int kQuietMs = 20000;        // a browser that stopped sending
constexpr int kHelperStartMs = 10000;  // the loader starting the helper
constexpr int kHelperQuietMs = 40000;  // the helper gives a quiet browser up after 20 s
constexpr std::size_t kMaxHelper = 4u << 20;

void Log(const char* format, const std::string& a = {}, const std::string& b = {}) {
    std::fprintf(stderr, "[Tengu] art upload: ");
    std::fprintf(stderr, format, a.c_str(), b.c_str());
    std::fputc('\n', stderr);
}

// 32 hex digits no one can guess: the system's randomness, mixed with the clock.
std::string MakeToken() {
    std::seed_seq::result_type seeds[6] = {};
    try {
        std::random_device device;
        for (auto& seed : seeds) seed = device();
    } catch (...) {
    }
    const auto now = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    seeds[4] ^= static_cast<std::uint32_t>(now);
    seeds[5] ^= static_cast<std::uint32_t>(static_cast<std::uint64_t>(now) >> 32);
    std::seed_seq sequence(std::begin(seeds), std::end(seeds));
    std::mt19937_64 random(sequence);
    char text[33];
    std::snprintf(text, sizeof(text), "%016llx%016llx", static_cast<unsigned long long>(random()),
                  static_cast<unsigned long long>(random()));
    return text;
}

std::string HtmlEscaped(const std::string& text) {
    std::string out;
    for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out += c;
        }
    }
    return out;
}

bool SendAll(int connection, const void* data, std::size_t size) {
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;
#endif
    const char* from = static_cast<const char*>(data);
    while (size > 0) {
        const ssize_t now = ::send(connection, from, size, kFlags);
        if (now <= 0) return false;
        from += now;
        size -= static_cast<std::size_t>(now);
    }
    return true;
}

// A connection that never waits for long, and whose other side may go at any time.
void Prepare(int connection, int seconds) {
    const timeval limit{seconds, 0};
    (void)::setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    (void)::setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
#ifdef SO_NOSIGPIPE
    const int on = 1;
    (void)::setsockopt(connection, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
}

// Waits until there is something to read. False after `limit` ms, or when `stop` is set.
bool Readable(int connection, int limit, const std::atomic<bool>& stop) {
    constexpr int kStep = 200;
    for (int waited = 0; waited < limit && !stop; waited += kStep) {
        pollfd wait{connection, POLLIN, 0};
        if (::poll(&wait, 1, kStep) > 0) return true;
    }
    return false;
}

sockaddr_in Address(std::uint32_t host, int port) {
    sockaddr_in at{};
#if defined(__FreeBSD__) || defined(__PROSPERO__)
    at.sin_len = sizeof(at);
#endif
    at.sin_family = AF_INET;
    at.sin_port = htons(static_cast<std::uint16_t>(port));
    at.sin_addr.s_addr = htonl(host);
    return at;
}

class SocketLink final : public PageLink {
public:
    SocketLink(int connection, const std::atomic<bool>& stop) : connection_(connection), stop_(stop) {}
    std::size_t Read(char* data, std::size_t size) override {
        if (!Readable(connection_, kQuietMs, stop_)) return 0;
        const ssize_t got = ::recv(connection_, data, size, 0);
        return got > 0 ? static_cast<std::size_t>(got) : 0;
    }
    bool Write(const std::string& data) override { return SendAll(connection_, data.data(), data.size()); }

private:
    int connection_;
    const std::atomic<bool>& stop_;
};

// The app's side of the connection to the page helper (headless/page_helper/page_protocol.h).
class Helper {
public:
    enum class Heard : std::uint8_t { frame, quiet, gone };

    explicit Helper(const std::atomic<bool>& stop) : stop_(stop) {}
    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;
    ~Helper() {
        if (socket_ >= 0) ::close(socket_); // the helper exits, its port closes
    }

    // Sends the program to the loader and asks for a port. The port, or 0 with `why` for the screen.
    int Start(const std::string& path, int loader_port, std::string* why) {
        const std::string program = Program(path);
        if (program.empty() || loader_port <= 0) {
            Log("the page's helper could not be read (%s), errno %s", path, std::to_string(errno));
            *why = "The page's helper program is missing from the app's folder. Install " EDEN_APP_NAME " again.";
            return 0;
        }
        socket_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (socket_ >= 0) Prepare(socket_, 10);
        const sockaddr_in loader = Address(INADDR_LOOPBACK, loader_port);
        if (socket_ < 0 || ::connect(socket_, reinterpret_cast<const sockaddr*>(&loader), sizeof(loader)) != 0) {
            const int error = errno;
            Log("the ELF loader (port %s) does not take a connection, errno %s", std::to_string(loader_port),
                std::to_string(error));
            *why = "This page needs the console's ELF loader (port " + std::to_string(loader_port) +
                   "), and it does not answer. Load it, then try again.";
            return 0;
        }
        Log("sending the page's helper to the ELF loader (port %s)", std::to_string(loader_port));
        // The loader reads the program up to the end of its section table; the helper gets the rest.
        unsigned char hello[PAGE_HELLO_SIZE] = PAGE_HELLO_MAGIC;
        page_put(hello + 8, kFirstPort, 2);
        page_put(hello + 10, kPorts, 2);
        errno = 0;
        if (!SendAll(socket_, program.data(), program.size()) || !Tell(PAGE_HELLO, hello, sizeof(hello)) ||
            Hear(kHelperStartMs) != Heard::frame) {
            Log("the page's helper did not answer, errno %s", std::to_string(errno));
            *why = "The console's ELF loader did not start the page's helper. Try again.";
            return 0;
        }
        const auto* data = reinterpret_cast<const unsigned char*>(payload.data());
        if (type == PAGE_LISTENING && payload.size() == 2 && page_get(data, 2) != 0)
            return static_cast<int>(page_get(data, 2));
        const int error = type == PAGE_FAILED && payload.size() == 4 ? static_cast<int>(page_get(data, 4)) : 0;
        Log("the page's helper could not open a port, errno %s", std::to_string(error));
        // Its errno is the console's, as the app's own are.
        *why = error == EADDRINUSE ? "The page could not be opened: no port is free." :
                                     "The page's helper could not open a port (error " + std::to_string(error) + ").";
        return 0;
    }

    // The next frame, into `type` and `payload`.
    Heard Hear(int limit) {
        if (!Readable(socket_, limit, stop_)) return Heard::quiet;
        unsigned char header[PAGE_FRAME_HEADER];
        std::uint32_t length = 0;
        if (!Take(header, sizeof(header))) return Heard::gone;
        if (!page_unpack(header, &type, &length)) {
            Log("the page's helper sent something that is not a frame%s");
            return Heard::gone;
        }
        payload.resize(length);
        return Take(payload.data(), length) ? Heard::frame : Heard::gone;
    }

    bool Tell(char what, const void* data, std::size_t size) {
        unsigned char header[PAGE_FRAME_HEADER];
        page_pack(header, what, static_cast<std::uint32_t>(size));
        return SendAll(socket_, header, sizeof(header)) && SendAll(socket_, data, size);
    }

    char type = 0;
    std::string payload;

private:
    static std::string Program(const std::string& path) {
        std::string program;
        errno = 0;
        const int file = ::open(path.c_str(), O_RDONLY);
        if (file < 0) return {};
        char buffer[16384];
        ssize_t got = 0;
        while (program.size() <= kMaxHelper && (got = ::read(file, buffer, sizeof(buffer))) > 0)
            program.append(buffer, static_cast<std::size_t>(got));
        ::close(file);
        return got != 0 || program.size() > kMaxHelper ? std::string{} : program;
    }

    bool Take(void* data, std::size_t size) {
        char* to = static_cast<char*>(data);
        while (size > 0) {
            const ssize_t got = ::recv(socket_, to, size, 0);
            if (got <= 0) return false;
            to += got;
            size -= static_cast<std::size_t>(got);
        }
        return true;
    }

    const std::atomic<bool>& stop_;
    int socket_ = -1;
};

class HelperLink final : public PageLink {
public:
    explicit HelperLink(Helper& helper) : helper_(helper) {}
    void Wipe() {
        WipeText(waiting_);
        WipeText(helper_.payload);
        at_ = 0;
    }
    std::size_t Read(char* data, std::size_t size) override {
        while (at_ == waiting_.size()) {
            if (ended_ || broken_) return 0;
            if (helper_.Hear(kHelperQuietMs) != Helper::Heard::frame) {
                broken_ = true;
            } else if (helper_.type == PAGE_DATA) {
                waiting_.swap(helper_.payload);
                at_ = 0;
            } else {
                ended_ = helper_.type == PAGE_END;
                broken_ = !ended_;
            }
        }
        const std::size_t now = std::min(size, waiting_.size() - at_);
        std::memcpy(data, waiting_.data() + at_, now);
        at_ += now;
        return now;
    }
    bool Write(const std::string& data) override {
        for (std::size_t at = 0; at < data.size() && !broken_; at += PAGE_FRAME_MAX)
            broken_ = !helper_.Tell(PAGE_DATA, data.data() + at, std::min<std::size_t>(PAGE_FRAME_MAX, data.size() - at));
        return !broken_;
    }
    // Done with this browser: what it still sends is dropped until the helper says it is closed.
    bool Close() {
        broken_ = broken_ || !helper_.Tell(PAGE_CLOSE, "", 0);
        while (!broken_) {
            if (helper_.Hear(kHelperQuietMs) != Helper::Heard::frame) return false;
            if (helper_.type == PAGE_CLOSE) return true;
            broken_ = helper_.type != PAGE_DATA && helper_.type != PAGE_END;
        }
        return false;
    }

private:
    Helper& helper_;
    std::string waiting_;
    std::size_t at_ = 0;
    bool ended_ = false;
    bool broken_ = false;
};

void Reply(PageLink& link, int code, const char* reason, const std::string& type, const std::string& body) {
    char head[256];
    std::snprintf(head, sizeof(head),
                  "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                  "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
                  code, reason, type.c_str(), body.size());
    (void)link.Write(head + body);
}

// What both pages start with: the look, up to the open <main>. Neither tells a site it links to
// where the player came from (its address has the token).
std::string PageHead(const char* title) {
    return std::string{R"(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><meta name="referrer" content="no-referrer"><title>)"} +
           title + R"(</title>
<style>
body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;background:#131316;
color:#f2f2f5;font:16px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
main{width:min(92vw,520px);background:#1c1c21;border-radius:20px;padding:28px 28px 24px;box-shadow:0 18px 48px #0008;box-sizing:border-box}
h1{font-size:22px;margin:0 0 4px;font-weight:600}p{margin:6px 0;color:#b9bcc6}
label.pick{display:block;margin:22px 0 14px;padding:22px;border-radius:14px;background:#26262c;text-align:center;cursor:pointer}
input[type=file]{display:none}#state{min-height:1.5em;color:#f2f2f5}.bad{color:#ff8f8f!important}
a.button,button{display:block;width:100%;box-sizing:border-box;margin:16px 0;padding:16px;border:0;border-radius:14px;
background:#26262c;color:#f2f2f5;font:inherit;text-align:center;text-decoration:none;cursor:pointer}
button{background:#e9e9ec;color:#16161a;font-weight:600}
input[type=text]{width:100%;box-sizing:border-box;padding:16px;border-radius:14px;border:1px solid #303037;
background:#131316;color:#f2f2f5;font:16px ui-monospace,Consolas,monospace}
</style></head><body><main>
)";
}

// The API key's page: where the key is, a field to paste it in, Save.
std::string KeyPage(const std::string& token) {
    return PageHead(EDEN_APP_NAME " - SteamGridDB API key") + R"(<h1>SteamGridDB API key</h1>
<p>1. Open your SteamGridDB API page (sign in, it is free) and copy your key.</p>
<a class="button" href="https://www.steamgriddb.com/profile/preferences/api" target="_blank" rel="noopener noreferrer">Open steamgriddb.com</a>
<p>2. Come back here, paste it and press Save.</p>
<form id="form"><input id="key" type="text" placeholder="Paste your key here" autocomplete="off" autocapitalize="none" autocorrect="off" spellcheck="false" maxlength="200">
<button type="submit">Save</button></form>
<p id="state"></p>
<script>
const state=document.getElementById('state');
document.getElementById('form').addEventListener('submit',async e=>{
 e.preventDefault();
 const key=document.getElementById('key').value.trim();
 if(!key){state.textContent='Paste your key first.';state.className='bad';return;}
 state.className='';state.textContent='Sending...';
 try{const r=await fetch(')" + token + R"(/key',{method:'POST',headers:{'Content-Type':'text/plain'},body:key});
  const t=await r.text();state.textContent=t;state.className=r.ok?'':'bad';
  if(r.ok)document.getElementById('form').remove();}
 catch(x){state.textContent='The console did not answer. Is the key screen still open?';state.className='bad';}
});
</script></main></body></html>)";
}

std::string Trimmed(const std::string& text) {
    constexpr const char* kSpace = " \t\r\n\f\v";
    const std::size_t first = text.find_first_not_of(kSpace);
    return first == std::string::npos ? std::string{} : text.substr(first, text.find_last_not_of(kSpace) - first + 1);
}

// The picture's page: the game, the kind, a file field. It sends the file's bytes as they are.
std::string Page(const std::string& title, const std::string& kind, const std::string& token) {
    const std::string what = kind == "card" ? "card (key art with the game's name, wide)" :
                                              "background (wide art without text)";
    return PageHead(EDEN_APP_NAME " - Upload art") + "<h1>" + HtmlEscaped(title) + R"(</h1>
<p>Its )" + HtmlEscaped(what) + R"( on the console's Home.</p>
<p>A JPEG or PNG picture, up to 20 MB. It is cropped and sized on the console.</p>
<label class="pick">Choose a picture<input id="file" type="file" accept="image/jpeg,image/png"></label>
<p id="state"></p>
<script>
const state=document.getElementById('state');
document.getElementById('file').addEventListener('change',async e=>{
 const f=e.target.files[0]; if(!f) return;
 if(f.size>20*1024*1024){state.textContent='This picture is larger than 20 MB.';state.className='bad';return;}
 state.className='';state.textContent='Sending...';
 try{const r=await fetch(')" + token + R"(/picture',{method:'POST',headers:{'Content-Type':f.type||'application/octet-stream'},body:f});
  const t=await r.text();state.textContent=t;state.className=r.ok?'':'bad';}
 catch(x){state.textContent='The console did not answer. Is the upload screen still open?';state.className='bad';}
});
</script></main></body></html>)";
}

} // namespace

std::string LanAddress() {
    // A UDP socket "connected" to a public address sends nothing; its local address is the one the
    // console would use.
    const int probe = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (probe < 0) return {};
    sockaddr_in to = Address(0, 53);
    (void)::inet_pton(AF_INET, "1.1.1.1", &to.sin_addr);
    std::string address;
    if (::connect(probe, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0) {
        sockaddr_in mine{};
        socklen_t size = sizeof(mine);
        char text[INET_ADDRSTRLEN] = "";
        if (::getsockname(probe, reinterpret_cast<sockaddr*>(&mine), &size) == 0 && mine.sin_addr.s_addr != 0 &&
            ::inet_ntop(AF_INET, &mine.sin_addr, text, sizeof(text)) != nullptr)
            address = text;
    }
    ::close(probe);
    return address;
}

bool PictureUpload::Start(const std::string& title, const std::string& kind, Taker taker) {
    return Open(Purpose::picture, title, kind, std::move(taker));
}

bool PictureUpload::StartKey(Taker taker) {
    return Open(Purpose::key, "SteamGridDB API key", "key", std::move(taker));
}

// The address on the network, not 127.0.0.1: it is the very page the code shows, and does not
// depend on the console's browser being let to a loopback port.
std::string PictureUpload::LocalUrl() const {
    const std::lock_guard lock(lock_);
    return status_.state == State::waiting || status_.state == State::receiving ? status_.url : std::string{};
}

std::string PictureUpload::Token() { return MakeToken(); }

bool PictureUpload::StartSite(PageSite* site) {
    Stop();
    site_ = site;
    return Open(Purpose::site, "text from a phone", "phone", nullptr);
}

bool PictureUpload::Open(Purpose purpose, const std::string& title, const std::string& kind, Taker taker) {
    Stop();
    if (purpose != Purpose::site) site_ = nullptr;
    const std::string address = LanAddress();
    if (address.empty()) {
        Set(State::failed, "The console's network address could not be found. Is it connected?");
        Log("no network address%s");
        return false;
    }
    {
        const std::lock_guard lock(lock_);
        token_ = MakeToken();
        title_ = title;
        kind_ = kind;
        purpose_ = purpose;
        address_ = address;
        taker_ = std::move(taker);
        status_ = {};
        status_.state = State::waiting;
    }
    stop_ = false;
    pthread_attr_t attributes;
    bool made = pthread_attr_init(&attributes) == 0;
    if (made) {
        made = pthread_attr_setstacksize(&attributes, 512u << 10) == 0 &&
               pthread_create(&thread_, &attributes, [](void* self) -> void* {
                   static_cast<PictureUpload*>(self)->Run();
                   return nullptr;
               }, this) == 0;
        pthread_attr_destroy(&attributes);
    }
    if (!made) {
        Set(State::failed, "The upload page could not be opened.");
        Log("the thread could not start%s");
        return false;
    }
    running_ = true;
    return true;
}

// Opens a port, itself or through the helper, and serves the page there.
void PictureUpload::Run() {
    int listener = -1, port = 0, error = 0;
    for (int i = 0; i < kPorts && listener < 0; ++i) {
        const char* step = "socket";
        const int socket = ::socket(AF_INET, SOCK_STREAM, 0);
        if (socket >= 0) {
            const int on = 1;
            (void)::setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
            const sockaddr_in at = Address(INADDR_ANY, kFirstPort + i);
            step = "bind";
            if (::bind(socket, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0) {
                step = "listen";
                if (::listen(socket, 4) == 0) {
                    listener = socket;
                    port = kFirstPort + i;
                    break;
                }
            }
        }
        error = errno;
        Log(("port " + std::to_string(kFirstPort + i) + ": %s failed, errno %s").c_str(), step, std::to_string(error));
        if (socket >= 0) ::close(socket);
        if (error != EADDRINUSE) break; // not the port's fault: the next one fares no better
    }
    if (listener >= 0) {
        Published(port);
        Serve(listener);
    } else if (error == EADDRINUSE) {
        Set(State::failed, "The page could not be opened: no port is free.");
    } else {
        ServeThroughHelper();
    }
    Log("the page is closed%s");
}

void PictureUpload::Published(int port) {
    std::string title, kind;
    {
        const std::lock_guard lock(lock_);
        status_.url = "http://" + address_ + ":" + std::to_string(port) + (site_ ? "" : "/" + token_);
        title = title_;
        kind = kind_;
    }
    Log("serving the %s page of \"%s\"", kind, title);
    Log("at port %s", std::to_string(port));
}

void PictureUpload::Stop() {
    stop_ = true;
    if (running_) {
        (void)pthread_join(thread_, nullptr);
        running_ = false;
    }
    const std::lock_guard lock(lock_);
    if (status_.state == State::waiting || status_.state == State::receiving) {
        status_.state = State::off;
        Log("closed%s", " before anything came");
    }
    token_.clear();
    status_.url.clear();
    taker_ = nullptr;
}

PictureUpload::Status PictureUpload::Get() const {
    const std::lock_guard lock(lock_);
    return status_;
}

void PictureUpload::Set(State state, const std::string& message) {
    const std::lock_guard lock(lock_);
    status_.state = state;
    status_.message = message;
    if (state == State::failed) status_.url.clear();
}

void PictureUpload::Serve(int listener) {
    while (!stop_) {
        pollfd wait{listener, POLLIN, 0};
        const int ready = ::poll(&wait, 1, 200);
        if (site_) site_->Tick();
        if (ready <= 0 || !(wait.revents & POLLIN)) continue;
        sockaddr_in from{};
        socklen_t size = sizeof(from);
        const int connection = ::accept(listener, reinterpret_cast<sockaddr*>(&from), &size);
        if (connection < 0) continue;
        char who[INET_ADDRSTRLEN] = "";
        (void)::inet_ntop(AF_INET, &from.sin_addr, who, sizeof(who));
        if (!site_) Log("a connection from %s", who); // (a site's page asks every second)
        Prepare(connection, 20);
        // A browser may open a connection ahead and send nothing on it: it must not hold up the next.
        if (Readable(connection, 2000, stop_)) {
            SocketLink link(connection, stop_);
            if (site_) AnswerSite(link, ntohl(from.sin_addr.s_addr));
            else Answer(link);
        }
        ::close(connection);
        if (Get().state == State::done) break; // one picture: the address is spent
    }
    ::close(listener);
}

void PictureUpload::ServeThroughHelper() {
    Helper helper(stop_);
    std::string kind, why;
    {
        const std::lock_guard lock(lock_);
        kind = kind_;
    }
    const int port = helper.Start(helper_, loader_port_, &why);
    if (port == 0) {
        if (purpose_ == Purpose::key) why += " Or choose Type it.";
        if (!stop_) Set(State::failed, why);
        return;
    }
    Published(port);
    while (!stop_) {
        const Helper::Heard heard = helper.Hear(site_ ? 1000 : kHelperStartMs);
        if (site_) site_->Tick();
        if (heard == Helper::Heard::quiet) continue;
        bool kept = heard == Helper::Heard::frame && helper.type == PAGE_OPEN && helper.payload.size() == 4;
        if (kept) {
            char who[INET_ADDRSTRLEN] = "";
            (void)::inet_ntop(AF_INET, helper.payload.data(), who, sizeof(who));
            if (!site_) Log("a connection from %s, through the helper", who);
            std::uint32_t from = 0;
            std::memcpy(&from, helper.payload.data(), sizeof(from));
            HelperLink link(helper);
            if (site_) AnswerSite(link, ntohl(from));
            else Answer(link);
            kept = link.Close();
            if (site_) link.Wipe();
            if (Get().state == State::done) return; // one picture: the address is spent
        }
        if (kept || stop_) continue;
        const bool idle = heard == Helper::Heard::frame && helper.type == PAGE_IDLE;
        Log(idle ? "the helper closed the page: nobody came%s" : "the connection to the page's helper ended%s");
        Set(State::failed, idle ? "Nobody opened the page for a long time, so it closed. Try again." :
                                  "The page's helper stopped. Try again.");
        return;
    }
}

void PictureUpload::AnswerSite(PageLink& link, std::uint32_t from) {
    // One place for all of it, large enough from the start: no copy is left behind by growing.
    std::string all;
    all.reserve(kMaxHeader + 8192 + site_->MostBytes());
    const bool secret = site_->Secret();
    char buffer[16384];
    const auto read = [&] {
        const std::size_t got = link.Read(buffer, sizeof(buffer));
        all.append(buffer, got);
        if (!secret) return got != 0 && !stop_;
        volatile char* wipe = buffer;
        for (std::size_t i = 0; i < got; ++i) wipe[i] = 0;
        return got != 0 && !stop_;
    };
    std::size_t end = std::string::npos;
    bool good = true;
    while (good && (end = all.find("\r\n\r\n")) == std::string::npos) good = all.size() <= kMaxHeader && read();
    PageRequest request;
    request.from = from;
    if (good) {
        const std::string head = all.substr(0, end);
        const std::size_t line_end = std::min(head.find("\r\n"), head.size());
        const std::size_t space = std::min(head.find(' '), line_end), second = std::min(head.find(' ', space + 1), line_end);
        request.method = head.substr(0, space);
        if (space < second) request.path = head.substr(space + 1, second - space - 1);
        for (std::size_t at = line_end; at < head.size();) {
            const std::size_t next = std::min(head.find("\r\n", at + 2), head.size());
            const std::string field = head.substr(at + 2, next - at - 2);
            const std::size_t colon = std::min(field.find(':'), field.size());
            std::string name = field.substr(0, colon);
            for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const std::string value = colon < field.size() ? Trimmed(field.substr(colon + 1)) : std::string{};
            if (name == "content-length") request.length = std::strtoull(value.c_str(), nullptr, 10);
            else if (name == "host") request.host = value;
            else if (name == "origin") request.origin = value;
            at = next;
        }
        // One that is too long is not read: the page refuses it by its length.
        if (request.length <= site_->MostBytes()) {
            while (good && all.size() - end - 4 < request.length) good = read();
            if (good && secret) {
                request.body = all.substr(end + 4, static_cast<std::size_t>(request.length));
            } else if (good) { // (large: moved, not copied)
                all.erase(0, end + 4);
                all.resize(static_cast<std::size_t>(request.length));
                request.body = std::move(all);
                all.clear();
            }
        }
    }
    if (good) {
        PageReply reply = site_->Answer(request);
        char head[640];
        std::snprintf(head, sizeof(head),
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                      "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\nX-Frame-Options: DENY\r\n"
                      "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
                      "connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'\r\n"
                      "Connection: close\r\n\r\n",
                      reply.code, reply.reason, reply.type.c_str(), reply.body.size());
        if (link.Write(head) && !reply.body.empty()) (void)link.Write(reply.body);
        if (secret) WipeText(reply.body);
    }
    if (!secret) return;
    WipeText(request.body);
    WipeText(all);
}

void PictureUpload::Answer(PageLink& link) {
    // The request's head.
    std::string head;
    char buffer[8192];
    std::size_t end = std::string::npos;
    while (end == std::string::npos) {
        const std::size_t got = link.Read(buffer, sizeof(buffer));
        if (got == 0 || stop_) return;
        head.append(buffer, got);
        end = head.find("\r\n\r\n");
        if (end == std::string::npos && head.size() > kMaxHeader) {
            Reply(link, 431, "Request Header Fields Too Large", "text/plain; charset=utf-8", "Too large.");
            return;
        }
    }
    std::string body = head.substr(end + 4);
    head.resize(end);
    const std::size_t line_end = head.find("\r\n");
    const std::string line = head.substr(0, line_end);
    const std::size_t space = line.find(' ');
    const std::string method = line.substr(0, space);
    const std::string path = space == std::string::npos ? std::string{} : line.substr(space + 1, line.find(' ', space + 1) - space - 1);
    std::string token, title, kind;
    bool key = false;
    {
        const std::lock_guard lock(lock_);
        token = token_;
        title = title_;
        kind = kind_;
        key = purpose_ == Purpose::key;
    }
    if (token.empty() || path.compare(0, token.size() + 1, "/" + token) != 0) {
        Log("%s %s: not the upload page's address (404)", method, path.substr(0, 40));
        Reply(link, 404, "Not Found", "text/plain; charset=utf-8", "Not found.");
        return;
    }
    const std::string rest = path.substr(token.size() + 1);
    Log("%s /<token>%s", method, rest);
    if (method == "GET" && (rest.empty() || rest == "/")) {
        Reply(link, 200, "OK", "text/html; charset=utf-8", key ? KeyPage("/" + token) : Page(title, kind, "/" + token));
        return;
    }
    if (method != "POST" || rest != (key ? "/key" : "/picture")) {
        Reply(link, 404, "Not Found", "text/plain; charset=utf-8", "Not found.");
        return;
    }
    if (Get().state == State::done) {
        Reply(link, 410, "Gone", "text/plain; charset=utf-8", key ? "A key was already sent. Open the screen again." :
                    "A picture was already sent. Open the upload screen again.");
        return;
    }
    // Its size, from Content-Length (required), and its type.
    std::uint64_t length = 0;
    bool sized = false;
    std::string type;
    for (std::size_t at = line_end; at != std::string::npos && at < head.size();) {
        const std::size_t next = head.find("\r\n", at + 2);
        std::string field = head.substr(at + 2, next == std::string::npos ? std::string::npos : next - at - 2);
        for (std::size_t i = 0; i < field.size() && field[i] != ':'; ++i)
            field[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(field[i])));
        if (field.starts_with("content-length:")) {
            length = std::strtoull(field.c_str() + 15, nullptr, 10);
            sized = true;
        } else if (field.starts_with("content-type:")) {
            type = field.substr(13);
            while (!type.empty() && type.front() == ' ') type.erase(0, 1);
        }
        at = next;
    }
    if (!sized || length == 0) {
        Reply(link, 411, "Length Required", "text/plain; charset=utf-8", key ? "Paste your key first." : "The picture's size was not given.");
        return;
    }
    if (key && length > kMaxKeyBytes) {
        Log("refused: %s bytes, too long for a key", std::to_string(length));
        Reply(link, 413, "Payload Too Large", "text/plain; charset=utf-8", "That is too long to be an API key.");
        Set(State::waiting, "What was sent is too long to be an API key.");
        return;
    }
    if (length > kMaxBytes) {
        Log("refused: %s bytes, more than 20 MB", std::to_string(length));
        Reply(link, 413, "Payload Too Large", "text/plain; charset=utf-8", "This picture is larger than 20 MB.");
        Set(State::waiting, "That picture was larger than 20 MB. Send a smaller one.");
        return;
    }
    if (!key && (type.find("webp") != std::string::npos || type.find("heic") != std::string::npos ||
                 type.find("gif") != std::string::npos)) {
        Log("refused: type %s", type);
        Reply(link, 415, "Unsupported Media Type", "text/plain; charset=utf-8",
              "This kind of picture cannot be used. Send a JPEG or a PNG.");
        Set(State::waiting, "That picture was not a JPEG or a PNG. Send another.");
        return;
    }
    {
        const std::lock_guard lock(lock_);
        status_.state = State::receiving;
        status_.message.clear();
        status_.received = body.size();
    }
    Log("receiving %s bytes (%s)", std::to_string(length), type);
    body.reserve(static_cast<std::size_t>(length));
    while (body.size() < length && !stop_) {
        const std::size_t got = link.Read(buffer, sizeof(buffer));
        if (got == 0) break;
        body.append(buffer, static_cast<std::size_t>(std::min<std::uint64_t>(got, length - body.size())));
        const std::lock_guard lock(lock_);
        status_.received = body.size();
    }
    if (body.size() < length) {
        Log("it stopped arriving at %s bytes", std::to_string(body.size()));
        Set(State::waiting, key ? "The key did not arrive whole. Send it again." :
                                  "The picture did not arrive whole. Send it again.");
        return;
    }
    Taker taker;
    {
        const std::lock_guard lock(lock_);
        taker = taker_;
    }
    const std::string refused = taker ? taker(key ? Trimmed(body) : body) : std::string{"The screen was closed."};
    if (!refused.empty()) {
        Log("not used: %s", refused);
        Reply(link, 422, "Unprocessable Entity", "text/plain; charset=utf-8", refused);
        Set(State::waiting, refused);
        return;
    }
    if (key) {
        Log("the key was taken%s", "");
        Reply(link, 200, "OK", "text/plain; charset=utf-8", "Done. Go back to " EDEN_APP_NAME " on the console.");
        Set(State::done, "The key is in place.");
        return;
    }
    Log("kept: %s bytes", std::to_string(body.size()));
    Reply(link, 200, "OK", "text/plain; charset=utf-8", "Done. The picture shows on the console.");
    Set(State::done, "The picture is in place.");
}

} // namespace Eden
