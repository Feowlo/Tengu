// SPDX-License-Identifier: GPL-3.0-or-later
// What the app writes to the console's storage, by writer: writes, bytes, time, and the slow ones, as one line every
// 10 s while the logs are on (performance.cpp, AliveWriter): "EDEN_STORAGE_WRITES".
//
// The console's storage answers a write in a few ms until it is behind; then each takes ~0.96 s whatever its size and its
// file. Guessed: a shared limit after too many small writes. Seen: a racing game's alive record came every
// ~0.96 s instead of 0.5 (run 377, run 378), and every 4.8 s once the GPU memory log wrote up to 50 times a second beside
// it (run 379); a digging game with that log kept its 0.5 s (run 379). So a regular writer gathers what it has and
// writes it at once, and this line shows who does not.
//
// EDEN_QUIET_WRITES=0: the writers' times as before (alive record, GPU memory log, notes, logs, shader translations).
//
// Mesa's shader cache and the elevation, update and network helpers count for themselves or not at all.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Eden::StorageWrites {
inline bool Quiet() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_QUIET_WRITES");
        return !(value != nullptr && value[0] == '0');
    }();
    return on;
}

inline constexpr std::uint64_t kSlowNs = 100'000'000;
struct Writer {
    std::atomic<const char*> who{nullptr};
    std::atomic<std::uint64_t> writes{0}, bytes{0}, ns{0}, slow{0}, longest{0}; // since the last line
    std::atomic<std::uint64_t> all_writes{0}, all_bytes{0};
};
inline Writer writers[24];
// What is read, by part (core/file_sys/read_times.h), in the same form: "EDEN_STORAGE_READS".
inline Writer readers[24];

// After a write, by the thread that made it: no lock, no allocation. `who`: a string constant.
inline void Wrote(const char* who, std::uint64_t bytes, unsigned writes, std::uint64_t ns, Writer (&table)[24] = writers) noexcept {
    for (Writer& writer : table) {
        const char* name = writer.who.load(std::memory_order_acquire);
        if (name == nullptr && writer.who.compare_exchange_strong(name, who, std::memory_order_acq_rel)) name = who;
        if (name != who && std::strcmp(name, who) != 0) continue;
        writer.writes.fetch_add(writes, std::memory_order_relaxed);
        writer.bytes.fetch_add(bytes, std::memory_order_relaxed);
        writer.ns.fetch_add(ns, std::memory_order_relaxed);
        writer.all_writes.fetch_add(writes, std::memory_order_relaxed);
        writer.all_bytes.fetch_add(bytes, std::memory_order_relaxed);
        if (ns >= kSlowNs) writer.slow.fetch_add(1, std::memory_order_relaxed);
        std::uint64_t longest = writer.longest.load(std::memory_order_relaxed);
        while (ns > longest && !writer.longest.compare_exchange_weak(longest, ns, std::memory_order_relaxed)) {}
        return;
    }
}

// The line of the time since the last one, into `text`; one caller. The counts start over.
inline std::size_t Line(char* text, std::size_t size, double seconds, Writer (&table)[24] = writers) noexcept {
    std::uint64_t writes = 0, bytes = 0, slow = 0, all_writes = 0, all_bytes = 0;
    char parts[1400];
    std::size_t used = 0;
    parts[0] = '\0';
    for (Writer& writer : table) {
        const char* const who = writer.who.load(std::memory_order_acquire);
        if (who == nullptr) break;
        const std::uint64_t w = writer.writes.exchange(0, std::memory_order_relaxed), b = writer.bytes.exchange(0, std::memory_order_relaxed),
                            ns = writer.ns.exchange(0, std::memory_order_relaxed), s = writer.slow.exchange(0, std::memory_order_relaxed),
                            longest = writer.longest.exchange(0, std::memory_order_relaxed);
        all_writes += writer.all_writes.load(std::memory_order_relaxed);
        all_bytes += writer.all_bytes.load(std::memory_order_relaxed);
        if (w == 0) continue;
        writes += w, bytes += b, slow += s;
        const int n = std::snprintf(parts + used, sizeof parts - used, " | %s %llu/%lluKiB %llums slow=%llu max=%llums", who,
                                    static_cast<unsigned long long>(w), static_cast<unsigned long long>((b + 1023) >> 10),
                                    static_cast<unsigned long long>(ns / 1'000'000), static_cast<unsigned long long>(s),
                                    static_cast<unsigned long long>(longest / 1'000'000));
        if (n < 0 || static_cast<std::size_t>(n) >= sizeof parts - used) { parts[used] = '\0'; break; }
        used += static_cast<std::size_t>(n);
    }
    if (&table == &readers) {
        if (writes == 0) return 0;
        const int n = std::snprintf(text, size, "EDEN_STORAGE_READS %.1fs%s\n", seconds, parts);
        return n < 0 ? 0 : static_cast<std::size_t>(n) < size ? static_cast<std::size_t>(n) : size - 1;
    }
    const int n = std::snprintf(text, size, "EDEN_STORAGE_WRITES %.1fs quiet=%d writes=%llu kib=%llu slow=%llu so_far=%llu/%lluKiB%s\n", seconds,
                                Quiet() ? 1 : 0, static_cast<unsigned long long>(writes), static_cast<unsigned long long>((bytes + 1023) >> 10),
                                static_cast<unsigned long long>(slow), static_cast<unsigned long long>(all_writes),
                                static_cast<unsigned long long>((all_bytes + 1023) >> 10), parts);
    return n < 0 ? 0 : static_cast<std::size_t>(n) < size ? static_cast<std::size_t>(n) : size - 1;
}
} // namespace Eden::StorageWrites
