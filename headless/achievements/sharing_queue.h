// SPDX-License-Identifier: GPL-3.0-or-later
// Achievements that are not confirmed yet, on their way to the server that counts them (the confirming server (not in this repository)). A game session
// notes here what it saw being earned; the launcher sends it later (sharing.h). Nothing here touches the network.
//
// <state>/sharing.txt, a line for each: "<title> <id> <hash of the rule> <build ID>". No time, no user, no console.
#pragma once
#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#ifndef EDEN_HAS_APP_SECRET
#define EDEN_HAS_APP_SECRET 0 // (CMakeLists.txt: 1 when the build was given the secret that signs what is sent, app_signature.h)
#endif

namespace Eden::Achievements::Sharing {

// The server, "https://<host>" without a slash at its end. Empty: there is none, and nothing is kept, sent or fetched.
// the confirming server (not in this repository) says how it is set up.
inline constexpr std::string_view kServer = "https://confirm.feowlo.workers.dev";

// The list as a plain file at another host (the confirming server (not in this repository)), asked when the server does not give it. Nothing is sent there.
inline constexpr std::string_view kMirror = "https://feowlo.github.io/confirmed-achievements";

// False: this build has no secret to sign with. It notes and sends nothing; the list is fetched all the same.
inline constexpr bool kCanSend = EDEN_HAS_APP_SECRET != 0;

inline constexpr std::size_t kMaxQueue = 200; // what comes after is dropped

struct Unlocked {
    std::string title, id, rule, build; // 16 hex digits, the list's ID, 16 hex digits, 16 hex digits
    bool operator==(const Unlocked&) const = default;
};

inline bool IsHex16(std::string_view text) {
    return text.size() == 16 && text.find_first_not_of("0123456789ABCDEF") == std::string_view::npos;
}
inline bool IsId(std::string_view text) {
    return !text.empty() && text.size() <= 80 &&
           text.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.:-") == std::string_view::npos;
}
inline bool Valid(const Unlocked& u) { return IsHex16(u.title) && IsId(u.id) && IsHex16(u.rule) && IsHex16(u.build); }

inline std::string QueueFile(const std::string& state) { return state + "/sharing.txt"; }
inline std::string Line(const Unlocked& u) { return u.title + " " + u.id + " " + u.rule + " " + u.build + "\n"; }

// What waits, each once. A line that is not one (cut off, damaged) is left out.
inline std::vector<Unlocked> Queue(const std::string& state) {
    std::vector<Unlocked> out;
    std::FILE* file = std::fopen(QueueFile(state).c_str(), "rb");
    if (!file) return out;
    char line[256];
    while (out.size() < kMaxQueue && std::fgets(line, sizeof(line), file)) {
        const std::string_view text(line);
        if (text.empty() || text.back() != '\n') continue;
        Unlocked u;
        std::size_t at = 0;
        for (std::string* part : {&u.title, &u.id, &u.rule, &u.build}) {
            const std::size_t end = std::min(text.find_first_of(" \n", at), text.size());
            *part = text.substr(at, end - at);
            at = std::min(end + 1, text.size());
        }
        if (at == text.size() && Valid(u) && std::find(out.begin(), out.end(), u) == out.end()) out.push_back(std::move(u));
    }
    std::fclose(file);
    return out;
}

// Adds one. False: it is there already, the queue is full, or it could not be written.
inline bool Note(const std::string& state, const Unlocked& u) {
    if (!Valid(u)) return false;
    const auto queue = Queue(state);
    if (queue.size() >= kMaxQueue || std::find(queue.begin(), queue.end(), u) != queue.end()) return false;
    const int fd = ::open(QueueFile(state).c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return false;
    const std::string line = "\n" + Line(u); // (after a line that was cut off, a new one begins all the same)
    const bool ok = ::write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size());
    return ::close(fd) == 0 && ok;
}

inline void Forget(const std::string& state) { (void)::unlink(QueueFile(state).c_str()); }

} // namespace Eden::Achievements::Sharing
