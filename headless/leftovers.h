// SPDX-License-Identifier: GPL-3.0-or-later
// What a stopped app left (closed, crashed, killed, the console switched off or put to rest):
// deleted at the next start, on a thread below everything else and before any new download or
// install begins. A drive that appears later is swept when it does.
//
// A "place" is a folder our work goes beside: <place>/mods, <place>/mod-downloads and
// <place>/browser-downloads. The places used are written down, so a folder chosen before (on a
// USB drive, say) is still swept. Only names this app makes are deleted, inside folders of its
// own, and a link is never followed. Only a browser download the player paused stays, for
// BrowserJobs::kKeepDays.
//
// Not swept here: the library's own downloads (.remote-downloads/, which go on where they
// stopped: remote/remote.h) and a self update's work folder (self_update_helper, a process of
// its own that may still be at work).
#pragma once
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <ctime>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "browser_download/jobs.h"
#include "disk_files.h"
#include "mod_source.h"
#include "mod_temp.h"

namespace Eden::Leftovers {

struct Setup {
    std::string list;                // the file the places are written down in ("": not kept)
    std::vector<std::string> places; // the game files folder, and the default one
    std::vector<std::pair<std::string, std::string>> half_written; // folder, the ending to delete; Disk::kReady: whole, moved to its place when that is empty
    std::vector<std::string> files;  // single files
    std::function<std::vector<std::pair<std::string, std::string>>()> more; // as half_written, asked for on the thread that deletes
};
struct Removed {
    std::uint64_t files = 0, bytes = 0;
};

namespace detail {
struct State {
    std::mutex lock; // held over a sweep: a job waits for it
    Setup setup;
    std::set<std::string> swept;
    std::atomic<bool> started{false}, first_done{false}, watch{false};
};
inline State& Shared() {
    static State state;
    return state;
}

// What is in a tree (a link counts as one file of no size).
inline Removed Measure(const std::string& path, int depth = 0) {
    Removed found;
    if (BrowserJobs::IsRealFolder(path)) {
        std::vector<std::string> names;
        if (depth < 48) (void)BrowserJobs::NamesIn(path, &names);
        for (const std::string& name : names) {
            const Removed in = Measure(path + "/" + name, depth + 1);
            found.files += in.files;
            found.bytes += in.bytes;
        }
    } else if (const std::int64_t size = BrowserJobs::SizeOf(path); size >= 0) {
        found = {1, static_cast<std::uint64_t>(size)};
    } else if (::access(path.c_str(), F_OK) == 0) {
        found = {1, 0};
    }
    return found;
}
inline void Unlink(const std::string& path, Removed* removed) {
    const std::int64_t size = BrowserJobs::SizeOf(path);
    if (::unlink(path.c_str()) != 0) return;
    ++removed->files;
    if (size > 0) removed->bytes += static_cast<std::uint64_t>(size);
}
inline std::vector<std::string> Names(const std::string& folder) {
    std::vector<std::string> names;
    if (BrowserJobs::IsRealFolder(folder)) (void)BrowserJobs::NamesIn(folder, &names);
    return names;
}

// The files written beside their place and then moved into it, in the installed mods: the source
// note (mod_source.h) and a cheat file (cheats_files.h).
inline void HalfWrittenInMods(const std::string& mods, Removed* removed) {
    const std::string note = std::string{ModInstall::kSource} + ".new";
    for (const std::string& title : Names(mods)) {
        if (title.size() != 16 || title.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) continue;
        for (const std::string& mod : Names(mods + "/" + title)) {
            const std::string folder = mods + "/" + title + "/" + mod;
            for (const std::string& name : Names(folder)) {
                if (name == note) Unlink(folder + "/" + name, removed);
                if (name != "cheats") continue;
                for (const std::string& file : Names(folder + "/" + name))
                    if (file.ends_with(".txt.new")) Unlink(folder + "/" + name + "/" + file, removed);
            }
        }
    }
}

inline void Place(const std::string& place, Removed* removed) {
    const std::string mods = place + "/mods";
    const std::string roots[] = {ModTemp::Root(mods), BrowserJobs::Root(place)};
    Removed before;
    for (const std::string& root : roots)
        if (BrowserJobs::IsRealFolder(root)) {
            const Removed in = Measure(root);
            before.files += in.files;
            before.bytes += in.bytes;
        }
    ModTemp::CleanAll(mods); // what was moved aside goes back first
    (void)BrowserJobs::Clean(place, static_cast<std::int64_t>(std::time(nullptr)));
    Removed after;
    for (const std::string& root : roots)
        if (BrowserJobs::IsRealFolder(root)) {
            const Removed in = Measure(root);
            after.files += in.files;
            after.bytes += in.bytes;
        }
    removed->files += before.files > after.files ? before.files - after.files : 0;
    removed->bytes += before.bytes > after.bytes ? before.bytes - after.bytes : 0;
    HalfWrittenInMods(mods, removed);
    const std::string old = mods + ".download"; // an earlier test build's
    if (BrowserJobs::IsRealFolder(old)) {
        const Removed in = Measure(old);
        if (ModInstall::RemoveTree(old)) {
            removed->files += in.files;
            removed->bytes += in.bytes;
        }
    }
}

inline std::vector<std::string> Listed(const std::string& list) {
    std::vector<std::string> places;
    if (list.empty()) return places;
    std::FILE* file = std::fopen(list.c_str(), "rb");
    if (!file) return places;
    char line[1024];
    while (std::fgets(line, sizeof(line), file)) {
        std::string text = line;
        if (text.empty() || text.back() != '\n') break; // cut short
        text.pop_back();
        if (text.size() > 1 && text.front() == '/' && text.find("/..") == std::string::npos) places.push_back(text);
    }
    std::fclose(file);
    return places;
}
// With the lock held.
inline void SweepAbsentOrNew(Removed* removed) {
    State& state = Shared();
    std::vector<std::string> places = state.setup.places;
    for (const std::string& place : Listed(state.setup.list)) places.push_back(place);
    for (const std::string& place : places) {
        if (!BrowserJobs::IsRealFolder(place)) {
            state.swept.erase(place); // not there (a drive taken out): again when it is
            continue;
        }
        if (state.swept.insert(place).second) Place(place, removed);
    }
}
inline void Say(const Removed& removed) {
    std::fprintf(stderr, "[Tengu] leftovers of a stopped run: %llu files, %.1f MiB removed\n",
                 static_cast<unsigned long long>(removed.files), static_cast<double>(removed.bytes) / 1048576.0);
    std::fflush(stderr);
}
} // namespace detail

// The first pass, on the calling thread.
inline Removed Sweep() {
    detail::State& state = detail::Shared();
    Removed removed;
    {
        const std::lock_guard lock(state.lock);
        std::vector<std::pair<std::string, std::string>> half_written = state.setup.half_written;
        if (state.setup.more)
            for (auto& one : state.setup.more()) half_written.push_back(std::move(one));
        for (const auto& [folder, ending] : half_written)
            for (const std::string& name : detail::Names(folder))
                if (!name.ends_with(ending)) continue;
                else if (!ending.ends_with(Disk::kReady)) detail::Unlink(folder + "/" + name, &removed);
                else if (Disk::FinishReplace(folder + "/" + name)) ++removed.files;
        for (const std::string& file : state.setup.files)
            if (BrowserJobs::SizeOf(file) >= 0) detail::Unlink(file, &removed);
        detail::SweepAbsentOrNew(&removed);
    }
    state.first_done = true;
    return removed;
}

// Returns once the first pass is over (at once when none was started).
inline void Wait() {
    const detail::State& state = detail::Shared();
    while (state.started && !state.first_done) ::usleep(20000);
}

// Before a job in <place>/: the place is swept if it was not yet, and written down.
inline void Before(const std::string& place) {
    Wait();
    detail::State& state = detail::Shared();
    if (!state.started) return;
    Removed removed;
    {
        const std::lock_guard lock(state.lock);
        const std::vector<std::string> listed = detail::Listed(state.setup.list);
        if (BrowserJobs::IsRealFolder(place) && state.swept.insert(place).second) detail::Place(place, &removed);
        if (!state.setup.list.empty() && std::find(listed.begin(), listed.end(), place) == listed.end())
            if (std::FILE* out = std::fopen(state.setup.list.c_str(), "ab")) {
                std::fprintf(out, "%s\n", place.c_str());
                std::fclose(out);
            }
    }
    if (removed.files != 0) detail::Say(removed);
}

// A drive that has appeared since.
inline void Look() {
    detail::State& state = detail::Shared();
    if (!state.started || !state.first_done) return;
    Removed removed;
    {
        const std::lock_guard lock(state.lock);
        detail::SweepAbsentOrNew(&removed);
    }
    if (removed.files != 0) detail::Say(removed);
}

// While on (the launcher is up), the thread looks for drives every few seconds.
inline void Watch(bool on) { detail::Shared().watch = on; }

// Once, at the start of the app: what has to be put back is put back here and now (a game may
// launch next), the deleting happens on a thread of its own.
inline void Start(Setup setup) {
    detail::State& state = detail::Shared();
    if (state.started) return;
    state.setup = std::move(setup);
    std::vector<std::string> places = state.setup.places;
    for (const std::string& place : detail::Listed(state.setup.list)) places.push_back(place);
    for (const std::string& place : places) ModTemp::RestoreAll(place + "/mods");
    ModTemp::BeforeJob = [](const std::string& mods) {
        const std::size_t slash = mods.find_last_of('/');
        Before(slash == std::string::npos ? std::string{"."} : mods.substr(0, slash));
    };
    state.started = true;
    const auto run = [](void*) -> void* {
#if defined(PS5_NATIVE)
        // Below everything else the console runs.
        int policy = 0;
        sched_param param{};
        if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
            param.sched_priority = 767;
            pthread_setschedparam(pthread_self(), policy, &param);
        }
#endif
        detail::Say(Sweep());
        for (int tick = 0;; ++tick) {
            ::sleep(1);
            if (tick % 5 == 0 && detail::Shared().watch) Look();
        }
        return nullptr;
    };
    pthread_attr_t attributes;
    pthread_t thread{};
    bool made = pthread_attr_init(&attributes) == 0;
    if (made) {
        made = pthread_attr_setstacksize(&attributes, 1u << 20) == 0 &&
               pthread_create(&thread, &attributes, run, nullptr) == 0;
        pthread_attr_destroy(&attributes);
    }
    if (made) pthread_detach(thread);
    else detail::Say(Sweep());
}

} // namespace Eden::Leftovers
