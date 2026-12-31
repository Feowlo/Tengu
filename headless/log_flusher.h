// SPDX-License-Identifier: GPL-3.0-or-later
// Log streams without storage stalls. On the console a small write to a file under /data takes
// ~25 ms or more, and the GL driver's batch summary line on the unbuffered stderr held up present
// for ~300 ms every 10000 draws. The streams' descriptors cannot be pointed at a pipe there
// (fcntl(F_DUPFD): EINVAL, dup2: EPERM), so both streams are fully buffered and a background
// thread writes them out once a second. A thread that prints only waits for the storage when it
// prints while that write is going on, or when a second's lines overfill the buffer. Lines still
// buffered when the process is killed are lost (a second's worth); the crash handler writes them
// out (crash_report.cpp). To find a fault that kills the process anyway, Settings > Diagnostics >
// "Write logs at once" has every line written as it comes, as before: stderr unbuffered, stdout
// by lines, and games stutter again.
//
// (EglantinePS5) A print never waits for the storage (EDEN_LOG_FRONT=1, the default when lines are
// buffered): fprintf and vfprintf to stderr or stdout are wrapped for the whole program
// (--wrap, tools/link-headless-native.sh; log_front.cpp) to format into memory (a mutex held for the
// copy), and the thread hands the text to the file streams once a second. The console's C library
// has no funopen, so the streams themselves stay; fputs, fwrite and the rest still go to them.
// A write to /data can take ~0.9 s on a busy or nearly full drive; the RADV
// winsys prints while it holds the lock every frame needs to free memory, so with the buffered file
// stream a print during the thread's write stalled a frame for that long (a racing game, 30
// stalls of 0.4-0.9 s in a race). Past kLimit waiting (the thread stuck on the drive) lines are
// dropped, and the count said, rather than wait. EDEN_LOG_FRONT=0: the file streams directly.
// The waiting text is in fixed memory, never the heap's: it used to be a std::string, grown with the
// front locked. A thread growing it waited for the heap's growth lock, whose holder, short of memory,
// printed what the memory service had given back and waited for the front: both for good, and with
// them the game (an adventure game, run 374 at 522 s; stderr.log ends in that second).
//
// (EglantinePS5) The same thread keeps both files within their caps (Watch, log_caps.h): a file past
// its cap is copied to its ".prev.log" and started over on the same descriptor (RotateStream), so a
// 24 h session keeps at most two caps of each. With "Write logs at once" the thread runs too, for
// the caps only.
//
// (EglantinePS5) Settings > Diagnostics > Logs off (logs_switch.h): both streams write to /dev/null
// (Discard) and their files are left as the last session with logs wrote them; the thread still runs
// (its tick, the second pass of the cleanup after a game). Redirect moves them between the two
// before a game when the setting changed.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "log_caps.h"
#include "storage_writes.h"

namespace Eden {
// Text printed with fprintf to stderr or stdout while on (log_front.cpp), for LogFlusher to write out.
namespace LogFront {
inline constexpr std::size_t kLimit = 1u << 20;
struct Front {
    std::mutex lock;  // (held for copies only: nothing under it allocates, prints or waits)
    std::size_t first = 0, held = 0;  // the text waiting: held bytes from first on, round the end
    std::uint64_t dropped = 0;
    char text[kLimit];
    void Put(const char* from, std::size_t size) {
        std::lock_guard guard{lock};
        if (size > kLimit - held) {
            dropped += size;
            return;
        }
        const std::size_t at = (first + held) % kLimit, before_end = size < kLimit - at ? size : kLimit - at;
        std::memcpy(text + at, from, before_end);
        std::memcpy(text, from + before_end, size - before_end);
        held += size;
    }
    std::size_t Take(char* to, std::size_t most) {
        std::lock_guard guard{lock};
        std::size_t size = held < most ? held : most;
        if (size > kLimit - first) size = kLimit - first;
        std::memcpy(to, text + first, size);
        first = (first + size) % kLimit;
        held -= size;
        return size;
    }
};
inline std::atomic<bool> on{false};
inline Front err, out;
} // namespace LogFront

class LogFlusher {
public:
    LogFlusher() = default;
    LogFlusher(const LogFlusher&) = delete;
    LogFlusher& operator=(const LogFlusher&) = delete;
    ~LogFlusher() { Stop(); }

    // Before Start: the file a stream writes, its previous copy, and its cap (0: none).
    void Watch(std::FILE* stream, std::string path, std::string previous, std::uint64_t cap) {
        Watched& watched = stream == stdout ? watched_out : watched_err;
        watched.stream = stream;
        watched.path = std::move(path);
        watched.previous = std::move(previous);
        watched.cap.store(cap, std::memory_order_relaxed);
    }
    // Once the switches are read (EDEN_LOG_CAP_KB): the caps Watch gave.
    void SetCaps(std::uint64_t stderr_cap, std::uint64_t stdout_cap) {
        watched_err.cap.store(stderr_cap, std::memory_order_relaxed);
        watched_out.cap.store(stdout_cap, std::memory_order_relaxed);
    }
    // Something to run once a second on the thread, after the write (null: nothing).
    void SetTick(void (*function)()) { tick.store(function, std::memory_order_relaxed); }

    // (Settings > Diagnostics > Logs) Whether the files Watch named are kept within their caps: not
    // while the streams write to /dev/null (Discard).
    void SetWatching(bool on) { watching.store(on, std::memory_order_relaxed); }

    // The stream to /dev/null in place of its log file (the file is not touched). Where /dev/null
    // cannot be opened the stream goes on to `path`, appended: a stream freopen failed on is closed,
    // and the C library may hand its FILE to the next fopen. False then.
    static bool Discard(std::FILE* stream, const std::string& path) {
        if (std::freopen("/dev/null", "w", stream) != nullptr) return true;
        const int error = errno;
        if (std::freopen(path.c_str(), "a", stream) != nullptr)
            std::fprintf(stream, "[log] /dev/null could not be opened (%s): the logs go on\n", std::strerror(error));
        return false;
    }

    // (Settings > Diagnostics > Logs changed in the launcher, before a game) Both streams to their
    // files (the last ones set aside as their ".prev.log", as at a start) or to /dev/null, with the
    // buffering Start chose. Between games only: few threads print then, and freopen and setvbuf
    // take each stream's own lock. False: a stream did not get where it was sent.
    bool Redirect(bool to_files) {
        std::lock_guard io{io_mutex};  // (not while the thread flushes or rotates)
        bool done = true;
        for (Watched* watched : {&watched_err, &watched_out}) {
            if (watched->stream == nullptr) continue;
            std::fflush(watched->stream);
            if (to_files) {
                (void)std::rename(watched->path.c_str(), watched->previous.c_str());
                if (std::freopen(watched->path.c_str(), "w", watched->stream) == nullptr) {
                    done = false;
                    (void)Discard(watched->stream, watched->path);  // (not left closed)
                }
                watched->rotations = 0;
                watched->failed = false;
            } else {
                done = Discard(watched->stream, watched->path) && done;
            }
        }
        // (freopen gave the streams the default buffering; /dev/null is never written line by line)
        if (worker.joinable()) (void)SetBuffers(immediate && to_files);
        watching.store(to_files && done, std::memory_order_relaxed);
        return done;
    }

    // The streams must already write to their log files (or /dev/null). At once: every line is
    // written as it comes; the thread then only keeps the caps.
    bool Start(bool at_once = false) {
        if (worker.joinable()) return true;
        immediate = at_once;
        file_err = stderr;
        file_out = stdout;
        if (!SetBuffers(at_once)) return false;
        flush = !at_once;
        if (flush) InstallFronts();
        worker = std::thread([this] { Run(); });
        return true;
    }

    // What the fronts hold, out to the files now (a crash report, an exit).
    static void FlushNow() {
        if (LogFlusher* self = instance.load(std::memory_order_acquire)) {
            self->Drain();
        } else {
            std::fflush(stderr);
            std::fflush(stdout);
        }
    }

    // Writes out what is buffered; the streams stay buffered.
    void Stop() {
        if (!worker.joinable()) return;
        {
            std::lock_guard lock{mutex};
            stopping = true;
        }
        wake.notify_all();
        worker.join();
        // (the fronts stay: a print after this still lands in them; Drain once more writes it out)
        Drain();
    }

private:
    void InstallFronts() {
        const char* value = std::getenv("EDEN_LOG_FRONT");
        if (value != nullptr && value[0] == '0') return;
        fronts = true;
        instance.store(this, std::memory_order_release);
        LogFront::on.store(true, std::memory_order_release);
    }

    // The fronts' text to the file streams (the thread, Stop, FlushNow). The file streams' writes
    // happen with no front locked.
    void Drain() {
        std::lock_guard io{io_mutex};
        if (fronts) {
            for (auto [front, file] : {std::pair{&LogFront::err, file_err}, std::pair{&LogFront::out, file_out}}) {
                static char piece[32 * 1024];  // (under io_mutex)
                std::uint64_t dropped = 0;
                std::size_t all = 0;
                const auto began = std::chrono::steady_clock::now();
                // (one front's worth at most: a thread that prints without end does not keep this one here)
                for (std::size_t written = 0; written < LogFront::kLimit;) {
                    const std::size_t size = front->Take(piece, sizeof piece);
                    if (size == 0) break;
                    std::fwrite(piece, 1, size, file);
                    written += size;
                    all = written;
                }
                {
                    std::lock_guard lock{front->lock};
                    std::swap(dropped, front->dropped);
                }
                if (dropped != 0) {  // (fwrite: an fprintf to the stream would land in the front again)
                    char line[96];
                    const int n = std::snprintf(line, sizeof line, "[log] %llu bytes of lines dropped: the drive took too long\n",
                                                static_cast<unsigned long long>(dropped));
                    if (n > 0) std::fwrite(line, 1, static_cast<std::size_t>(n), file);
                }
                if (all != 0) {
                    std::fflush(file);
                    StorageWrites::Wrote(front == &LogFront::err ? "stderr_log" : "heap_log", all, static_cast<unsigned>((all + 65535) / 65536),
                                         static_cast<std::uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - began).count()));
                }
            }
        }
        std::fflush(file_err);
        std::fflush(file_out);
    }

    struct Watched {
        std::FILE* stream = nullptr;
        std::string path, previous;
        std::atomic<std::uint64_t> cap{0};
        unsigned rotations = 0;
        bool failed = false;
    };

    // (the file streams: with the fronts in place, stderr and stdout are the fronts)
    bool SetBuffers(bool at_once) {
        static char stderr_buffer[64 * 1024], stdout_buffer[64 * 1024];
        if (at_once) {
            return !(std::setvbuf(file_err, nullptr, _IONBF, 0) != 0 ||
                     (std::setvbuf(file_out, stdout_buffer, _IOLBF, sizeof(stdout_buffer)) != 0 &&
                      std::setvbuf(file_out, nullptr, _IONBF, 0) != 0));
        }
        return std::setvbuf(file_err, stderr_buffer, _IOFBF, sizeof(stderr_buffer)) == 0 &&
               std::setvbuf(file_out, stdout_buffer, _IOFBF, sizeof(stdout_buffer)) == 0;
    }

    void Run() {
        bool turn = false;
        for (bool stop = false; !stop;) {
            {
                std::unique_lock lock{mutex};
                stop = wake.wait_for(lock, std::chrono::seconds(1), [this] { return stopping; });
            }
            // (EDEN_QUIET_WRITES) Every 2 s: each write is a turn of the storage's, whatever its size (storage_writes.h).
            turn = !turn;
            if (flush && (turn || stop || !StorageWrites::Quiet())) Drain();
            if (const auto function = tick.load(std::memory_order_relaxed); function != nullptr && !stop) function();
            if (!watching.load(std::memory_order_relaxed)) continue;
            std::lock_guard io{io_mutex};
            for (Watched* watched : {&watched_err, &watched_out}) {
                if (watched->stream == nullptr || watched->failed) continue;
                const int result = LogCaps::RotateStream(watched->stream, watched->path, watched->previous,
                                                         watched->cap.load(std::memory_order_relaxed),
                                                         watched->rotations);
                if (result < 0) {
                    watched->failed = true;
                    std::fprintf(file_err, "[log] %s could not be started over at its cap: it grows on\n",
                                 watched->path.c_str());
                }
            }
        }
    }

    std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    bool flush = true;
    bool immediate = false;                 // Start's at_once
    std::mutex io_mutex;                    // the thread's flush and rotation, and Redirect
    std::atomic<bool> watching{true};       // SetWatching
    std::atomic<void (*)()> tick{nullptr};
    Watched watched_err, watched_out;
    std::FILE* file_err = nullptr;          // the streams to the files (or /dev/null), as Start found them
    std::FILE* file_out = nullptr;
    bool fronts = false;
    static inline std::atomic<LogFlusher*> instance{nullptr};
    std::thread worker;
};
}
