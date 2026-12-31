// SPDX-FileCopyrightText: Copyright 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
// Play time: how long each game has been played, when it was last played and how many sessions.
//
// Counted per game (the base title ID: every version and update of a game together), from the
// moment the game is loaded and starts to run until its session ends. Every profile has its own
// file (FilesOf): the first one config/play-time.txt, which holds everything counted before play time
// was kept per profile, every other one config/play-time/<profile ID>.txt, which starts empty. One
// line a game, newest first:
//
//   PT1
//   0100A00000001000 43200 1797000000 12      title ID, seconds, last played (Unix time), sessions
//
// It is never appended to: every write is the whole file (a temporary written and renamed over
// it), so it holds the latest values or the ones before, never half of either. It keeps at most
// kMaxGames games; past that the ones played longest ago go, so it never grows past ~50 KB.
//
// While a game runs the file is written rarely: once when its session ends, and at most once every
// kCheckpointSeconds of play (Session::Checkpoint, from a thread of its own, never the game's), so
// an end the app does not see loses little. A session leaves a small marker beside the file
// (play-session.txt, or play-time/<profile ID>.session: the game, when the session began, how much of it is counted already, and the
// last time it was known to run). Each checkpoint rewrites that last time in place, and so does a
// crash: the crash handler calls CrashNote() (one clock read and one pwrite, safe in a signal
// handler). The session's own end removes the marker; one still there when the launcher opens
// (RecoverAll, for whoever played, not whoever opens it) is a session that ended without it (a crash, or the app killed), and the time up to its
// last known moment is counted then.
#pragma once
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace Eden::PlayTime {

struct Entry {
    std::uint64_t title = 0;   // base title ID
    std::uint64_t seconds = 0; // played in all
    std::int64_t last = 0;     // Unix time it was last played (its last session's end)
    std::uint32_t sessions = 0;
    bool operator==(const Entry&) const = default;
};

inline constexpr std::size_t kMaxGames = 1000;
inline constexpr int kCheckpointSeconds = 600;
// A session longer than this is not believed (a clock that jumped): it counts this much.
inline constexpr std::uint64_t kLongestSession = 48ull * 3600ull;

// Every version and update of a game counts as the game: an update's ID ends in 800.
inline std::uint64_t BaseTitle(std::uint64_t title) { return title & ~0xFFFull; }

inline std::int64_t Now() {
    return static_cast<std::int64_t>(std::time(nullptr));
}

// ---- the file ----

inline std::vector<Entry> Parse(std::string_view text) {
    std::vector<Entry> entries;
    if (text.substr(0, 4) != "PT1\n") return entries;
    text.remove_prefix(4);
    while (!text.empty() && entries.size() < kMaxGames) {
        const std::size_t end = text.find('\n');
        const std::string line(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        Entry entry;
        char title[17] = {};
        unsigned long long seconds = 0, sessions = 0;
        long long last = 0;
        char extra = 0;
        if (std::sscanf(line.c_str(), "%16[0-9A-Fa-f] %llu %lld %llu %c", title, &seconds, &last, &sessions, &extra) != 4 ||
            std::strlen(title) != 16)
            continue;
        entry.title = BaseTitle(std::strtoull(title, nullptr, 16));
        entry.seconds = seconds;
        entry.last = last;
        entry.sessions = static_cast<std::uint32_t>(std::min<unsigned long long>(sessions, 0xFFFFFFFFull));
        if (entry.title == 0) continue;
        // A game named twice (a hand-edited file): its first line.
        if (std::none_of(entries.begin(), entries.end(), [&](const Entry& e) { return e.title == entry.title; }))
            entries.push_back(entry);
    }
    return entries;
}

// Newest first, at most kMaxGames.
inline std::string Format(std::vector<Entry> entries) {
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.last > b.last; });
    if (entries.size() > kMaxGames) entries.resize(kMaxGames);
    std::string text = "PT1\n";
    char line[96];
    for (const Entry& e : entries) {
        std::snprintf(line, sizeof(line), "%016" PRIX64 " %" PRIu64 " %" PRId64 " %" PRIu32 "\n", e.title, e.seconds, e.last,
                      e.sessions);
        text += line;
    }
    return text;
}

inline bool ReadWhole(const std::string& path, std::string& out) {
    out.clear();
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    char buffer[16384];
    for (;;) {
        const auto count = ::read(fd, buffer, sizeof(buffer));
        if (count <= 0) break;
        out.append(buffer, static_cast<std::size_t>(count));
        if (out.size() > (kMaxGames + 16) * 96) break; // not a file of ours
    }
    ::close(fd);
    return true;
}

// The whole file, written beside it and renamed over it.
inline bool WriteWhole(const std::string& path, std::string_view data) {
    const std::string staged = path + ".tmp";
    const int fd = ::open(staged.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return false;
    bool ok = true;
    for (std::size_t done = 0; ok && done < data.size();) {
        const auto count = ::write(fd, data.data() + done, data.size() - done);
        if (count <= 0) ok = false;
        else done += static_cast<std::size_t>(count);
    }
    ok = ::close(fd) == 0 && ok;
    ok = ok && std::rename(staged.c_str(), path.c_str()) == 0;
    if (!ok) (void)::unlink(staged.c_str());
    return ok;
}

inline std::vector<Entry> Load(const std::string& path) {
    std::string text;
    return ReadWhole(path, text) ? Parse(text) : std::vector<Entry>{};
}

inline const Entry* Find(const std::vector<Entry>& entries, std::uint64_t title) {
    title = BaseTitle(title);
    for (const Entry& entry : entries)
        if (entry.title == title) return &entry;
    return nullptr;
}

// Adds to a game's entry (made if it has none) and writes the file.
inline bool Add(const std::string& path, std::uint64_t title, std::uint64_t seconds, std::int64_t last,
                std::uint32_t sessions) {
    title = BaseTitle(title);
    if (title == 0) return false;
    std::vector<Entry> entries = Load(path);
    auto at = std::find_if(entries.begin(), entries.end(), [&](const Entry& e) { return e.title == title; });
    if (at == entries.end()) {
        entries.push_back({title, 0, 0, 0});
        at = entries.end() - 1;
    }
    at->seconds += std::min(seconds, kLongestSession);
    at->last = std::max(at->last, last);
    at->sessions += sessions;
    return WriteWhole(path, Format(std::move(entries)));
}

// ---- the session marker ----
// "PTS1 <title:16 hex> <start:12> <counted:10> <last:12>\n", every field fixed in width so one
// pwrite rewrites one in place.
inline constexpr std::size_t kMarkerSize = 59;
inline constexpr std::size_t kCountedAt = 35;
inline constexpr std::size_t kLastAt = 46;

// Fixed-width decimal digits, without the C library (safe in a signal handler).
inline void Digits(char* out, std::size_t width, std::uint64_t value) {
    for (std::size_t i = width; i-- > 0;) {
        out[i] = static_cast<char>('0' + value % 10);
        value /= 10;
    }
}

struct Marker {
    std::uint64_t title = 0;
    std::int64_t start = 0;
    std::uint64_t counted = 0;
    std::int64_t last = 0;
};

inline std::string FormatMarker(const Marker& m) {
    char text[kMarkerSize + 1];
    std::snprintf(text, sizeof(text), "PTS1 %016" PRIX64 " %012" PRId64 " %010" PRIu64 " %012" PRId64 "\n", m.title, m.start,
                  m.counted, m.last);
    return std::string(text, kMarkerSize);
}

inline bool ParseMarker(std::string_view text, Marker& m) {
    if (text.size() < kMarkerSize - 1 || text.substr(0, 5) != "PTS1 ") return false;
    const std::string line(text.substr(0, kMarkerSize));
    char title[17] = {};
    unsigned long long counted = 0;
    long long start = 0, last = 0;
    if (std::sscanf(line.c_str(), "PTS1 %16[0-9A-Fa-f] %lld %llu %lld", title, &start, &counted, &last) != 4) return false;
    m.title = BaseTitle(std::strtoull(title, nullptr, 16));
    m.start = start;
    m.counted = counted;
    m.last = last;
    return m.title != 0;
}

// The open marker of the session running now (-1 without one): the crash handler writes into it.
inline std::atomic<int>& MarkerFd() {
    static std::atomic<int> fd{-1};
    return fd;
}

// The crash handler's note: the time now as the session's last moment. One clock read and one
// pwrite, nothing else (no allocation, no lock, no stdio).
inline void CrashNote() noexcept {
    const int fd = MarkerFd().load(std::memory_order_acquire);
    if (fd < 0) return;
    struct timespec now{};
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) return;
    char digits[12];
    Digits(digits, sizeof(digits), static_cast<std::uint64_t>(now.tv_sec < 0 ? 0 : now.tv_sec));
    (void)!::pwrite(fd, digits, sizeof(digits), static_cast<off_t>(kLastAt));
}

// A profile's file and its session's marker, in the settings folder. `profile`: its ID, empty for the
// first profile (settings_store.h, OwnProfile).
struct Files {
    std::string times, marker;
};
inline std::string FolderOf(const std::string& config) { return config + "/play-time"; }
inline Files FilesOf(const std::string& config, const std::string& profile) {
    if (profile.empty()) return {config + "/play-time.txt", config + "/play-session.txt"};
    (void)::mkdir(FolderOf(config).c_str(), 0777);
    const std::string base = FolderOf(config) + "/" + profile;
    return {base + ".txt", base + ".session"};
}

// A game's session, from its start to its end. One at a time; Begin, Checkpoint and End come from
// the session's own threads (main.cpp), never the game's.
class Session {
public:
    Session(std::string file, std::string marker) : file_(std::move(file)), marker_(std::move(marker)) {}
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() { End(); }

    void Begin(std::uint64_t title) {
        End();
        title_ = BaseTitle(title);
        if (title_ == 0) return;
        start_ = std::chrono::steady_clock::now();
        counted_ = 0;
        Marker m{title_, Now(), 0, Now()};
        const std::string text = FormatMarker(m);
        // Written whole before it is used (a temporary renamed), then kept open for the notes.
        if (!WriteWhole(marker_, text)) return;
        const int fd = ::open(marker_.c_str(), O_WRONLY);
        MarkerFd().store(fd, std::memory_order_release);
    }

    // Counts what was played since the last count (at most once every kCheckpointSeconds).
    void Checkpoint() {
        if (title_ == 0) return;
        const std::uint64_t played = Played();
        if (played > counted_) {
            const std::int64_t now = Now();
            if (Add(file_, title_, played - counted_, now, 0)) {
                counted_ = played;
                Note(now);
            }
        }
    }

    // The session ended: what is left of it is counted, with the session itself.
    void End() {
        if (title_ == 0) return;
        const std::uint64_t played = Played();
        (void)Add(file_, title_, played > counted_ ? played - counted_ : 0, Now(), 1);
        const int fd = MarkerFd().exchange(-1, std::memory_order_acq_rel);
        if (fd >= 0) ::close(fd);
        (void)::unlink(marker_.c_str());
        title_ = 0;
    }

    bool Running() const { return title_ != 0; }

private:
    std::uint64_t Played() const {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start_).count());
    }
    // The marker's counted seconds and last moment, in place.
    void Note(std::int64_t now) {
        const int fd = MarkerFd().load(std::memory_order_acquire);
        if (fd < 0) return;
        // (the two fields and the space between them: one write)
        char both[kLastAt + 12 - kCountedAt];
        static_assert(kCountedAt + 10 + 1 == kLastAt);
        Digits(both, 10, std::min<std::uint64_t>(counted_, 9999999999ull));
        both[10] = ' ';
        Digits(both + 11, 12, static_cast<std::uint64_t>(std::max<std::int64_t>(now, 0)));
        (void)!::pwrite(fd, both, sizeof(both), static_cast<off_t>(kCountedAt));
    }

    std::string file_, marker_;
    std::uint64_t title_ = 0;
    std::chrono::steady_clock::time_point start_{};
    std::uint64_t counted_ = 0;
};

// A session whose end the app did not see (its marker is still there): counted up to the last
// moment it was known to run. True when one was found.
inline bool Recover(const std::string& file, const std::string& marker) {
    std::string text;
    if (!ReadWhole(marker, text)) return false;
    Marker m;
    if (ParseMarker(text, m)) {
        const std::int64_t span = m.last - m.start;
        const std::uint64_t played = span > 0 ? static_cast<std::uint64_t>(span) : 0;
        (void)Add(file, m.title, played > m.counted ? played - m.counted : 0, std::max(m.last, m.start), 1);
    }
    (void)::unlink(marker.c_str());
    return true;
}

// The same for every profile: the time goes to the one whose session it was.
inline void RecoverAll(const std::string& config) {
    const Files first = FilesOf(config, {});
    (void)Recover(first.times, first.marker);
    std::vector<std::string> profiles;
    if (DIR* const folder = ::opendir(FolderOf(config).c_str())) {
        constexpr std::string_view end = ".session";
        while (const dirent* const entry = ::readdir(folder)) {
            const std::string_view name{entry->d_name};
            if (name.size() > end.size() && name.substr(name.size() - end.size()) == end)
                profiles.emplace_back(name.substr(0, name.size() - end.size()));
        }
        ::closedir(folder);
    }
    for (const std::string& profile : profiles) {
        const Files files = FilesOf(config, profile);
        (void)Recover(files.times, files.marker);
    }
}

} // namespace Eden::PlayTime
