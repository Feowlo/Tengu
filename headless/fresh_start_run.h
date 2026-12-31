// SPDX-License-Identifier: GPL-3.0-or-later
// The console's part of fresh_start.h: leaving this process for a fresh one, and what the log
// says about it. Called on the main thread between games only (main.cpp's session loop): the
// game's core, renderer and threads are gone, so everything a game's stop writes is written.
//
// The caches a game keeps on storage are never removed or changed here. They are written by the
// game's stop itself, before this code runs, the same as when the launcher comes back in the
// same process:
//   - the NVN direct renderer's translated shaders (vk_recompiled.bin and .use), its pipeline
//     cache and prewarm list (vk_pipelines*.bin, vk_pipelines.keys) and the texture store's use
//     list: nvn_direct_park (video_core/nvn_direct/nvn_shutdown.c) saves the pipeline cache a
//     last time and joins every thread of the replay, the writer of vk_recompiled.bin after it
//     has written what was queued;
//   - the Vulkan renderer's pipeline cache: PipelineCache's destructor (vk_pipeline_cache.cpp);
//   - the JIT block lists and the fastmem sites list: main.cpp, before the core shuts down
//     (jit_list.Finish, eden_fastmem64_save_sites);
//   - the driver's shader cache (cache/radv): Mesa writes each entry when it is made and closes
//     its files with the device.
// CachesLine looks at those files afterwards and says what it found (sizes, how long ago the
// newest was written, and whether a file is still being written: a ".tmp" or ".new" beside a
// cache that changed in the last seconds), and Leave waits for such a write before it goes.
#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <thread>

#include "boot_trace.h"
#include "diagnostics.h"
#include "fresh_start.h"
#include "native_directory.h"
#include "performance.h"
#include "storage_paths.h"

extern "C" int eden_restart_app(void); // src/lifecycle.c: returns only when the system refuses

namespace Eden::FreshStart {

struct CacheGroup {
    unsigned files = 0;
    std::uint64_t bytes = 0;
    long long newest_age_s = -1; // -1: no file
    unsigned writing = 0;        // temporary files written in the last seconds
    bool more = false;           // not all of it was looked at
};

namespace detail {
inline constexpr unsigned kMostFiles = 3000;
inline constexpr long long kWritingSeconds = 15;

inline void Count(const std::string& path, const struct stat& info, std::time_t now, CacheGroup& group) {
    ++group.files;
    group.bytes += static_cast<std::uint64_t>(info.st_size > 0 ? info.st_size : 0);
    const long long age = static_cast<long long>(now) - static_cast<long long>(info.st_mtime);
    if (group.newest_age_s < 0 || age < group.newest_age_s) group.newest_age_s = age < 0 ? 0 : age;
    const std::string_view name{path};
    if ((name.ends_with(".tmp") || name.ends_with(".new")) && age <= kWritingSeconds) ++group.writing;
}

inline void Walk(const std::string& path, int depth, std::time_t now, CacheGroup& group) {
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) return;
    if (!S_ISDIR(info.st_mode)) {
        Count(path, info, now, group);
        return;
    }
    if (depth >= 4) return;
    std::error_code error;
    for (const auto& entry : Eden::ReadNativeDirectory(path, error)) {
        if (group.files >= kMostFiles) {
            group.more = true;
            return;
        }
        Walk(entry.path().string(), depth + 1, now, group);
    }
}

// What of a cache folder belongs to the title: the entries named after it (<title>/, <title>.<suffix>/,
// <TITLE>.<kind>), whatever the letters' case. Title 0: nothing.
inline CacheGroup OfTitle(const std::string& root, std::uint64_t title, std::time_t now) {
    CacheGroup group;
    if (title == 0 || !Eden::DirectoryExists(root)) return group;
    char id[17];
    std::snprintf(id, sizeof(id), "%016llx", static_cast<unsigned long long>(title));
    std::error_code error;
    for (const auto& entry : Eden::ReadNativeDirectory(root, error)) {
        std::string name = entry.path().filename().string();
        for (char& c : name)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (name.find(id) != std::string::npos) Walk(entry.path().string(), 1, now, group);
    }
    return group;
}

inline void Describe(std::string& line, const char* name, const CacheGroup& group) {
    if (!line.empty()) line += "; ";
    line += name;
    if (group.files == 0) {
        line += " none";
        return;
    }
    char text[96];
    std::snprintf(text, sizeof(text), " %u%s files, %llu MiB, newest written %lld s ago", group.files,
                  group.more ? "+" : "", static_cast<unsigned long long>(group.bytes >> 20), group.newest_age_s);
    line += text;
}
} // namespace detail

// The title's caches on storage as they are now, for the log; *writing: files still being written.
inline std::string CachesLine(std::uint64_t title, unsigned* writing) {
    const std::time_t now = std::time(nullptr);
    const std::string cache = Eden::UserDir() + "/cache";
    const struct {
        const char* name;
        CacheGroup group;
    } groups[] = {
        {"translated shaders and pipelines (cache/nvn_direct)", detail::OfTitle(cache + "/nvn_direct", title, now)},
        {"pipeline cache (cache/shader)", detail::OfTitle(cache + "/shader", title, now)},
        {"JIT block and fastmem lists (cache/jit)", detail::OfTitle(cache + "/jit", title, now)},
        {"textures (texture-cache)", detail::OfTitle(Eden::DataDir() + "/texture-cache", title, now)},
        {"driver shaders (cache/radv)", [&] {
             CacheGroup group;
             const std::string radv = Eden::DataDir() + "/cache/radv";
             if (Eden::DirectoryExists(radv)) detail::Walk(radv, 1, now, group);
             return group;
         }()},
    };
    std::string line;
    *writing = 0;
    for (const auto& entry : groups) {
        detail::Describe(line, entry.name, entry.group);
        *writing += entry.group.writing;
    }
    return line;
}

// Whether a restart was refused in this process: it is not asked for again.
inline bool& Refused() {
    static bool refused = false;
    return refused;
}

// Leaves this process for a fresh one that follows `request` (fresh_start.h). `after_game`: a
// game ran in this process, so its caches are looked at first. `stay`: why this process carries
// on instead (nullptr: it may leave). Returns when the process carries on: `stay` was given, the
// note could not be written, or the system refused the restart; then nothing was changed, except
// that the heap's empty spaces went back to the pool.
inline void Leave(const std::string& note, Request request, std::uint64_t title, bool after_game, const char* stay) {
    const char* const moment = after_game ? "after the game" : "after the launcher";
    Eden::Performance::MemorySummary(moment);
    if (stay == nullptr && Refused()) stay = "the system refused to start the app again earlier";
    const std::string target = request.next == Next::game
        ? "relaunching for " + request.game + " (origin " +
              (request.origin == 1 ? "library" : request.origin == 2 ? "ps5 home" : "home") +
              (request.forwarded ? ", forwarded" : "") + (request.exit_after_game ? ", exit after game" : "") +
              (request.retries != 0 ? ", retry " + std::to_string(request.retries) : "") + ")"
        : std::string{"relaunching for the launcher ("} + (request.library ? "library" : "home") +
              (request.notice.empty() ? "" : ", with a notice") + ")";
    if (stay == nullptr && after_game) {
        // Everything the game's stop writes is written by now (the file's first lines). A write
        // that is still going on is waited for; one that does not end keeps the process. The
        // pipeline cache's background write (closing.h wait_saves) first, whole.
        if (auto* const wait_saves = Eden::Closing::wait_saves.load()) wait_saves();
        unsigned writing = 0;
        std::string caches = CachesLine(title, &writing);
        for (int wait = 0; writing != 0 && wait < 10; ++wait) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            caches = CachesLine(title, &writing);
        }
        Eden::Report("fresh start", ("caches saved before the fresh start: " + caches +
                                     (writing != 0 ? "; a cache file is still being written" : "; no write going on")).c_str());
        if (writing != 0) stay = "a cache file is still being written";
    }
    if (stay == nullptr) {
        request.at_ms = WallMs();
        if (!Write(note, request)) stay = "the note for the next start could not be written";
    }
    if (stay == nullptr) {
        Eden::Report("fresh start", target.c_str());
        Eden::BootTrace::Line("fresh start: %s", target.c_str());
        std::fflush(nullptr);
        // The lines above reach the log files (log_flusher.h writes them out once a second; the
        // flush here already did, this covers a write of its own that was going on).
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const int refused = eden_restart_app();
        // Still here. A zero answer: the system took the request and ends the process shortly.
        for (int wait = 0; refused == 0 && wait < 80; ++wait) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        (void)std::remove(note.c_str());
        Refused() = true;
        char text[96];
        std::snprintf(text, sizeof(text), "the system did not start the app again (%#x)", static_cast<unsigned>(refused));
        Eden::Report("fresh start", (std::string{text} + "; carrying on in this process").c_str());
    } else {
        Eden::Report("fresh start", (std::string{"staying in this process ("} + stay + "); not " + target).c_str());
    }
    // The same process goes on: what the game left goes back to the pool as far as it can (the
    // heap's empty arenas and spaces, the caches of freed blocks that kept them, the pool's top),
    // the log says what went back and what is still held by kind, and what the next game starts
    // from (performance.cpp SessionCleanup; EDEN_SESSION_CLEANUP=0: the heap's trim alone, as
    // before). On-disk caches are not touched. A second pass follows ten seconds later.
    const std::size_t returned = Eden::Performance::SessionCleanup(moment);
    Eden::Performance::MemorySummary(after_game ? "after the game, cleaned up in the same process"
                                                : "after the launcher, cleaned up in the same process");
    (void)returned;
}

// The game starts now, in this process: what the launcher left goes back first (its heap held 230 MiB with 9 in use), and
// the log says what the game starts from, against the app's start. The second pass of the cleanup after the last game does
// not run into this one's start.
inline void BeforeGame(bool from_launcher) {
    Eden::Performance::CancelSessionCleanupLater();
    if (from_launcher) (void)Eden::Performance::SessionCleanup("after the launcher", true);
    Eden::Performance::MemorySummary("at game start");
}

} // namespace Eden::FreshStart
