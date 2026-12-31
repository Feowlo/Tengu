// SPDX-License-Identifier: GPL-3.0-or-later
// The project's art server (the art server (not in this repository)): SteamGridDB's art for a player who gave no key of their own, and iiDB's for
// everyone. It only lists the pictures; they are downloaded from those sites' CDNs, unsigned (background_art.h
// kSteamGridDbCdn, iidb_art.h kCdn).
// It is used only by a build that was given its address and its secret (EDEN_ART_SERVER_URL,
// EDEN_ART_SERVER_SECRET in the environment of the build: CMakeLists.txt); no other build has a trace of it.
//
// Every request is signed: HMAC-SHA256(secret, "v1\n<console>\n<path>"). The secret itself is never
// sent; the console's number is a random one made for this alone, so that the server can slow down
// one that asks too much. It says nothing about the console or the player.
//
// The server limits what one address may ask, and says how long to wait (429 with Retry-After). The app
// then asks nothing until that time has passed, also after a restart (Waits), and says nothing to the
// player. A link that does not load while the server answers is reported, and the server gives the
// others (PickPicture).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "background_art.h"
#include "hmac_sha256.h"
#include "update_check/self_update_sha256.h"

namespace Eden::ArtServer {

// In place of a player's SteamGridDB key: ask the art server. (No key looks like it: ValidKey.)
inline constexpr const char* kAccess = "@server";

// The Authorization header for `url`, an address of the server's (`server`: "https://host"); "" for any other.
inline std::string Authorization(std::string_view server, std::string_view secret, std::string_view console,
                                 std::string_view url) {
    if (server.empty() || !url.starts_with(server) || url.size() <= server.size() || url[server.size()] != '/') return {};
    const std::string id(console);
    return "EgArt id=" + id + ", sig=" + HmacSha256(secret, "v1\n" + id + "\n" + std::string(url.substr(server.size())));
}

inline bool ValidConsole(std::string_view id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

// A random number for this start of the app, so that the server can tell one app's requests from another's for a while and
// nothing links two starts. `old_file`: where older versions kept one for good; it is removed.
inline std::string Console(const std::string& old_file) {
    (void)std::remove(old_file.c_str());
    std::random_device device;
    unsigned char bytes[16];
    for (std::size_t at = 0; at < sizeof(bytes); at += 4) {
        const std::uint32_t value = device();
        std::memcpy(bytes + at, &value, 4);
    }
    return Hex(bytes, sizeof(bytes));
}

// ---- what is asked ----

// Between two requests of the server's: under its limit of 60 a minute for an address.
inline constexpr int kGapMs = 1100;

// The longest name it takes (bytes, so never more than its 100 characters): cut between characters.
inline std::string Name(std::string_view name) {
    std::size_t size = name.size();
    if (size > 100)
        for (size = 100; size > 0 && (static_cast<unsigned char>(name[size]) & 0xC0) == 0x80;) --size;
    return std::string(name.substr(0, size));
}

// The addresses (`name`: Name(), percent-encoded).
inline std::string SearchUrl(std::string_view server, std::uint64_t title, std::string_view name) {
    return std::string(server) + "/v1/search/" + BackgroundArt::TitleKey(title) + "/" + std::string(name);
}
// The game on iiDB with its pictures (iidb_art.h ReadGame); 409: iiDB is not to be asked now.
inline std::string IiDbUrl(std::string_view server, std::uint64_t title, std::string_view name) {
    return std::string(server) + "/v1/iidb/" + BackgroundArt::TitleKey(title) + "/" + std::string(name);
}
// A list's name in its addresses.
inline std::string ListName(BackgroundArt::Kind kind) {
    return kind == BackgroundArt::kBackground ? "heroes" : kind == BackgroundArt::kSquare ? "squares" : "grids";
}
inline std::string ListUrl(std::string_view server, BackgroundArt::Kind kind, std::uint64_t title, std::uint64_t game,
                           std::string_view name) {
    return std::string(server) + "/v1/" + ListName(kind) + "/" +
           BackgroundArt::TitleKey(title) + "/" + std::to_string(game) + "/" + std::string(name);
}
// The report that `link`, a picture of that list, does not load; "" for one that is not SteamGridDB's.
inline std::string BrokenUrl(std::string_view server, BackgroundArt::Kind kind, std::uint64_t game, std::string_view link) {
    if (!link.starts_with(BackgroundArt::kSteamGridDbCdn)) return {};
    return std::string(server) + "/v1/broken/" + ListName(kind) + "/" +
           std::to_string(game) + "/" + std::string(link.substr(BackgroundArt::kSteamGridDbCdn.size()));
}

// ---- waiting as told ----

// The longest wait taken from an answer: a mistake of the server's must not switch art off for good.
inline constexpr long long kLongestWait = 2 * 86400;

// Until when (seconds, as time()) nothing is asked, and nothing is reported.
struct Waits {
    long long requests = 0;
    long long reports = 0;
};

// A 429's Retry-After from `now` (a minute when it gave none).
inline long long Until(long long now, long retry_after) {
    const long long wait = retry_after > 0 ? retry_after : 60;
    return now + (wait < kLongestWait ? wait : kLongestWait);
}

inline Waits LoadWaits(const std::string& path, long long now) {
    Waits waits;
    if (std::FILE* file = std::fopen(path.c_str(), "rb")) {
        if (std::fscanf(file, "%lld %lld", &waits.requests, &waits.reports) != 2) waits = {};
        std::fclose(file);
    }
    // A clock set back would make the wait longer than any the server gives.
    if (waits.requests > now + kLongestWait) waits.requests = now + kLongestWait;
    if (waits.reports > now + kLongestWait) waits.reports = now + kLongestWait;
    return waits;
}

inline void SaveWaits(const std::string& path, const Waits& waits) {
    if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
        const std::string text = std::to_string(waits.requests) + " " + std::to_string(waits.reports);
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
    }
}

// ---- the pictures of a list, tried one after another ----

// How one download went.
enum class Tried {
    used,     // loaded and kept
    unfit,    // loaded, but not a picture this shows (BackgroundArt::CheckPicture)
    broken,   // the CDN answered, but not with a picture: that link fails
    silent,   // the CDN did not answer for this link
    trouble,  // the CDN's own trouble, or the app is closing: no word on the link
};
enum class Outcome {
    used,
    none,      // no picture of the list can be shown
    later,     // nothing now: trouble, or a wait was told
};
// What a report gave: the other links, nothing (not reported, or refused), or that all asking has to wait.
struct Reply {
    std::optional<std::vector<BackgroundArt::Candidate>> others;
    bool wait = false;
};

// Downloads of one list at most: the first link and the server's 4 others (MOST_REPLACEMENTS), and one more.
inline constexpr int kTries = 6;
// As many failing links as this, and a refused report: it is this console's network.
inline constexpr int kNetworkFault = 5;

// The candidates tried from `from` on (round to the start), but never `skip`; `list` and `index` are
// the picked one's afterwards. `attempt(candidate, index)` downloads and keeps one; `report(candidate,
// failed)` is told of a link that fails (`failed`: how many did so far). At most `tries` downloads.
template <class Attempt, class Report>
Outcome PickPicture(std::vector<BackgroundArt::Candidate>& list, int& index, int from, const std::string& skip,
                    Attempt&& attempt, Report&& report, int tries = kTries) {
    std::set<std::string> tried;
    int failed = 0;
    bool silent = false;
    for (int step = 0; static_cast<int>(tried.size()) < tries && step < static_cast<int>(list.size()); ++step) {
        const int count = static_cast<int>(list.size());
        index = ((from % count) + count + step) % count;
        const BackgroundArt::Candidate candidate = list[static_cast<std::size_t>(index)];
        if (candidate.url == skip || !tried.insert(candidate.url).second) continue;
        const Tried got = attempt(candidate, index);
        if (got == Tried::used) return Outcome::used;
        if (got == Tried::trouble) return Outcome::later;
        if (got != Tried::broken && got != Tried::silent) continue;
        silent = silent || got == Tried::silent;
        Reply reply = report(candidate, ++failed);
        if (reply.wait) return Outcome::later;
        if (reply.others) {
            list = std::move(*reply.others);
            from = 0;
            step = -1;
        }
    }
    // A CDN that does not answer says nothing about the picture: no "no art" note for it.
    return silent ? Outcome::later : Outcome::none;
}

} // namespace Eden::ArtServer
