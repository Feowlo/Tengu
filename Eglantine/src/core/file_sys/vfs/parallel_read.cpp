// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <list>
#include <mutex>
#include <system_error>
#include <thread>

#include "common/fs/file.h"
#include "common/thread.h"
#include "core/file_sys/vfs/parallel_read.h"

namespace FileSys {

namespace {

struct Settings {
    std::atomic<unsigned> helpers{0};
    std::atomic<std::size_t> part{64 << 10};
    std::atomic<s64> look_again{0};

    void Look() {
        using Clock = std::chrono::steady_clock;
        const s64 now = Clock::now().time_since_epoch().count();
        if (now < look_again.load(std::memory_order_relaxed)) {
            return;
        }
        const char* const count = std::getenv("EDEN_FS_PARALLEL");
        const char* const kib = std::getenv("EDEN_FS_PARALLEL_KIB");
        helpers.store(count != nullptr ? std::min(static_cast<unsigned>(std::strtoul(count, nullptr, 10)), 6U) : 0U,
                      std::memory_order_relaxed);
        part.store(std::clamp<std::size_t>(kib != nullptr ? std::strtoull(kib, nullptr, 10) : 64, 16, 16 * 1024) << 10,
                   std::memory_order_relaxed);
        look_again.store(now + Clock::duration{std::chrono::seconds{1}}.count(), std::memory_order_relaxed);
    }
};

// A read under way. It lives on its reader's stack: the reader leaves only when no helper is at it.
struct Job {
    const Common::FS::IOFile& file;
    u8* data;
    std::size_t length;
    s64 offset;
    std::size_t part;
    std::atomic<std::size_t> next{0};     // where the next part begins
    std::atomic<std::size_t> reached{0};  // up to where there is no gap (set to length first)
    std::atomic<bool> refused{false};     // no positional read here (IOFile::ReadAt)
    unsigned at_it{0};                    // helpers (the pool's mutex)

    bool PartsLeft() const {
        return next.load(std::memory_order_relaxed) < length;
    }

    void Work() {
        for (;;) {
            const std::size_t at = next.fetch_add(part, std::memory_order_relaxed);
            if (at >= length) {
                return;
            }
            const std::size_t want = std::min(part, length - at);
            const std::size_t got = file.ReadAt(data + at, want, offset + static_cast<s64>(at));
            if (got == SIZE_MAX) {
                refused.store(true, std::memory_order_relaxed);
                return;
            }
            if (got < want) {
                std::size_t seen = reached.load(std::memory_order_relaxed);
                while (at + got < seen && !reached.compare_exchange_weak(seen, at + got, std::memory_order_relaxed)) {
                }
            }
        }
    }
};

class Pool {
public:
    void Run(Job& job, unsigned helpers) {
        const std::size_t parts = (job.length + job.part - 1) / job.part;
        const unsigned wanted = static_cast<unsigned>(std::min<std::size_t>(helpers, parts - 1));
        {
            std::scoped_lock lock{mutex};
            while (threads < helpers && Start()) {
            }
            jobs.push_back(&job);
        }
        for (unsigned i = 0; i < wanted; ++i) {
            work.notify_one();
        }
        job.Work();
        std::unique_lock lock{mutex};
        jobs.remove(&job);
        done.wait(lock, [&job] { return job.at_it == 0; });
    }

private:
    bool Start() { // (mutex)
        try {
            std::thread{[this] { Loop(); }}.detach();
        } catch (const std::system_error&) {
            return false; // (the reader does without)
        }
        ++threads;
        return true;
    }

    void Loop() {
        Common::SetCurrentThreadName("FS:parallel");
        std::unique_lock lock{mutex};
        for (;;) {
            const auto found = std::find_if(jobs.begin(), jobs.end(), [](const Job* job) { return job->PartsLeft(); });
            if (found == jobs.end()) {
                work.wait(lock);
                continue;
            }
            Job& job = **found;
            ++job.at_it;
            lock.unlock();
            job.Work();
            lock.lock();
            if (--job.at_it == 0) {
                done.notify_all();
            }
        }
    }

    std::mutex mutex;
    std::condition_variable work, done;
    std::list<Job*> jobs;
    unsigned threads{0};
};

} // namespace

std::size_t ReadAtInParallel(const Common::FS::IOFile& file, u8* data, std::size_t length, s64 offset) {
    static Settings settings;
    settings.Look();
    const unsigned helpers = settings.helpers.load(std::memory_order_relaxed);
    const std::size_t part = settings.part.load(std::memory_order_relaxed);
#ifndef _WIN32
    if (helpers != 0 && length >= 2 * part) {
        // (Never destroyed: its threads may outlast the statics.)
        static Pool& pool = *new Pool;
        Job job{file, data, length, offset, part};
        job.reached.store(length, std::memory_order_relaxed);
        pool.Run(job, helpers);
        return job.refused.load(std::memory_order_relaxed) ? SIZE_MAX : job.reached.load(std::memory_order_relaxed);
    }
#endif
    return file.ReadAt(data, length, offset);
}

} // namespace FileSys
