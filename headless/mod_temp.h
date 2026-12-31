// SPDX-License-Identifier: GPL-3.0-or-later
// The mod downloads' one temporary place, beside mods/ (on its drive, so a finished mod goes in
// with a rename): mod-downloads/job-<16 hex digits>/, a folder for each download or removal. A job
// is deleted when it ends, however it ends; what a closed or killed app left is deleted at the next
// start, and what it had moved aside from mods/ is put back first.
//
// (Root, NewJob, EndJob and CleanAll are all the rest of the code knows of the place: the browser
// download module's folder can take it over behind them.)
//
// Deleting happens in these job folders, and in the mod folders installed from here; a link is
// removed, never followed. The console refuses an app lstat, so a folder is told from a link by
// opening it (std::remove and std::filesystem::remove ask lstat first: not used).
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "mods.h"

namespace Eden::ModInstall {
// A folder and all in it. Links are removed, never followed. false: something of it is left.
inline bool RemoveTree(const std::filesystem::path& path, std::size_t depth = 0) {
    const std::string name = path.string();
    bool folder = false;
    if (const int opened = ::open(name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); opened >= 0) {
        ::close(opened);
        folder = true;
    }
    if (!folder) return ::unlink(name.c_str()) == 0 || errno == ENOENT;
    if (depth < 48)
        for (const auto& entry : Mods::ListFolder(path)) (void)RemoveTree(entry.path(), depth + 1);
    return ::rmdir(name.c_str()) == 0;
}
} // namespace Eden::ModInstall

namespace Eden::ModTemp {
inline constexpr const char* kFolder = "mod-downloads";
inline constexpr const char* kJournal = "journal.txt"; // in a job's unpacked/

// Held while a mod's folder is moved into or out of mods/, and while one of its files is replaced (mods_pack.h).
inline std::mutex& TreeLock() {
    static std::mutex lock;
    return lock;
}
// Set by leftovers.h: what an earlier run left beside `mods` is gone before a job begins there.
inline void (*BeforeJob)(const std::string& mods) = nullptr;
// For the tests: called at the named steps of an install.
inline void (*AtStep)(const char* step) = nullptr;
inline void Step(const char* step) {
    if (AtStep) AtStep(step);
}

inline std::string Root(const std::string& mods) {
    const std::size_t slash = mods.find_last_of('/');
    return (slash == std::string::npos ? std::string{"."} : mods.substr(0, slash)) + "/" + kFolder;
}
inline bool IsJobName(const std::string& name) {
    return name.size() == 20 && name.compare(0, 4, "job-") == 0 &&
           name.find_first_not_of("0123456789abcdef", 4) == std::string::npos;
}

// A new, empty job folder; "" when it cannot be made.
inline std::string NewJob(const std::string& mods) {
    static std::atomic<std::uint32_t> count{0};
    if (BeforeJob) BeforeJob(mods);
    const std::string root = Root(mods);
    (void)::mkdir(root.c_str(), 0777);
    for (int tries = 0; tries < 100; ++tries) {
        char name[24];
        std::snprintf(name, sizeof(name), "job-%012llx%04x", static_cast<unsigned long long>(std::time(nullptr)),
                      static_cast<unsigned>(count++ & 0xFFFF));
        const std::string job = root + "/" + name;
        if (::mkdir(job.c_str(), 0777) == 0) return job;
        if (errno != EEXIST) break;
    }
    return {};
}

// Before a rename into or out of mods/: what to undo if the app ends before all of them are done.
// aside: the name in `unpacked` the target is moved to; empty: the target is new. from: the name
// in `unpacked` of what goes to the target; empty: nothing does.
inline bool Note(const std::string& unpacked, const std::string& aside, const std::string& target,
                 const std::string& from = {}) {
    std::FILE* out = std::fopen((unpacked + "/" + kJournal).c_str(), "ab");
    if (!out) return false;
    const bool wrote = std::fprintf(out, "%s\t%s\t%s\n", aside.empty() ? "-" : aside.c_str(), target.c_str(),
                                    from.empty() ? "-" : from.c_str()) > 0;
    // On the disk before the rename it is about: the console may be switched off right after.
    const bool kept = std::fflush(out) == 0 && ::fsync(fileno(out)) == 0;
    return std::fclose(out) == 0 && wrote && kept;
}
// All renames are done: nothing is to be undone.
inline bool Commit(const std::string& unpacked) { return ::unlink((unpacked + "/" + kJournal).c_str()) == 0; }

// An install that ended in the middle of its renames: mods/ as it was before it. false: something
// could not be put back, and what was moved aside has to be kept.
inline bool Undo(const std::string& unpacked) {
    std::ifstream in(unpacked + "/" + kJournal, std::ios::binary);
    if (!in) return true;
    // <place>/mod-downloads/job-x/unpacked: nothing outside <place> is moved.
    std::string place = unpacked;
    for (int up = 0; up < 3; ++up) place = place.substr(0, place.find_last_of('/'));
    struct Entry {
        std::string aside, target, from;
    };
    std::vector<Entry> notes;
    for (std::string line; std::getline(in, line);) {
        if (in.eof()) break; // cut short: its rename never began
        const std::size_t first = line.find('\t'), second = line.find('\t', first + 1);
        if (first == std::string::npos || second == std::string::npos) continue;
        Entry entry{line.substr(0, first), line.substr(first + 1, second - first - 1), line.substr(second + 1)};
        if (entry.target.compare(0, place.size() + 1, place + "/") == 0 && entry.target.find("/..") == std::string::npos)
            notes.push_back(std::move(entry));
    }
    bool whole = true;
    int number = 0;
    std::error_code error;
    for (auto note = notes.rbegin(); note != notes.rend(); ++note) {
        const std::string kept = unpacked + "/" + note->aside;
        std::string discard;
        do discard = unpacked + "/undone-" + std::to_string(number++);
        while (std::filesystem::exists(discard, error));
        const bool moved = note->aside != "-" && std::filesystem::is_directory(kept, error);
        // The new one is in only when it has left the job.
        const bool arrived = note->from != "-" && !std::filesystem::is_directory(unpacked + "/" + note->from, error);
        // The new one (or the one that was new) out of mods/, then the old one back.
        if ((moved || (note->aside == "-" && arrived)) && std::filesystem::is_directory(note->target, error))
            whole = std::rename(note->target.c_str(), discard.c_str()) == 0 && whole;
        if (moved) whole = std::rename(kept.c_str(), note->target.c_str()) == 0 && whole;
    }
    if (whole) (void)::unlink((unpacked + "/" + kJournal).c_str());
    return whole;
}

inline void EndJob(const std::string& job) {
    if (job.empty()) return;
    if (Undo(job + "/unpacked")) (void)ModInstall::RemoveTree(job);
}

// Only the putting back, of every job: quick, and before a game may launch.
inline void RestoreAll(const std::string& mods) {
    const std::string root = Root(mods);
    if (const int opened = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); opened >= 0) ::close(opened);
    else return;
    for (const auto& entry : Mods::ListFolder(root))
        if (const std::string name = entry.path().filename().string(); IsJobName(name))
            (void)Undo(root + "/" + name + "/unpacked");
}

// Once at start, before anything new: whatever an earlier run left.
inline void CleanAll(const std::string& mods) {
    const std::string root = Root(mods);
    if (const int opened = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); opened >= 0) ::close(opened);
    else return; // none, or a link: left alone
    for (const auto& entry : Mods::ListFolder(root))
        if (const std::string name = entry.path().filename().string(); IsJobName(name)) EndJob(root + "/" + name);
    (void)::rmdir(root.c_str()); // when empty
}
} // namespace Eden::ModTemp
