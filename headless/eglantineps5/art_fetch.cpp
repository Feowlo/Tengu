// SPDX-License-Identifier: GPL-3.0-or-later
#include "art_fetch.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <thread>

#include "art_server_config.h"
#include "remote/http.h"
#include "storage_paths.h"

namespace Eden::ArtFetch {
namespace {

std::string WaitPath() { return Eden::ConfigDir() + "/art-server-wait.txt"; }

struct Download {
    std::string body;
    const std::atomic<bool>* stop;
};

// The art thread's requests go one at a time (it is the only thread that makes them), at least
// kRequestGap apart; a "too many requests" answer (429) is waited out (its Retry-After, else 2 s,
// 4 s, 8 s ... at most kBackoffMax) and asked again, up to kBackoffTries times. SteamGridDB has no
// published limit but answers 429 to quick or parallel requests.
constexpr auto kRequestGap = std::chrono::milliseconds(400);
constexpr long kBackoffMaxSeconds = 60;
constexpr int kBackoffTries = 8;

// Waits `wait`, in short steps: false when the app is closing.
bool Pause(std::chrono::milliseconds wait, const std::atomic<bool>& stop) {
    const auto until = std::chrono::steady_clock::now() + wait;
    while (std::chrono::steady_clock::now() < until) {
        if (stop) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return !stop;
}

// Until when the server was last told to be left alone, should the file that says so not be written.
long long art_told_until = 0;

// The art server's `url`, signed; nothing is asked while it told the app to wait.
Fetched AskServer(const std::string& url, const std::atomic<bool>& stop, std::string* body, long* retry_after = nullptr,
                  int* status = nullptr) {
    static const std::string console = ArtServer::Console(Eden::ConfigDir() + "/art-server-id.txt");
    const long long now = std::time(nullptr);
    if (WaitUntil(now) > now) return Fetched::later;
    return Get(url, ArtServer::Authorization(EDEN_ART_SERVER_URL, EDEN_ART_SERVER_SECRET, console, url), stop,
               body, true, status, retry_after);
}

// The same, and the wait it may tell is kept.
Fetched AskServerAndWait(const std::string& url, const std::atomic<bool>& stop, std::string* body, int* status = nullptr) {
    long retry_after = -1; // stays so when nothing was asked
    const Fetched got = AskServer(url, stop, body, &retry_after, status);
    if (got == Fetched::later && retry_after >= 0) {
        const long long now = std::time(nullptr);
        ArtServer::Waits waits = ArtServer::LoadWaits(WaitPath(), now);
        waits.requests = art_told_until = ArtServer::Until(now, retry_after);
        ArtServer::SaveWaits(WaitPath(), waits);
        std::fprintf(stderr, "[Tengu] background art: the art server says to wait %ld s\n", retry_after);
    }
    return got;
}

constexpr int kSilences = 3; // of the art server's, asked about iiDB: then no more
int iidb_silences = 0;

} // namespace

long long WaitUntil(long long now) {
    return std::max(ArtServer::LoadWaits(WaitPath(), now).requests, art_told_until);
}

Fetched Get(const std::string& url, const std::string& authorization, const std::atomic<bool>& stop,
            std::string* body, bool no_redirect, int* status, long* retry_after) {
    static std::chrono::steady_clock::time_point last_done{};
    long backoff = 2;
    const bool server = authorization.starts_with("EgArt ");
    const auto gap = server ? std::chrono::milliseconds(ArtServer::kGapMs) : kRequestGap;
    for (int attempt = 0;; ++attempt) {
        const auto since = std::chrono::steady_clock::now() - last_done;
        if (since < gap && !Pause(std::chrono::duration_cast<std::chrono::milliseconds>(gap - since), stop))
            return Fetched::offline;
        Download download{{}, &stop};
        remote_http_request request{};
        request.url = url.c_str();
        request.authorization = authorization.empty() ? nullptr : authorization.c_str();
        request.timeout_ms = 30000;
        request.https_only = 1;
        request.no_redirect = no_redirect ? 1 : 0;
        request.user = &download;
        request.sink = [](void* user, const void* data, size_t size) -> int {
            auto* self = static_cast<Download*>(user);
            if (self->body.size() + size > BackgroundArt::kMaxDownload) return 0;
            self->body.append(static_cast<const char*>(data), size);
            return 1;
        };
        request.stop = [](void* user) -> int { return static_cast<Download*>(user)->stop->load() ? 1 : 0; };
        remote_http_result result{};
        const auto started = std::chrono::steady_clock::now();
        const int code = remote_http_run(&request, &result);
        last_done = std::chrono::steady_clock::now();
        // Every fetch in the log: the address without its query part (it may hold nothing private,
        // but is long), what the name gave, curl's and the server's answer, and how much came.
        const long long took = std::chrono::duration_cast<std::chrono::milliseconds>(last_done - started).count();
        std::fprintf(stderr,
                     "[Tengu] background art: GET %s -> address %s, curl %d, HTTP %d, %llu bytes, %lld ms%s%s\n",
                     url.substr(0, url.find('?')).c_str(), result.address[0] ? result.address : "(none)",
                     result.curl_code, result.status, static_cast<unsigned long long>(result.received), took,
                     code != 0 ? ": " : "", code != 0 ? result.error : "");
        if (status) *status = result.status;
        if (result.status == 0 || stop) return Fetched::offline;
        if (server && (result.status == 429 || result.status == 409)) {
            if (retry_after) *retry_after = result.retry_after;
            return result.status == 429 ? Fetched::later : Fetched::skip;
        }
        if (result.status == 429) {
            if (attempt + 1 >= kBackoffTries) {
                std::fprintf(stderr, "[Tengu] background art: still too many requests after %d waits: tried again later\n",
                             attempt);
                return Fetched::offline;
            }
            const long wait = result.retry_after > 0 ? std::min(result.retry_after, kBackoffMaxSeconds) : backoff;
            std::fprintf(stderr, "[Tengu] background art: too many requests (429): waiting %ld s (%s), then again\n",
                         wait, result.retry_after > 0 ? "Retry-After" : "backoff");
            backoff = std::min(backoff * 2, kBackoffMaxSeconds);
            if (!Pause(std::chrono::seconds(wait), stop)) return Fetched::offline;
            continue;
        }
        if (result.status >= 500) return Fetched::offline; // the server's trouble, not a missing picture
        // The art server does not take this build's signature (any more): no word on the picture.
        if (result.status == 403 && server) return Fetched::offline;
        if (code != 0 || result.status != 200) return Fetched::missing;
        *body = std::move(download.body);
        return Fetched::ok;
    }
}

Fetched GetArt(const std::string& key, const std::string& url, const std::atomic<bool>& stop, std::string* body) {
    return key == ArtServer::kAccess ? AskServerAndWait(url, stop, body) : Get(url, "Bearer " + key, stop, body);
}

std::optional<std::string> ListIiDb(std::uint64_t title_id, const std::string& name, const std::atomic<bool>& stop) {
    if (sizeof(EDEN_ART_SERVER_URL) <= 1 || sizeof(EDEN_ART_SERVER_SECRET) <= 1 || iidb_silences >= kSilences || stop) return std::nullopt;
    char escaped[768];
    if (remote_http_escape(ArtServer::Name(BackgroundArt::SearchName(name)).c_str(), escaped, sizeof(escaped)) != 0 || !escaped[0])
        return std::nullopt;
    std::string answer;
    int status = 0;
    const Fetched got = AskServerAndWait(ArtServer::IiDbUrl(EDEN_ART_SERVER_URL, title_id, escaped), stop, &answer, &status);
    if (got == Fetched::ok) {
        iidb_silences = 0;
        return answer;
    }
    if (got == Fetched::later || stop) return std::nullopt;
    iidb_silences = status == 0 ? iidb_silences + 1 : kSilences;
    if (iidb_silences >= kSilences)
        std::fprintf(stderr, "[Tengu] background art: iiDB is not asked any more until the next start (HTTP %d)\n", status);
    return std::nullopt;
}

ArtServer::Reply ReportLink(BackgroundArt::Kind kind, std::uint64_t game, const std::string& link, int failed,
                            const std::atomic<bool>& stop) {
    const std::string url = ArtServer::BrokenUrl(EDEN_ART_SERVER_URL, kind, game, link);
    long long now = std::time(nullptr);
    ArtServer::Waits waits = ArtServer::LoadWaits(WaitPath(), now);
    if (url.empty() || waits.reports > now || waits.requests > now) return {};
    std::string answer;
    long retry_after = 0;
    const Fetched got = AskServer(url, stop, &answer, &retry_after);
    std::fprintf(stderr, "[Tengu] background art: reported a link that does not load: %s\n", link.c_str());
    if (got == Fetched::ok) return {BackgroundArt::SteamGridDbCandidates(answer, kind), false};
    if (got != Fetched::later) return {};
    // Reports are refused: enough failing links, and it is this network, so nothing more is asked either.
    now = std::time(nullptr);
    waits.reports = ArtServer::Until(now, retry_after);
    const bool network = failed >= ArtServer::kNetworkFault;
    if (network) waits.requests = art_told_until = waits.reports;
    ArtServer::SaveWaits(WaitPath(), waits);
    return {std::nullopt, network};
}

} // namespace Eden::ArtFetch
