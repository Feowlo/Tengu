// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// (EglantinePS5) Where the time of the game's file reads goes: "EDEN_STORAGE_READS" in the log, every 10 s with reads in
// them (headless/storage_writes.h). `game`: a read the game asked for, whole. Its parts, on the thread that serves it:
// `disk` (the console's storage), `aes` (Nintendo's encryption), `zstd` (NSZ and NUP), `lz4` (inside Nintendo's own
// format); what is left of `game` is copying, waiting for another thread, and the file tables. The same parts outside
// such a read (start of a game, decoding ahead) have `_other` behind their name. What the game itself unpacks after a
// read is not in it. EDEN_READ_TIMES=0: nothing is timed.
#include <chrono>
#include <cstddef>
#include <cstdlib>

#if defined(__PROSPERO__)
extern "C" void eden_storage_read(const char* who, unsigned long long bytes, unsigned long long ns) __attribute__((weak)); // (headless/performance.cpp)
#endif

namespace FileSys::ReadTimes {

#if defined(__PROSPERO__)
inline bool On() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_READ_TIMES");
        return eden_storage_read != nullptr && !(value != nullptr && value[0] == '0');
    }();
    return on;
}

inline thread_local int in_game_read = 0;

class Timer {
public:
    Timer(const char* in_game_, const char* other_, std::size_t bytes_, bool game_ = false)
        : name{in_game_}, other{other_}, bytes{bytes_}, game{game_}, on{On()} {
        if (on) {
            in_game_read += game ? 1 : 0;
            start = std::chrono::steady_clock::now();
        }
    }
    ~Timer() {
        if (on) {
            const auto ns = std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count();
            eden_storage_read(in_game_read > 0 ? name : other, bytes, static_cast<unsigned long long>(ns));
            in_game_read -= game ? 1 : 0;
        }
    }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

private:
    const char* name;
    const char* other;
    std::size_t bytes;
    bool game;
    bool on;
    std::chrono::steady_clock::time_point start{};
};
#else
class Timer {
public:
    Timer(const char*, const char*, std::size_t, bool = false) {}
    ~Timer() {}
};
#endif

struct Game : Timer {
    explicit Game(std::size_t bytes_) : Timer{"game", "game", bytes_, true} {}
};
struct Disk : Timer {
    explicit Disk(std::size_t bytes_) : Timer{"disk", "disk_other", bytes_} {}
};
struct Aes : Timer {
    explicit Aes(std::size_t bytes_) : Timer{"aes", "aes_other", bytes_} {}
};
struct Zstd : Timer {
    explicit Zstd(std::size_t bytes_) : Timer{"zstd", "zstd_other", bytes_} {}
};
struct Lz4 : Timer {
    explicit Lz4(std::size_t bytes_) : Timer{"lz4", "lz4_other", bytes_} {}
};

} // namespace FileSys::ReadTimes
