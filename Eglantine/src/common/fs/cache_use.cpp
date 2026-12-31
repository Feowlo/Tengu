// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/time.h>
#endif

#include "common/fs/cache_use.h"
#include "common/logging.h"
#include "common/thread.h"

namespace Common::FS {
namespace {

namespace fs = std::filesystem;
using Seconds = s64; ///< since the epoch

Seconds NowSeconds() {
    return static_cast<Seconds>(std::time(nullptr));
}

std::optional<Seconds> ModifiedAt(const fs::path& path) {
#ifdef _WIN32
    std::error_code ec;
    const auto written = fs::last_write_time(path, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(
        fs::file_time_type::clock::now() - written);
    return NowSeconds() - static_cast<Seconds>(age.count());
#else
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) {
        return std::nullopt;
    }
    return static_cast<Seconds>(info.st_mtime);
#endif
}

/// Sets an existing file's or folder's modification time to `at`, or to now.
bool SetModifiedAt(const fs::path& path, std::optional<Seconds> at) {
#ifdef _WIN32
    std::error_code ec;
    auto when = fs::file_time_type::clock::now();
    if (at) {
        when -= std::chrono::seconds{NowSeconds() - *at};
    }
    fs::last_write_time(path, when, ec);
    return !ec;
#else
    // (utimes: what the NVN direct renderer's PS5 file copies use too, dm/host/plat/plat_ps5.c)
    if (!at) {
        return ::utimes(path.c_str(), nullptr) == 0;
    }
    const timeval times[2]{{static_cast<time_t>(*at), 0}, {static_cast<time_t>(*at), 0}};
    return ::utimes(path.c_str(), times) == 0;
#endif
}

/// Writes `marker` (its modification time is then now). False when it cannot be written.
bool WriteMarker(const fs::path& marker) {
    std::ofstream out(marker, std::ios::trunc);
    out << NowSeconds() << '\n';
    out.close();
    return static_cast<bool>(out);
}

struct Job {
    fs::path path;
    bool marker; ///< false: a file whose modification time is set to now
};

struct Worker {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable done;
    std::deque<Job> jobs;
    std::unordered_map<fs::path::string_type, std::chrono::steady_clock::time_point> last;
    bool started{};
    bool busy{};
};

/// Never destroyed: its detached thread may still use it while the process ends.
Worker& TheWorker() {
    static Worker* const worker = new Worker;
    return *worker;
}

void RunJob(const Job& job) {
    if (job.marker) {
        WriteMarker(job.path);
    } else {
        SetModifiedAt(job.path, std::nullopt);
    }
}

void Run(Worker& worker) {
    Common::SetCurrentThreadName("CacheUse");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    std::unique_lock lock{worker.mutex};
    for (;;) {
        worker.wake.wait(lock, [&] { return !worker.jobs.empty(); });
        const Job job = std::move(worker.jobs.front());
        worker.jobs.pop_front();
        worker.busy = true;
        lock.unlock();
        RunJob(job);
        lock.lock();
        worker.busy = false;
        if (worker.jobs.empty()) {
            worker.done.notify_all();
        }
    }
}

void Queue(const fs::path& path, bool marker) {
    // Once an hour at most: a process that runs for days still marks a cache it keeps using.
    constexpr auto Again = std::chrono::hours{1};
    Worker& worker = TheWorker();
    const auto now = std::chrono::steady_clock::now();
    {
        std::scoped_lock lock{worker.mutex};
        const auto [it, added] = worker.last.try_emplace(path.native(), now);
        if (!added) {
            if (now - it->second < Again) {
                return;
            }
            it->second = now;
        }
        if (!worker.started) {
            try {
                std::thread([&worker] { Run(worker); }).detach();
                worker.started = true;
            } catch (const std::system_error&) {
            }
        }
        if (worker.started) {
            worker.jobs.push_back(Job{path, marker});
            worker.wake.notify_one();
            return;
        }
    }
    RunJob(Job{path, marker}); // (no thread could be made)
}

bool IsHex(std::string_view text) {
    return std::ranges::all_of(text, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

/// 16 hex digits (a title), then nothing or a dot and more; `kind`: the dot and more required.
bool NamedAfterTitle(std::string_view name, bool kind) {
    if (name.size() < 16 || !IsHex(name.substr(0, 16))) {
        return false;
    }
    if (name.size() == 16) {
        return !kind;
    }
    return name[16] == '.' && name.size() > 17;
}

/// The newest modification time of `folder` and everything under it.
std::optional<Seconds> NewestUnder(const fs::path& folder) {
    std::optional<Seconds> newest = ModifiedAt(folder);
    std::error_code ec;
    for (fs::recursive_directory_iterator it{folder, ec}, end; !ec && it != end; it.increment(ec)) {
        if (const auto at = ModifiedAt(it->path()); at && (!newest || *at > *newest)) {
            newest = at;
        }
    }
    return newest;
}

u64 BytesUnder(const fs::path& folder) {
    u64 bytes = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it{folder, ec}, end; !ec && it != end; it.increment(ec)) {
        std::error_code size_ec;
        if (it->is_regular_file(size_ec)) {
            const auto size = it->file_size(size_ec);
            bytes += size_ec ? 0 : size;
        }
    }
    return bytes;
}

void LogRemoved(const fs::path& path, u64 bytes, Seconds used, Seconds now) {
    LOG_INFO(Common_Filesystem, "Cache sweep: removed {} ({} MiB), last used {} days ago",
             path.string(), bytes >> 20, (now - used) / 86400);
}

} // namespace

void MarkCacheFolderUsed(const fs::path& folder) {
    Queue(folder / CacheUseMarkerName, true);
}

void MarkCacheUseFile(const fs::path& marker) {
    Queue(marker, true);
}

void TouchCacheFile(const fs::path& file) {
    Queue(file, false);
}

bool FlushCacheUse(std::chrono::milliseconds timeout) {
    Worker& worker = TheWorker();
    std::unique_lock lock{worker.mutex};
    return worker.done.wait_for(lock, timeout, [&] { return worker.jobs.empty() && !worker.busy; });
}

u64 RemoveStaleCaches(std::span<const StaleCacheRoot> roots, unsigned days) {
    if (days == 0) {
        return 0;
    }
    const Seconds now = NowSeconds();
    const Seconds cutoff = now - static_cast<Seconds>(days) * 86400;
    u64 removed_bytes = 0;
    u64 removed = 0;
    for (const StaleCacheRoot& root : roots) {
        std::vector<fs::path> folders;
        std::map<std::string, std::vector<fs::path>> groups; // by the title, upper case
        std::error_code ec;
        for (fs::directory_iterator it{root.dir, ec}, end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            std::error_code type_ec;
            if (!root.file_groups) {
                if (NamedAfterTitle(name, false) && fs::is_directory(it->path(), type_ec)) {
                    folders.push_back(it->path());
                }
            } else if (NamedAfterTitle(name, true) && fs::is_regular_file(it->path(), type_ec)) {
                std::string title = name.substr(0, 16);
                std::ranges::transform(title, title.begin(), [](char c) {
                    return static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                });
                groups[title].push_back(it->path());
            }
        }
        for (const fs::path& folder : folders) {
            const fs::path marker = folder / CacheUseMarkerName;
            const std::optional<Seconds> own = ModifiedAt(folder);
            std::optional<Seconds> used = ModifiedAt(marker);
            const bool bootstrap = !used;
            if (bootstrap) {
                // Not marked yet (made before markers were): used when its newest entry was written.
                used = NewestUnder(folder);
            } else if (own && *own > *used) {
                used = own;
            }
            if (!used) {
                continue;
            }
            if (*used >= cutoff) {
                if (bootstrap && WriteMarker(marker)) {
                    // The marker keeps that time, and the folder its own (adding the marker changed it).
                    SetModifiedAt(marker, *used);
                    if (own) {
                        SetModifiedAt(folder, *own);
                    }
                }
                continue;
            }
            const u64 bytes = BytesUnder(folder);
            std::error_code remove_ec;
            fs::remove_all(folder, remove_ec);
            if (remove_ec) {
                LOG_WARNING(Common_Filesystem, "Cache sweep: {} could not be removed ({})",
                            folder.string(), remove_ec.message());
                continue;
            }
            LogRemoved(folder, bytes, *used, now);
            removed_bytes += bytes;
            ++removed;
        }
        for (const auto& [title, files] : groups) {
            std::optional<Seconds> used;
            for (const fs::path& file : files) {
                if (const auto at = ModifiedAt(file); at && (!used || *at > *used)) {
                    used = at;
                }
            }
            if (!used || *used >= cutoff) {
                continue;
            }
            u64 bytes = 0;
            for (const fs::path& file : files) {
                std::error_code size_ec;
                std::error_code remove_ec;
                const auto size = fs::file_size(file, size_ec);
                if (fs::remove(file, remove_ec) && !size_ec) {
                    bytes += size;
                }
            }
            LogRemoved(root.dir / (title + ".*"), bytes, *used, now);
            removed_bytes += bytes;
            ++removed;
        }
    }
    if (removed != 0) {
        LOG_INFO(Common_Filesystem, "Cache sweep: {} per-game caches unused for {} days removed ({} MiB)",
                 removed, days, removed_bytes >> 20);
    }
    return removed_bytes;
}

} // namespace Common::FS
