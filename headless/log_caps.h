// SPDX-License-Identifier: GPL-3.0-or-later
// Logs, traces and dumps that cannot grow without bound: neither from launch to launch nor within
// one session (a 24 h session wrote eden_log.txt until upstream's 100 MiB stop, and every later
// line was lost; perf-<pid>.map, a new name every run, piled up 33 MB at a time).
//
// Within a session, a log that reaches its cap starts over and keeps ONE previous copy:
//   eden_log.txt    16 MiB (64 with extended logging)  -> eden_log.txt.old.txt  (common/logging.cpp)
//   stderr.log      16 MiB                             -> stderr.prev.log       (log_flusher.h, RotateStream)
//   heap.log         8 MiB (stdout)                    -> heap.prev.log
//   boot-trace.txt   1 MiB: later lines go to the kernel log only (boot_trace.h; its first line
//                    tells the test scripts one run from the next, so it is never rotated)
//   heat-log.txt     2 MiB: cut to its last 1.5 (sensors.cpp; it goes on through every session)
//   mkw-driver-launch.log 2 MiB -> mkw-driver-launch.prev.log (the test agent: a test tool of the author's, a test tool of the author's)
//   perf-<pid>.map  64 MiB: later JIT blocks are not mapped (dynarmic perf_map.cpp, PERF_BUILDID_DIR only)
//   jitcode-<pid>.bin 1 GiB (EDEN_JIT_CODE_DUMP_MIB): later blocks are not dumped (perf_map.cpp,
//                   EDEN_JIT_CODE_DUMP=1 only)
//   logs/shots/     256 MiB of pictures (EDEN_SHOT_KEEP_MIB): the oldest go (shots.h, EDEN_SHOT_* only)
// Fixed by design: alive.txt (804 KB, rewritten in place), result.tsv (a line a test), samples.bin
// (EDEN_PS5_SAMPLE_CAP samples a thread), sched-trace.bin (12 MiB of records), default.profraw (the
// counters' size), stop-limit.txt, the .ppm/.bmp captures (one fixed name each, overwritten).
//
// At start (Clean, once env.txt is read; the previous session's logs have been set aside, nothing
// writes yet) the same limits are applied to what earlier runs (or earlier builds) left:
//   stopped-* (stderr.log, heap.log, eden_log.txt, boot-trace.txt, result.tsv, alive.txt): the logs of the newest run
//     whose game would not stop, so that the app started itself again (KeepStopped, below)
//   crash sets (crash-YYYYMMDD-HHMMSS.txt, -stderr.log, -heap.log, -eden_log.txt): the newest 5,
//     crash-index.txt rewritten to list exactly those (oldest first); the one just announced stays
//   a text log over its cap (a crash set's logs, *.prev.log, eden_log.txt.old.txt, logs from older
//     builds): cut to its last cap bytes, from a line start, with a first line that says so
//   perf-*.map, jitcode-*.bin: the newest only; mkw-sample-*, jit-hot-*, mkw-vma-*, mkw-waits-*: the newest 16 of
//     each; mkw-gpfifo-* folders: the newest
//   diagnostic outputs (the above, samples.bin, sched-trace.bin, default.profraw, captures, shots/,
//     rtdump/, user/log's dump folders, user/dump's shader and macro dumps, user/crash_dumps)
//     untouched for 7 days go; each folder of them is kept within its budget, oldest first
// Never touched: caches (cache/, user/cache, texture and shader caches), saves (user/nand,
// user/sdmc, save folders), config, keys, firmware, roms, covers, mods, user/screenshots (the
// game's album).
//
// For a quick console test: EDEN_LOG_CAP_KB=<n> (env.txt) makes every text log's cap n KiB (the
// rotation then shows within seconds); EDEN_LOG_CRASH_SETS=<n> keeps n crash sets (1-5: the
// crash handler itself keeps 5 when it files a new set, crash_report.cpp TakeLast).
#pragma once
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <new>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace Eden::LogCaps {
inline constexpr std::uint64_t kMiB = 1ull << 20;

struct Caps {
    std::uint64_t eden_log = 16 * kMiB;    // (common/logging.cpp reads EDEN_LOG_CAP_KB itself)
    std::uint64_t stderr_log = 16 * kMiB;
    std::uint64_t heap_log = 8 * kMiB;
    std::uint64_t boot_trace = 1 * kMiB;
    std::uint64_t text = 16 * kMiB;        // any other text log found over it at start
    std::uint64_t shots = 256 * kMiB;      // logs/shots
    std::uint64_t dumps = 512 * kMiB;      // each diagnostic dump folder
    unsigned crash_sets = 5;
    unsigned keep_days = 7;                // diagnostic outputs nothing rewrote for this long go
    unsigned delete_ms = 150;    // the longest a start waits for old diagnostic files to go (0: not at all)
};

// From the switches (call once env.txt is read).
inline Caps Read() {
    Caps caps;
    if (const char* value = std::getenv("EDEN_LOG_CAP_KB"); value != nullptr && value[0] != '\0') {
        const std::uint64_t bytes = std::strtoull(value, nullptr, 10) * 1024;
        if (bytes != 0) caps.eden_log = caps.stderr_log = caps.heap_log = caps.boot_trace = caps.text = bytes;
    }
    if (const char* value = std::getenv("EDEN_LOG_CRASH_SETS"); value != nullptr && value[0] != '\0') {
        const unsigned long sets = std::strtoul(value, nullptr, 10);
        if (sets >= 1 && sets <= 5) caps.crash_sets = static_cast<unsigned>(sets);
    }
    if (const char* value = std::getenv("EDEN_SHOT_KEEP_MIB"); value != nullptr && value[0] != '\0') {
        const unsigned long long mib = std::strtoull(value, nullptr, 10);
        if (mib != 0) caps.shots = mib * kMiB;
    }
    return caps;
}

// "16 MiB", "64 KiB", "1.5 MiB".
inline std::string Size(std::uint64_t bytes) {
    char text[32];
    if (bytes != 0 && bytes < kMiB) std::snprintf(text, sizeof(text), "%llu KiB", static_cast<unsigned long long>(bytes >> 10));
    else if (bytes % kMiB == 0) std::snprintf(text, sizeof(text), "%llu MiB", static_cast<unsigned long long>(bytes / kMiB));
    else std::snprintf(text, sizeof(text), "%.1f MiB", static_cast<double>(bytes) / static_cast<double>(kMiB));
    return text;
}

namespace detail {
inline bool WriteAll(int fd, const char* data, std::size_t size) {
    while (size != 0) {
        const ssize_t written = write(fd, data, size);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        data += written;
        size -= static_cast<std::size_t>(written);
    }
    return true;
}

// Bytes [from, to) of `source` appended to `target`.
inline bool CopyRange(int source, int target, std::uint64_t from, std::uint64_t to) {
    constexpr std::size_t kChunk = 256 * 1024;
    const std::unique_ptr<char[]> buffer(new (std::nothrow) char[kChunk]);
    if (!buffer) return false;
    while (from < to) {
        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(kChunk, to - from));
        const ssize_t got = pread(source, buffer.get(), want, static_cast<off_t>(from));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        if (!WriteAll(target, buffer.get(), static_cast<std::size_t>(got))) return false;
        from += static_cast<std::uint64_t>(got);
    }
    return true;
}

struct Entry {
    std::string name;
    bool folder = false;
    std::uint64_t bytes = 0;
    long long modified = 0;
};

// A folder's entries (stat, not lstat: the console refuses lstat on some files).
inline std::vector<Entry> List(const std::string& folder, std::size_t limit = 50000) {
    std::vector<Entry> entries;
    DIR* const dir = opendir(folder.c_str());
    if (dir == nullptr) return entries;
    while (const dirent* item = readdir(dir)) {
        if (std::strcmp(item->d_name, ".") == 0 || std::strcmp(item->d_name, "..") == 0) continue;
        struct stat info {};
        if (stat((folder + "/" + item->d_name).c_str(), &info) != 0) continue;
        if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) continue;
        entries.push_back({item->d_name, S_ISDIR(info.st_mode),
                           S_ISREG(info.st_mode) ? static_cast<std::uint64_t>(info.st_size) : 0,
                           static_cast<long long>(info.st_mtime)});
        if (entries.size() >= limit) break;
    }
    closedir(dir);
    return entries;
}

inline bool EndsWith(const std::string& text, const char* end) {
    const std::size_t length = std::strlen(end);
    return text.size() >= length && text.compare(text.size() - length, length, end) == 0;
}
inline bool StartsWith(const std::string& text, const char* start) {
    return text.rfind(start, 0) == 0;
}
} // namespace detail

// What the start-up pass did.
struct Summary {
    unsigned crash_sets = 0;   // kept
    unsigned removed = 0;      // files and folders removed
    std::uint64_t removed_bytes = 0;
    unsigned trimmed = 0;      // logs cut to their cap
    std::uint64_t trimmed_bytes = 0;
    // (EglantinePS5) A start waits at most Caps::delete_ms for files going out of a folder of diagnostic outputs: a
    // removal takes about 6 ms on the console, and 2,699 old pictures held a start up for 17 s (build 398). The rest
    // is left here for RemoveLater.
    struct Later {
        std::string path;
        std::uint64_t bytes;
        long long modified;
    };
    std::vector<Later> later;
    std::chrono::steady_clock::time_point delete_until = std::chrono::steady_clock::time_point::max();

    std::string Line(const Caps& caps) const {
        std::string line = "kept " + std::to_string(crash_sets) + " crash set" + (crash_sets == 1 ? "" : "s") +
                           " (of " + std::to_string(caps.crash_sets) + "), removed " + std::to_string(removed) +
                           " old file" + (removed == 1 ? "" : "s") + " (" + Size(removed_bytes) + ")";
        if (!later.empty()) line += ", " + std::to_string(later.size()) + " more go in the background";
        if (trimmed != 0)
            line += ", cut " + std::to_string(trimmed) + " log" + (trimmed == 1 ? "" : "s") + " to its cap (" +
                    Size(trimmed_bytes) + " less)";
        line += "; caps: eden_log " + Size(caps.eden_log) + ", stderr.log " + Size(caps.stderr_log) + ", heap.log " +
                Size(caps.heap_log) + ", boot-trace " + Size(caps.boot_trace) + ", other logs " + Size(caps.text) +
                ", shots " + Size(caps.shots) + ", dump folders " + Size(caps.dumps) + " each, diagnostics kept " +
                std::to_string(caps.keep_days) + " days";
        return line;
    }
};

// Removes a file or a whole folder; what it held is counted.
inline void Remove(const std::string& path, Summary& summary, int depth = 0) {
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) return;
    if (S_ISDIR(info.st_mode)) {
        if (depth > 8) return;
        for (const detail::Entry& entry : detail::List(path)) Remove(path + "/" + entry.name, summary, depth + 1);
        if (rmdir(path.c_str()) == 0 && depth == 0) ++summary.removed;
        return;
    }
    if (unlink(path.c_str()) == 0) {
        summary.removed_bytes += static_cast<std::uint64_t>(info.st_size);
        if (depth == 0) ++summary.removed;
    }
}

// A text log over `cap`: only its last `cap` bytes stay (from the first line start in them), after
// a line that says so. Through a copy renamed over it: a log cut halfway is never left. For files
// nothing is writing (at start).
inline bool TrimToTail(const std::string& path, std::uint64_t cap, Summary& summary) {
    struct stat info {};
    if (cap == 0 || stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
        static_cast<std::uint64_t>(info.st_size) <= cap) return false;
    const std::uint64_t size = static_cast<std::uint64_t>(info.st_size);
    const int source = open(path.c_str(), O_RDONLY);
    if (source < 0) return false;
    // Room for the line that says so: the file ends within its cap, and is not cut again next start.
    std::uint64_t from = size - (cap > 1024 ? cap - 256 : cap);
    {
        // The next line start (within 4 KiB; a longer line is cut where it is).
        char probe[4096];
        const ssize_t got = pread(source, probe, sizeof(probe), static_cast<off_t>(from));
        if (got > 0)
            if (const void* newline = std::memchr(probe, '\n', static_cast<std::size_t>(got)))
                from += static_cast<std::uint64_t>(static_cast<const char*>(newline) - probe) + 1;
    }
    const std::string part = path + ".trim";
    const int target = open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    bool ok = target >= 0;
    if (ok) {
        char note[192];
        const int length = std::snprintf(note, sizeof(note),
                                         "[log] cut at start to its cap of %s: the first %s were removed\n",
                                         Size(cap).c_str(), Size(from).c_str());
        ok = length > 0 && detail::WriteAll(target, note, static_cast<std::size_t>(length)) &&
             detail::CopyRange(source, target, from, size);
        ok = close(target) == 0 && ok;
    }
    close(source);
    if (ok && std::rename(part.c_str(), path.c_str()) == 0) {
        ++summary.trimmed;
        summary.trimmed_bytes += from;
        return true;
    }
    (void)std::remove(part.c_str());
    return false;
}

// A folder of diagnostic outputs (with its subfolders): files untouched for `keep_days` go (0: by
// age none), then the oldest until what is left fits `budget` (0: no budget). Only names that
// `wanted` accepts (all when null). Emptied subfolders go; the folder itself only when asked.
inline void PruneTree(const std::string& folder, std::uint64_t budget, unsigned keep_days, Summary& summary,
                      bool (*wanted)(const std::string& name) = nullptr, bool remove_empty_root = false) {
    struct File {
        std::string path;
        std::uint64_t bytes;
        long long modified;
    };
    std::vector<File> files;
    std::vector<std::string> folders;
    const auto walk = [&](auto&& self, const std::string& at, int depth) -> void {
        for (const detail::Entry& entry : detail::List(at)) {
            const std::string path = at + "/" + entry.name;
            if (entry.folder) {
                if (depth < 6) {
                    self(self, path, depth + 1);
                    folders.push_back(path);
                }
            } else if (wanted == nullptr || wanted(entry.name)) {
                files.push_back({path, entry.bytes, entry.modified});
            }
        }
    };
    walk(walk, folder, 0);
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.modified > b.modified; });
    const long long now = static_cast<long long>(std::time(nullptr));
    std::uint64_t kept = 0;
    for (const File& file : files) {
        const bool old = keep_days != 0 && now - file.modified > static_cast<long long>(keep_days) * 86400;
        if (!old && (budget == 0 || kept + file.bytes <= budget)) {
            kept += file.bytes;
            continue;
        }
        if (std::chrono::steady_clock::now() >= summary.delete_until) {
            summary.later.push_back({file.path, file.bytes, file.modified});
        } else if (unlink(file.path.c_str()) == 0) {
            ++summary.removed;
            summary.removed_bytes += file.bytes;
        } else {
            kept += file.bytes;
        }
    }
    // Deepest first (they were listed after their contents).
    for (const std::string& path : folders) (void)rmdir(path.c_str());
    if (remove_empty_root) (void)rmdir(folder.c_str());
}

// What Clean had no time for (Summary::later), one at a time with `pause_ms` between them, on the caller's thread: a
// file written again since (the pictures' names repeat from run to run) stays. Returns how many went.
inline unsigned RemoveLater(const std::vector<Summary::Later>& files, unsigned pause_ms = 10) {
    unsigned removed = 0;
    for (const Summary::Later& file : files) {
        struct stat info {};
        if (stat(file.path.c_str(), &info) != 0 || static_cast<long long>(info.st_mtime) != file.modified ||
            static_cast<std::uint64_t>(info.st_size) != file.bytes)
            continue;
        removed += unlink(file.path.c_str()) == 0;
        if (pause_ms != 0) std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms));
    }
    return removed;
}

// Of the files (or folders) in `folder` whose names start with `prefix`: the newest `keep` stay
// unless untouched for `keep_days`; the rest go.
inline void KeepNewest(const std::string& folder, const std::vector<detail::Entry>& entries, const char* prefix,
                       const char* suffix, bool folders, std::size_t keep, unsigned keep_days, Summary& summary) {
    std::vector<const detail::Entry*> matching;
    for (const detail::Entry& entry : entries)
        if (entry.folder == folders && detail::StartsWith(entry.name, prefix) &&
            (suffix == nullptr || detail::EndsWith(entry.name, suffix)))
            matching.push_back(&entry);
    std::sort(matching.begin(), matching.end(), [](const detail::Entry* a, const detail::Entry* b) {
        return a->modified != b->modified ? a->modified > b->modified : a->name > b->name;
    });
    const long long now = static_cast<long long>(std::time(nullptr));
    for (std::size_t i = 0; i < matching.size(); ++i) {
        const bool old = now - matching[i]->modified > static_cast<long long>(keep_days) * 86400;
        if (i < keep && !old) continue;
        Remove(folder + "/" + matching[i]->name, summary);
    }
}

// "crash-YYYYMMDD-HHMMSS" when `name` belongs to a crash set (crash_report.cpp), else empty.
inline std::string CrashStem(const std::string& name) {
    constexpr std::size_t kStem = 21; // crash- 8 digits - 6 digits
    if (name.size() <= kStem || !detail::StartsWith(name, "crash-") || name[14] != '-') return {};
    for (std::size_t i = 6; i < kStem; ++i)
        if (i != 14 && (name[i] < '0' || name[i] > '9')) return {};
    if (name[kStem] != '.' && name[kStem] != '-') return {};
    return name.substr(0, kStem);
}

// The logs folder's crash sets: the newest `keep` stay (and `announced`, the one the launcher is
// about to name), crash-index.txt lists exactly those, oldest first.
inline void PruneCrashSets(const std::string& logs, const std::vector<detail::Entry>& entries, unsigned keep,
                           const std::string& announced, Summary& summary) {
    struct Set {
        std::string stem;
        long long modified = 0;
        std::vector<std::string> names;
    };
    std::vector<Set> sets;
    for (const detail::Entry& entry : entries) {
        if (entry.folder) continue;
        const std::string stem = CrashStem(entry.name);
        if (stem.empty()) continue;
        auto set = std::find_if(sets.begin(), sets.end(), [&](const Set& s) { return s.stem == stem; });
        if (set == sets.end()) set = sets.insert(sets.end(), Set{stem, 0, {}});
        set->modified = std::max(set->modified, entry.modified);
        set->names.push_back(entry.name);
    }
    // Newest first: by time, then by the stamp in the name.
    std::sort(sets.begin(), sets.end(), [](const Set& a, const Set& b) {
        return a.modified != b.modified ? a.modified > b.modified : a.stem > b.stem;
    });
    std::vector<std::string> kept;
    for (std::size_t i = 0; i < sets.size(); ++i) {
        const bool protect = !announced.empty() && announced.find(sets[i].stem) != std::string::npos;
        if (i < keep || protect) {
            kept.push_back(sets[i].stem);
            continue;
        }
        for (const std::string& name : sets[i].names) Remove(logs + "/" + name, summary);
    }
    summary.crash_sets = static_cast<unsigned>(kept.size());
    std::sort(kept.begin(), kept.end());
    std::string index;
    for (const std::string& stem : kept) index += stem + "\n";
    const std::string index_file = logs + "/crash-index.txt";
    std::string before;
    if (std::FILE* file = std::fopen(index_file.c_str(), "rb")) {
        char buffer[4096];
        for (std::size_t got; (got = std::fread(buffer, 1, sizeof(buffer), file)) != 0;) before.append(buffer, got);
        std::fclose(file);
    }
    if (before == index) return;
    if (kept.empty()) {
        (void)std::remove(index_file.c_str());
        return;
    }
    if (std::FILE* file = std::fopen(index_file.c_str(), "wb")) {
        std::fwrite(index.data(), 1, index.size(), file);
        std::fclose(file);
    }
}

inline bool IsBmp(const std::string& name) { return detail::EndsWith(name, ".bmp"); }
inline bool IsDump(const std::string& name) {
    return detail::EndsWith(name, ".spv") || detail::EndsWith(name, ".ash") || detail::EndsWith(name, ".macro") ||
           detail::EndsWith(name, ".descs");
}

// The start-up pass. `logs`: the app's logs folder; `user`: Eden's user folder; `announced`: the
// crash report the launcher is about to name (kept whatever its age). The open logs of this
// session (stderr.log, heap.log, boot-trace.txt, alive.txt, result.tsv) are left alone.
inline Summary Clean(const std::string& logs, const std::string& user, const Caps& caps,
                     const std::string& announced) {
    Summary summary;
    summary.delete_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(caps.delete_ms);
    const unsigned days = caps.keep_days;
    std::vector<detail::Entry> entries = detail::List(logs);
    PruneCrashSets(logs, entries, caps.crash_sets, announced, summary);
    // perf-<pid>.map: a new name every run (PERF_BUILDID_DIR): the newest stays for the symbolizer.
    KeepNewest(logs, entries, "perf-", ".map", false, 1, days, summary);
    // jitcode-<pid>.bin (EDEN_JIT_CODE_DUMP): goes with its perf map.
    KeepNewest(logs, entries, "jitcode-", ".bin", false, 1, days, summary);
    // Named by process (EDEN_MKW_DIAGNOSTICS, mkw-profile-arm.txt, mkw-wait-arm.txt captures).
    for (const char* prefix : {"mkw-sample-", "jit-hot-", "mkw-vma-", "mkw-waits-"})
        KeepNewest(logs, entries, prefix, nullptr, false, 16, days, summary);
    KeepNewest(logs, entries, "mkw-gpfifo-", nullptr, true, 1, days, summary);
    const long long now = static_cast<long long>(std::time(nullptr));
    for (const detail::Entry& entry : entries) {
        if (entry.folder) continue;
        const std::string path = logs + "/" + entry.name;
        const std::string& name = entry.name;
        // A copy cut short (RotateStream, TrimToTail): nothing is writing at start.
        if (detail::EndsWith(name, ".part") || detail::EndsWith(name, ".trim")) {
            Remove(path, summary);
            continue;
        }
        // One fixed name each, rewritten by the run that asks for them: gone once stale.
        const bool diagnostic = name == "samples.bin" || name == "sched-trace.bin" || name == "default.profraw" ||
                                detail::EndsWith(name, ".ppm") || detail::EndsWith(name, ".bmp");
        if (diagnostic) {
            if (now - entry.modified > static_cast<long long>(days) * 86400) Remove(path, summary);
            continue;
        }
        if (!detail::EndsWith(name, ".log") && !detail::EndsWith(name, ".txt")) continue;
        // This session's own (still open, or about to be).
        if (name == "stderr.log" || name == "heap.log" || name == "boot-trace.txt" || name == "alive.txt") continue;
        // The test agent appends to it line by line: moved aside whole, as the agent itself does.
        if (name == "mkw-driver-launch.log") {
            if (entry.bytes > 2 * kMiB)
                (void)std::rename(path.c_str(), (logs + "/mkw-driver-launch.prev.log").c_str());
            continue;
        }
        const std::uint64_t cap = name.find("eden_log") != std::string::npos ? caps.eden_log
                                  : name.find("stderr") != std::string::npos ? caps.stderr_log
                                  : name.find("heap") != std::string::npos   ? caps.heap_log
                                  : detail::StartsWith(name, "boot-trace")   ? caps.boot_trace
                                                                             : caps.text;
        if (entry.bytes > cap) (void)TrimToTail(path, cap, summary);
    }
    // EDEN_SHOT_*: the pictures (only), within their budget; render-target dumps (EDEN_SHOT_RTDUMP).
    PruneTree(logs + "/shots", caps.shots, days, summary, IsBmp);
    PruneTree(logs + "/rtdump", caps.dumps, days, summary);

    // Eden's log folder: its log and the previous one, and the dump folders diagnostics are pointed
    // at (EDEN_NX2_SHADER_DUMP, EDEN_RC_SCRATCH's rc-diff, the debugger's bug-reports...).
    const std::string user_log = user + "/log";
    for (const detail::Entry& entry : detail::List(user_log)) {
        const std::string path = user_log + "/" + entry.name;
        if (entry.folder) {
            PruneTree(path, caps.dumps, days, summary, nullptr, true);
            continue;
        }
        if (detail::EndsWith(entry.name, ".trim")) Remove(path, summary);
        else if (detail::EndsWith(entry.name, ".txt") && entry.bytes > caps.eden_log)
            (void)TrimToTail(path, caps.eden_log, summary);
    }
    {
        // Frame-time records (record_frame_times): one a game session.
        const std::vector<detail::Entry> again = detail::List(user_log);
        KeepNewest(user_log, again, "", ".csv", false, 16, days, summary);
    }
    // Shader and macro dumps (gpu_log_shader_dumps, EDEN_DUMP_SPIRV, dump_shaders, dump_macros):
    // the dump folder's own files only; its subfolders are the user's (RomFS and ExeFS dumps).
    {
        const std::string dump = user + "/dump";
        std::vector<detail::Entry> files;
        for (const detail::Entry& entry : detail::List(dump))
            if (!entry.folder && IsDump(entry.name)) files.push_back(entry);
        std::sort(files.begin(), files.end(),
                  [](const detail::Entry& a, const detail::Entry& b) { return a.modified > b.modified; });
        std::uint64_t kept = 0;
        for (const detail::Entry& entry : files) {
            const bool old = now - entry.modified > static_cast<long long>(days) * 86400;
            if (!old && kept + entry.bytes <= caps.dumps) {
                kept += entry.bytes;
                continue;
            }
            Remove(dump + "/" + entry.name, summary);
        }
    }
    PruneTree(user + "/crash_dumps", caps.dumps, days, summary);
    return summary;
}

// A game that would not stop made the app start itself again (stop_limit.h leaves `note`): that run's logs move to
// names of their own, stopped-*, so that neither this start nor the next ones overwrite them (an adventure game's run
// on build 372 ended this way, and what it had written was gone two starts later). One set: the newest such run's.
// Called at start, before anything opens or renames the logs; `user_log` is Eden's log folder. Returns how many files
// were kept. EDEN_KEEP_STOPPED_LOGS=0 (the process's environment; env.txt is read later): as before.
inline unsigned KeepStopped(const std::string& logs, const std::string& user_log, const std::string& note) {
    const char* const off = std::getenv("EDEN_KEEP_STOPPED_LOGS");
    if ((off != nullptr && off[0] == '0') || access(note.c_str(), F_OK) != 0) return 0;
    const std::string files[][2] = {{logs + "/stderr.log", "stopped-stderr.log"},
                                    {logs + "/heap.log", "stopped-heap.log"},
                                    {logs + "/boot-trace.txt", "stopped-boot-trace.txt"},
                                    {logs + "/result.tsv", "stopped-result.tsv"},
                                    {user_log + "/eden_log.txt", "stopped-eden_log.txt"}};
    unsigned kept = 0;
    for (const auto& file : files) kept += std::rename(file[0].c_str(), (logs + "/" + file[1]).c_str()) == 0;
    // Copied, not moved: this start reads it to say how the last run ended (performance.cpp StartAliveRecord).
    if (const int from = open((logs + "/alive.txt").c_str(), O_RDONLY); from >= 0) {
        struct stat info {};
        const int to = open((logs + "/stopped-alive.txt").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (to >= 0 && fstat(from, &info) == 0)
            kept += detail::CopyRange(from, to, 0, std::min<std::uint64_t>(static_cast<std::uint64_t>(info.st_size), kMiB));
        if (to >= 0) close(to);
        close(from);
    }
    return kept;
}

// A stdio stream that writes a log file (stderr.log, heap.log) and has passed `cap`: the file so far
// becomes `previous` (replacing it), and the stream starts its file over on the same descriptor,
// with a first line that says so. The console refuses dup2 on these streams (log_flusher.h), and a
// freopen would hand out another descriptor while other threads print: so copy, then truncate in
// place. The copy is made without holding the stream (threads go on printing; ~16 MiB once per
// 16 MiB of lines), then under the stream's lock the few lines printed meanwhile are added and the
// file is truncated. Returns 1 when rotated, 0 when under the cap, -1 when the file cannot be
// truncated (the caller stops trying: a copy every second would be worse than a long log).
inline int RotateStream(std::FILE* stream, const std::string& path, const std::string& previous,
                        std::uint64_t cap, unsigned& rotations) {
    const int fd = fileno(stream);
    struct stat at_start {};
    if (cap == 0 || fd < 0 || fstat(fd, &at_start) != 0 || static_cast<std::uint64_t>(at_start.st_size) <= cap)
        return 0;
    // The stream's descriptor is write-only: the file is read through its name, when that is still it.
    const int source = open(path.c_str(), O_RDONLY);
    struct stat named {};
    const bool same = source >= 0 && fstat(source, &named) == 0 && named.st_dev == at_start.st_dev &&
                      named.st_ino == at_start.st_ino;
    const std::string part = previous + ".part";
    const int target = same ? open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
    const std::uint64_t first = static_cast<std::uint64_t>(at_start.st_size);
    bool copied = target >= 0 && detail::CopyRange(source, target, 0, first);
    flockfile(stream);
    std::fflush(stream);
    struct stat now {};
    if (copied && fstat(fd, &now) == 0 && static_cast<std::uint64_t>(now.st_size) > first)
        copied = detail::CopyRange(source, target, first, static_cast<std::uint64_t>(now.st_size));
    const bool truncated = ftruncate(fd, 0) == 0;
    if (truncated) {
        (void)std::fseek(stream, 0, SEEK_SET);
        ++rotations;
        const char* const base = std::strrchr(path.c_str(), '/');
        const char* const old_base = std::strrchr(previous.c_str(), '/');
        std::fprintf(stream, "[log] %s reached its cap of %s (%u times this session): the lines before are in %s%s\n",
                     base != nullptr ? base + 1 : path.c_str(), Size(cap).c_str(), rotations,
                     old_base != nullptr ? old_base + 1 : previous.c_str(),
                     copied ? "" : " (the copy failed: lost)");
        std::fflush(stream);
    }
    funlockfile(stream);
    if (source >= 0) close(source);
    if (target >= 0) copied = close(target) == 0 && copied;
    if (truncated && copied) (void)std::rename(part.c_str(), previous.c_str());
    else if (target >= 0) (void)std::remove(part.c_str());
    return truncated ? 1 : -1;
}
} // namespace Eden::LogCaps
