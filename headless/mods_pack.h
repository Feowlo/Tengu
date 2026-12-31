// SPDX-License-Identifier: GPL-3.0-or-later
// Mods made smaller where they are. Each file in a mod's romfs*/ folders is compressed by itself (packed_file.h) and
// takes the place of the plain one under a name that says its real name and size (packed_name.h); mods_view.h shows
// the game the real ones. A mod stays its own folder: it can be removed, copied or unpacked alone.
//
// Files with the same content in any of the mods go once, compressed, into mods-shared/ beside mods/; each mod keeps
// a file whose name says which one it is. None ever points into another mod, so any of them can go, by hand too. (The
// console ends an app that makes a hard link.) A shared file nobody names any more goes at the end of a job or after a
// mod was removed in the app, and only when every folder of every mod could be read (Sweep).
//
// Nothing is lost whatever happens: a file is made in a job folder beside mods/ (mod_temp.h, emptied at the next
// start), read back, compared with the one it stands for, renamed to its place, and only then the other one goes.
// Between the two both are there: the plain one counts, then the mod's own compressed one. That a mod's folder is
// replaced or removed meanwhile is noticed under ModTemp::TreeLock.
#pragma once
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "disk_files.h"
#include "disk_writer.h"
#include "elsewhere_note.h"
#include "mod_temp.h"
#include "mods.h"
#include "packed_file.h"
#include "packed_name.h"
#include "space_gate.h"
#include "update_check/self_update_sha256.h"

namespace Eden::ModsPack {

inline constexpr std::uint64_t kSmall = 64u << 10; // up to this a file stays as it is
// zstd's level, on program code packed with Yaz0 (mods_pack_check.cpp Levels; one core of a PC): 3 leaves 78 % at 130 MB/s,
// 9 77 % at 51, 12 76 % at 21, 15 74 % at 12, 19 the same as 15 at 8. On real mods' files: 6 81.8 % at 199, 9 81.4 % at 100,
// 12 80.8 % at 31, 15 79.8 % at 8; the console did 15 at some 6 MB/s with all threads, an hour for a few large mods.
// 4 since 2026-12-29: twice as fast as 9 for 0.4 % more.
inline constexpr int kLevel = 4;
inline constexpr unsigned kThreads = 12; // (the menu leaves nothing else to do meanwhile)
// Small files are made, brought to the disk, compared and put in place some at a time: one wait for all of them.
inline constexpr unsigned kBatch = 8;
inline constexpr std::uint64_t kBatched = 4u << 20; // up to this size, and no more than kBatchBytes together
inline constexpr std::uint64_t kBatchBytes = 32u << 20;

enum class Error { none, nothing, no_space, cancelled, write };

struct Watcher {
    std::function<bool()> stop;                                  // true: end it
    std::function<void(std::uint64_t, std::uint64_t)> progress;  // bytes done, of (from any thread)
    std::function<void(std::uint64_t, std::uint64_t)> hashing;   // the same of what is read first, to find equal files
    std::function<void(const std::string&)> at;                  // the mod's folder it is at
    std::function<void(const char*)> step;                       // for the tests: what has just been done
    std::function<void()> on_thread;                             // first thing on each thread: its priority
    bool Stop() const { return stop && stop(); }
    void Step(const char* name) const { if (step) step(name); }
};

struct Entry {
    std::size_t mod = 0;      // which of the folders listed
    std::string folder, file; // where it is, and its name there
    std::string sum, shared;  // set: its content is that shared file (a path)
    std::string real;         // the name the game knows
    std::uint64_t size = 0;   // its real size
    std::uint64_t stored = 0; // on the disk
    std::uint64_t held = 0;   // the shared file's; 0: it is missing
    std::uint64_t inode = 0, device = 0;
    std::int64_t time = 0;
    bool packed = false;
    bool stale = false; // the plain one is there too, or the mod's own compressed one beside a shared: that one counts
    std::string Path() const { return folder + "/" + file; }
    bool SameFile(const Entry& other) const { return inode == other.inode && device == other.device; }
};

// A file that is no link, opened for reading.
inline int OpenPlain(const std::string& path) { return ::open(path.c_str(), O_RDONLY | O_NOFOLLOW); }

namespace detail {
inline bool Describe(const std::string& path, Entry& entry) {
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return false;
    entry.stored = static_cast<std::uint64_t>(info.st_size);
    entry.inode = static_cast<std::uint64_t>(info.st_ino);
    entry.device = static_cast<std::uint64_t>(info.st_dev);
    entry.time = static_cast<std::int64_t>(info.st_mtime);
    return true;
}
inline void Walk(const std::string& folder, const std::string& shared, std::size_t mod, bool marked, bool top, std::vector<Entry>& out,
                 const Watcher& watch, int depth) {
    if (depth > 32 || watch.Stop()) return;
    if (const int opened = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); opened >= 0) ::close(opened);
    else return; // a link: not the mod's
    const std::size_t first = out.size();
    std::vector<std::string> folders;
    std::map<std::string, int> best; // what counts of each real name: 0 plain, 1 its own compressed one, 2 a shared one
    const auto rank = [](const Entry& entry) { return !entry.packed ? 0 : entry.sum.empty() ? 1 : 2; };
    for (const auto& item : Mods::ListFolder(folder)) {
        const std::string name = item.path().filename().string();
        if (Mods::IsFolder(item)) {
            // (Code plugins are read by what is looked at outside the game too: mods.h SkylineSummary.)
            if (!top || Mods::Lower(name) != "skyline") folders.push_back(folder + "/" + name);
            continue;
        }
        Entry entry;
        entry.mod = mod;
        entry.folder = folder;
        entry.file = entry.real = name;
        if (!Describe(entry.Path(), entry)) continue;
        entry.size = entry.stored;
        if (const auto packed = marked ? Packed::Parse(name) : std::nullopt) {
            entry.packed = true;
            entry.real = packed->real;
            entry.size = packed->size;
            entry.sum = packed->sum;
            if (!entry.sum.empty()) entry.shared = shared + "/" + Packed::Make(entry.sum, entry.size);
        }
        const auto [at, fresh] = best.try_emplace(entry.real, rank(entry));
        if (!fresh) at->second = std::min(at->second, rank(entry));
        out.push_back(std::move(entry));
    }
    for (std::size_t i = first; i < out.size(); ++i) out[i].stale = rank(out[i]) > best.at(out[i].real);
    for (const std::string& inner : folders) Walk(inner, shared, mod, marked, false, out, watch, depth + 1);
}
} // namespace detail

// The game files of these mods (Mods::Mod::folder). root: the folder all mods are in.
inline std::vector<Entry> List(const std::string& root, const std::vector<std::string>& mods, const Watcher& watch = {}) {
    std::vector<Entry> out;
    for (std::size_t mod = 0; mod < mods.size(); ++mod) {
        if (mods[mod].empty()) continue;
        const std::string shared = Packed::SharedFolder(DriveFolders::ModsOf(root, mods[mod]));
        const bool marked = Packed::Marked(mods[mod]);
        for (const auto& part : Mods::ListFolder(mods[mod])) {
            const std::string file = part.path().filename().string(), name = Mods::Lower(file);
            if (Mods::IsFolder(part) && (name == "romfs" || name == "romfslite" || name == "romfs_ext"))
                detail::Walk(mods[mod] + "/" + file, shared, mod, marked, true, out, watch, 0);
        }
    }
    std::map<std::string, std::uint64_t> held;
    for (Entry& entry : out) {
        if (entry.sum.empty()) continue;
        const auto [at, fresh] = held.try_emplace(entry.shared, 0);
        if (struct stat info {}; fresh && ::stat(entry.shared.c_str(), &info) == 0 && S_ISREG(info.st_mode))
            at->second = static_cast<std::uint64_t>(info.st_size);
        entry.held = at->second;
    }
    return out;
}

// Every mod's folder in mods/, whatever its layout or game.
// (own: only those in that mods folder, not those on drives.)
inline std::vector<std::string> Folders(const Mods::Index& index, const std::string& own = {}) {
    std::set<std::string> found;
    const auto add = [&](const Mods::Mod& mod) {
        if (mod.layout != Mods::Layout::cheat_file && !mod.folder.empty() && (own.empty() || DriveFolders::Under(own, mod.folder))) found.insert(mod.folder);
    };
    for (const auto& [title, mods] : index.titled) std::for_each(mods.begin(), mods.end(), add);
    std::for_each(index.loose.begin(), index.loose.end(), add);
    return {found.begin(), found.end()};
}

// An entry's content, plain or compressed.
class Content {
public:
    explicit Content(const Entry& entry) : Content(entry.sum.empty() ? entry.Path() : entry.shared, entry.packed ? entry.size : 0) {}
    // real: what a compressed one holds; 0: a plain one.
    Content(const std::string& path, std::uint64_t real) : file_(OpenPlain(path)) {
        struct stat info {};
        if (!file_ || ::fstat(file_.get(), &info) != 0) return;
        size_ = static_cast<std::uint64_t>(info.st_size);
        open_ = true;
        if (real == 0) return;
        const int fd = file_.get();
        reader_ = std::make_unique<Packed::Reader>(
            [fd](void* data, std::size_t size, std::uint64_t offset) { return Disk::ReadAt(fd, data, size, offset); }, size_, real);
        size_ = real;
        open_ = reader_->Open();
    }
    explicit operator bool() const { return open_; }
    std::uint64_t size() const { return size_; }
    bool Read(void* data, std::size_t size, std::uint64_t offset) const {
        return reader_ ? reader_->Read(data, size, offset) == size : Disk::ReadAt(file_.get(), data, size, offset);
    }

private:
    Disk::Handle file_;
    std::unique_ptr<Packed::Reader> reader_;
    std::uint64_t size_ = 0;
    bool open_ = false;
};
// Byte by byte.
inline bool Same(const Content& a, const Content& b, const Watcher& watch) {
    if (!a || !b || a.size() != b.size()) return false;
    std::vector<char> one(1u << 20), two(1u << 20);
    for (std::uint64_t at = 0; at < a.size();) {
        const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(one.size(), a.size() - at));
        if (watch.Stop() || !a.Read(one.data(), now, at) || !b.Read(two.data(), now, at) ||
            std::memcmp(one.data(), two.data(), now) != 0)
            return false;
        at += now;
    }
    return true;
}

// ---- the shared files nobody names any more ----

struct Swept {
    bool complete = false; // every folder was read; else nothing was removed
    std::uint64_t files = 0, bytes = 0; // removed
};
namespace detail {
// The shared files named anywhere under `folder`. False: something could not be read, so there may be more.
inline bool Named(const std::string& folder, std::set<std::string>& names, const Watcher& watch, int depth, std::size_t* seen) {
    if (depth > 40 || watch.Stop()) return false;
    std::error_code error;
#if defined(__PROSPERO__)
    const auto entries = Eden::ReadNativeDirectory(folder, error);
#else
    std::vector<std::filesystem::directory_entry> entries;
    for (std::filesystem::directory_iterator at{folder, error}, end; !error && at != end; at.increment(error)) entries.push_back(*at);
#endif
    if (error) return false;
    *seen += entries.size();
    for (const auto& entry : entries) {
        const std::string name = entry.path().filename().string(), path = folder + "/" + name;
        if (const auto packed = Packed::Parse(name); packed && !packed->sum.empty()) {
            names.insert(Packed::Make(packed->sum, packed->size));
            continue;
        }
        struct stat info {};
        if (::stat(path.c_str(), &info) != 0) return false; // (also a link into a drive that is not there)
        if (S_ISDIR(info.st_mode) && !Named(path, names, watch, depth + 1, seen)) return false;
    }
    return true;
}
} // namespace detail
// root: the folder all mods are in. What is being installed or put aside beside it counts too.
inline Swept Sweep(const std::string& root, const Watcher& watch = {}) {
    Swept out;
    const std::string shared = Packed::SharedFolder(root), jobs = ModTemp::Root(root);
    struct stat info {};
    if (::stat(shared.c_str(), &info) != 0) return out;
    const std::lock_guard tree(ModTemp::TreeLock());
    std::set<std::string> names;
    std::size_t seen = 0, other = 0;
    // (Nothing at all in mods/: more likely a drive that is not there than a player without mods.)
    if (!detail::Named(root, names, watch, 0, &seen) || seen == 0) return out;
    errno = 0;
    if (::stat(jobs.c_str(), &info) == 0 ? !detail::Named(jobs, names, watch, 0, &other) : errno != ENOENT) return out;
    out.complete = true;
    for (const auto& entry : Mods::ListFolder(shared)) {
        const std::string name = entry.path().filename().string(), path = shared + "/" + name;
        const auto packed = Packed::Parse(name);
        if (!packed || !packed->sum.empty() || !Packed::IsSum(packed->real) || names.contains(name)) continue;
        if (::stat(path.c_str(), &info) != 0 || ::unlink(path.c_str()) != 0) continue;
        ++out.files;
        out.bytes += static_cast<std::uint64_t>(info.st_size);
    }
    const auto left = Mods::ListFolder(shared);
    if (left.size() == 1 && left.front().path().filename() == ElsewhereNote::kShared) ElsewhereNote::Set(shared + "/" + ElsewhereNote::kShared, false, {});
    (void)::rmdir(shared.c_str()); // when empty
    return out;
}

class Job {
public:
    struct Options {
        int level = kLevel;
        unsigned threads = kThreads;
        Disk::Writers* helper = nullptr; // writes the files, where there is one
        unsigned batch = kBatch;
        std::function<std::uint64_t()> free{}; // for the tests: the room there is
    };
    struct Totals {
        std::uint64_t files = 0;          // changed
        std::uint64_t before = 0, after = 0; // what those took and take
        std::uint64_t shared = 0;         // that now name a shared file
        std::uint64_t failed = 0;         // left as they were (they changed, or could not be written)
        std::uint64_t left = 0;           // ... because there was no room for them
        std::uint64_t missing = 0;        // the smallest of those needs this much more
    };

    // mods: the folder all mods are in; chosen: the mods to work on; all: every mod's folder.
    Job(std::string mods, std::vector<std::string> chosen, std::vector<std::string> all, Options options, Watcher watch)
        : mods_(std::move(mods)), chosen_(std::move(chosen)), all_(std::move(all)), options_(options), watch_(std::move(watch)) {}

    Totals totals() const { return totals_; }

    Error Pack() {
        if (!Begin()) return Error::write;
        for (const Entry& entry : List(mods_, chosen_, watch_))
            if (entry.stale) DropStale(entry);
        // What several have first: it is compressed once. Then the rest of the chosen ones.
        std::vector<std::vector<Entry>> twins = Twins();
        std::vector<Entry> entries = Plain();
        if (entries.empty() && twins.empty()) return End(Error::nothing);
        for (const Entry& entry : entries) total_ += entry.size;
        for (const auto& group : twins)
            for (const Entry& entry : group) hash_total_ += entry.sum.empty() ? entry.size : 0;
        Share(std::move(twins));
        if (!watch_.Stop()) {
            entries = Plain();
            total_ = done_;
            for (const Entry& entry : entries) total_ += entry.size;
            Gated(entries, options_.batch, [&](const std::vector<Entry*>& some, Packed::Writer& writer) { PackSome(some, writer); });
        }
        SweepAfter();
        return Ended(false);
    }

    Error Unpack() {
        std::vector<Entry> entries = List(mods_, chosen_, watch_);
        std::erase_if(entries, [&](const Entry& entry) {
            if (entry.stale) DropStale(entry);
            return entry.stale || !entry.packed;
        });
        if (entries.empty()) return Unmark(), Error::nothing;
        if (!Begin()) return Error::write;
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.size > b.size; });
        for (const Entry& entry : entries) total_ += entry.size;
        Gated(entries, 1, [&](const std::vector<Entry*>& some, Packed::Writer&) { UnpackOne(*some.front()); });
        if (!watch_.Stop()) Unmark();
        SweepAfter();
        return Ended(true);
    }

private:
    bool Begin() {
        job_ = ModTemp::NewJob(mods_);
        return !job_.empty();
    }
    Error End(Error error) {
        ModTemp::EndJob(job_);
        return error;
    }
    Error Ended(bool all) { // all: one that failed is an error
        if (watch_.Stop()) return End(Error::cancelled);
        if (totals_.left != 0) return End(Error::no_space);
        return End((all || totals_.files == 0) && totals_.failed != 0 ? Error::write : Error::none);
    }
    // The chosen mods' files that may be compressed, the largest first: none is left running alone at the end.
    std::vector<Entry> Plain() const {
        std::vector<Entry> entries = List(mods_, chosen_, watch_);
        std::erase_if(entries, [](const Entry& entry) { return entry.packed || entry.size <= kSmall; });
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.size > b.size; });
        return entries;
    }
    void SweepAfter() {
        if (watch_.Stop()) return;
        const Swept swept = Sweep(mods_, watch_);
        totals_.before += swept.bytes;
    }
    std::uint64_t Room() const { return options_.free ? options_.free() : SpaceGate::Free(job_); }
    std::string Temporary() { return job_ + "/file-" + std::to_string(temporaries_++); }
    void Done(std::uint64_t bytes) {
        const std::uint64_t done = done_ += bytes;
        if (watch_.progress) watch_.progress(std::min(done, total_), total_);
    }

    // work(files, writer) for all of them, on several threads, as there is room (space_gate.h); up to `batch` small ones at once.
    void Gated(std::vector<Entry>& entries, unsigned batch, const std::function<void(const std::vector<Entry*>&, Packed::Writer&)>& work) {
        std::vector<std::uint64_t> needs;
        for (const Entry& entry : entries) needs.push_back(entry.size);
        SpaceGate::Gate gate(std::move(needs), [this] { return Room(); });
        const auto stop = [this] { return watch_.Stop(); };
        Each(std::min<std::size_t>(entries.size(), options_.threads), [&](std::size_t, Packed::Writer& writer) {
            while (const auto first = gate.Take(true, stop)) {
                std::vector<std::size_t> taken{*first};
                std::uint64_t bytes = entries[*first].size;
                while (bytes <= kBatched * taken.size() && bytes < kBatchBytes && taken.size() < batch) {
                    const auto next = gate.Take(false, stop);
                    if (!next) break;
                    taken.push_back(*next);
                    bytes += entries[*next].size;
                }
                std::vector<Entry*> some;
                for (const std::size_t i : taken) some.push_back(&entries[i]);
                if (watch_.at) watch_.at(chosen_[some.front()->mod]);
                try {
                    work(some, writer);
                } catch (const std::exception&) { // (no memory: they stay as they are)
                    ++failed_;
                }
                for (const std::size_t i : taken) gate.Done(i);
            }
        });
        Left(gate);
    }
    void Left(const SpaceGate::Gate& gate) {
        if (watch_.Stop() || gate.left() == 0) return;
        totals_.missing = totals_.left == 0 ? gate.missing() : std::min(totals_.missing, gate.missing());
        totals_.left += gate.left();
    }
    // work(index, writer) for each index, on several threads.
    void Each(std::size_t count, const std::function<void(std::size_t, Packed::Writer&)>& work) {
        struct Shared {
            std::atomic<std::size_t> next{0};
            std::size_t count;
            const std::function<void(std::size_t, Packed::Writer&)>& work;
            Job& job;
        } shared{{}, count, work, *this};
        const auto run = [](void* user) -> void* {
            Shared& all = *static_cast<Shared*>(user);
            if (all.job.watch_.on_thread) all.job.watch_.on_thread();
            Packed::Writer writer(all.job.options_.level);
            for (std::size_t i; !all.job.watch_.Stop() && (i = all.next++) < all.count;) {
                try {
                    all.work(i, writer);
                } catch (const std::exception&) { // (no memory: that file stays as it is)
                    ++all.job.failed_;
                }
            }
            return nullptr;
        };
        std::vector<pthread_t> threads;
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) == 0) {
            (void)pthread_attr_setstacksize(&attributes, 1u << 20);
            for (unsigned i = 1; i < options_.threads && i < count; ++i)
                if (pthread_t thread; pthread_create(&thread, &attributes, run, &shared) == 0) threads.push_back(thread);
            pthread_attr_destroy(&attributes);
        }
        run(&shared);
        for (const pthread_t thread : threads) pthread_join(thread, nullptr);
        totals_.failed = failed_;
    }

    // The mark that a mod has compressed files: there before the first of them.
    bool Mark(const std::string& mod) {
        const std::lock_guard lock(lock_);
        if (marked_.contains(mod)) return true;
        static constexpr std::string_view kText =
            "Files in this mod whose names end in .tzs are compressed. The app reads them as they are.\n"
            "Files whose names end in .tzr are also in other mods: their content is in the folder mods-shared, beside\n"
            "the mods folder, once for all of them. This mod can be deleted like any other, but unpack it before you\n"
            "copy it to another place, and do not delete mods-shared.\n"
            "To get the plain files back, open the game's settings > Mods > Compress mods, or run on a PC:\n"
            "  zstd -d <name>.<number>.tzs -o <name>\n"
            "  zstd -d mods-shared/<long number>.<number>.tzs -o <name>   (for <name>.<number>.<long number>.tzr)\n"
            "Keep this file as long as there are any.\n";
        const std::string path = mod + "/" + Packed::kMark;
        const Disk::Handle out(::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666));
        if (!out || !Disk::WriteAll(out.get(), kText.data(), kText.size()) || ::fsync(out.get()) != 0) return false;
        Disk::SyncFolder(mod);
        marked_.insert(mod);
        return true;
    }
    void Unmark() {
        for (const std::string& mod : chosen_) {
            const std::lock_guard tree(ModTemp::TreeLock());
            const std::vector<Entry> left = List(mods_, {mod});
            // (Not when a folder could not be read: what is in it may be compressed, and is nothing without the mark.)
            std::set<std::string> names;
            std::size_t seen = 0;
            if (!detail::Named(mod, names, {}, 0, &seen) || !names.empty()) continue;
            if (std::none_of(left.begin(), left.end(), [](const Entry& entry) { return entry.packed; }))
                (void)::unlink((mod + "/" + Packed::kMark).c_str());
        }
    }
    static bool Unchanged(const Entry& entry) {
        Entry now;
        return detail::Describe(entry.Path(), now) && now.SameFile(entry) && now.stored == entry.stored && now.time == entry.time;
    }
    // It goes when the one that counts is there (an earlier run ended between the two, or the player copied a newer one in).
    void DropStale(const Entry& entry) {
        const std::lock_guard tree(ModTemp::TreeLock());
        struct stat info {};
        if (::stat((entry.folder + "/" + entry.real).c_str(), &info) == 0 ||
            (!entry.sum.empty() && ::stat((entry.folder + "/" + Packed::Make(entry.real, entry.size)).c_str(), &info) == 0))
            (void)::unlink(entry.Path().c_str());
    }
    struct Swap {
        Entry* entry;
        std::string made, name; // `made` takes the entry's place as `name`
        std::string old{};
        bool well = false;
    };
    // The entries say what is there afterwards. The old ones go once all of the new ones' names are on the disk.
    void Replace(std::vector<Swap>& swaps) {
        const std::lock_guard tree(ModTemp::TreeLock());
        std::set<std::string> folders;
        for (Swap& swap : swaps) {
            const Entry& entry = *swap.entry;
            const std::string target = entry.folder + "/" + swap.name;
            swap.old = entry.Path();
            struct stat info {};
            // (Unpacked beside a plain one that came meanwhile: that one counts and stays.)
            if (!Unchanged(entry) || (entry.packed && swap.name == entry.real && ::stat(target.c_str(), &info) == 0)) continue;
            swap.well = std::rename(swap.made.c_str(), target.c_str()) == 0;
            if (swap.well) folders.insert(entry.folder);
        }
        for (const std::string& folder : folders) Disk::SyncFolder(folder);
        if (!folders.empty()) watch_.Step("renamed");
        for (Swap& swap : swaps) {
            if (!swap.well) continue;
            Entry& entry = *swap.entry;
            const std::string target = entry.folder + "/" + swap.name;
            if (target != swap.old) (void)::unlink(swap.old.c_str());
            watch_.Step("replaced");
            const std::uint64_t before = entry.stored;
            entry.file = swap.name;
            entry.packed = swap.name != entry.real;
            (void)detail::Describe(target, entry);
            const std::lock_guard lock(lock_);
            ++totals_.files;
            totals_.before += before;
            totals_.after += entry.stored;
        }
    }
    bool Replace(Entry& entry, const std::string& made, const std::string& name) {
        std::vector<Swap> one{{&entry, made, name}};
        Replace(one);
        return one.front().well;
    }
    bool Failed(const std::string& made) {
        (void)::unlink(made.c_str());
        if (!watch_.Stop()) ++failed_;
        return false;
    }

    // Whether a file gets smaller, from a few of its frames: music and pictures do not, and are most of many mods.
    static bool Promising(const Content& from, Packed::Writer& writer, std::vector<char>& buffer) {
        const std::uint64_t frames = from.size() / Packed::kFrame;
        if (frames < 24) return true;
        std::uint64_t in = 0, out = 0;
        for (std::uint64_t i = 0; i < 8; ++i) {
            if (!from.Read(buffer.data(), Packed::kFrame, (frames * i / 8) * Packed::kFrame)) return true;
            in += Packed::kFrame;
            out += writer.Frame(buffer.data(), Packed::kFrame, {});
        }
        (void)writer.Finish([](const void*, std::size_t) { return true; });
        return out < in * 97 / 100;
    }
    // `made` filled by `work`, on the disk when it returns true. If the helper is lost, all over again without it.
    bool Fill(const std::string& made, const std::function<bool(Disk::BlockWriter&)>& work) {
        for (;;) {
            Disk::BlockWriter out(made, options_.helper);
            if (out && work(out) && out.Close()) return true;
            if (!out.lost() || watch_.Stop()) return false;
        }
    }
    // Compresses `from` into `out`. always: also when it gets hardly smaller (it is to be shared); else `small` says
    // that it did, and false is returned.
    bool Put(const Content& from, Disk::BlockWriter& out, Packed::Writer& writer, bool always, bool* small) {
        std::vector<char> buffer(Packed::kFrame);
        std::uint64_t stored = 0;
        const Packed::Write write = [&](const void* data, std::size_t size) {
            stored += size;
            return out.Write(data, size);
        };
        bool whole = true;
        for (std::uint64_t at = 0; whole && at < from.size();) {
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(Packed::kFrame, from.size() - at));
            whole = !watch_.Stop() && from.Read(buffer.data(), now, at) && writer.Frame(buffer.data(), now, write) != 0;
            at += now;
            if (whole) Done(now);
        }
        // (Finish also makes the writer ready for the next file.)
        whole = writer.Finish(whole ? write : [](const void*, std::size_t) { return true; }) && whole;
        if (whole && !always && stored > from.size() / 100 * 95) return *small = true, false;
        return whole;
    }
    bool Compress(const Content& from, const std::string& made, Packed::Writer& writer, bool always, bool* small = nullptr) {
        return Fill(made, [&](Disk::BlockWriter& out) { return Put(from, out, writer, always, small); });
    }
    void PackSome(const std::vector<Entry*>& entries, Packed::Writer& writer) {
        struct Making {
            Entry* entry;
            std::unique_ptr<Content> from;
            std::string made;
            std::unique_ptr<Disk::BlockWriter> out;
        };
        std::vector<Making> making;
        for (Entry* entry : entries) {
            if (watch_.Stop()) break;
            if (entry->real.size() > 200 || !Unchanged(*entry)) continue;
            Making one{entry, std::make_unique<Content>(*entry), {}, nullptr};
            if (!*one.from || one.from->size() != entry->size) {
                (void)Failed({});
                continue;
            }
            std::vector<char> buffer(Packed::kFrame);
            if (!Promising(*one.from, writer, buffer)) {
                Done(entry->size);
                continue;
            }
            one.made = Temporary();
            one.out = std::make_unique<Disk::BlockWriter>(one.made, options_.helper);
            bool small = false;
            if (*one.out && Put(*one.from, *one.out, writer, false, &small)) {
                (void)one.out->Shut(); // (a failure shows when it is closed)
            } else if (small) {
                one.out.reset();
                (void)::unlink(one.made.c_str());
                continue;
            }
            making.push_back(std::move(one));
        }
        std::vector<Swap> swaps;
        for (Making& one : making) {
            const bool closed = one.out && *one.out && one.out->Close();
            one.out.reset();
            bool small = false;
            // (Without the helper, or alone: too many files open at once.)
            if (!closed && (watch_.Stop() || !Compress(*one.from, one.made, writer, false, &small))) {
                if (small) (void)::unlink(one.made.c_str());
                else (void)Failed(one.made);
                continue;
            }
            watch_.Step("made");
            if (!Same(*one.from, Content(one.made, one.entry->size), watch_) || !Mark(chosen_[one.entry->mod])) {
                (void)Failed(one.made);
                continue;
            }
            watch_.Step("compared");
            swaps.push_back({one.entry, one.made, Packed::Make(one.entry->real, one.entry->size)});
        }
        Replace(swaps);
        for (const Swap& swap : swaps)
            if (!swap.well) (void)Failed(swap.made);
    }
    bool UnpackOne(Entry& entry) {
        const Content from(entry);
        if (!from) return Failed({});
        const std::string made = Temporary();
        const bool whole = Fill(made, [&](Disk::BlockWriter& out) {
            std::vector<char> buffer(4 * Packed::kFrame);
            for (std::uint64_t at = 0; at < entry.size;) {
                const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), entry.size - at));
                if (watch_.Stop() || !from.Read(buffer.data(), now, at) || !out.Write(buffer.data(), now)) return false;
                at += now;
                Done(now);
            }
            return true;
        });
        if (!whole) return Failed(made);
        watch_.Step("made");
        if (!Same(from, Content(made, 0), watch_)) return Failed(made);
        watch_.Step("compared");
        return Replace(entry, made, entry.real) || Failed(made);
    }

    bool Chosen(const Entry& entry) const {
        return std::find(chosen_.begin(), chosen_.end(), all_[entry.mod]) != chosen_.end();
    }
    // Files of one size that may be the same, a chosen mod's and one that is not shared yet among them.
    std::vector<std::vector<Entry>> Twins() const {
        std::map<std::uint64_t, std::vector<Entry>> sizes;
        for (Entry& entry : List(mods_, all_, watch_))
            if (!entry.stale && entry.size > kSmall && entry.real.size() <= Packed::kLongest) sizes[entry.size].push_back(std::move(entry));
        std::vector<std::vector<Entry>> out;
        for (auto& [size, group] : sizes)
            if (Worth(group)) out.push_back(std::move(group));
        return out;
    }
    template <class Group> bool Worth(const Group& group) const {
        return group.size() > 1 && std::any_of(group.begin(), group.end(), [&](const Entry& entry) { return Chosen(entry); }) &&
               std::any_of(group.begin(), group.end(), [](const Entry& entry) { return entry.sum.empty(); });
    }
    void Share(std::vector<std::vector<Entry>> groups) {
        // The content's sum of each that has none in its name.
        std::vector<Entry*> files;
        for (auto& group : groups)
            for (Entry& entry : group)
                if (entry.sum.empty()) files.push_back(&entry);
        std::vector<std::string> sums(files.size());
        Each(files.size(), [&](std::size_t i, Packed::Writer&) {
            const Content from(*files[i]);
            if (!from || from.size() != files[i]->size) return;
            if (watch_.at) watch_.at(all_[files[i]->mod]);
            self_update_sha256 hash;
            self_update_sha256_start(&hash);
            std::vector<char> buffer(4 * Packed::kFrame);
            for (std::uint64_t at = 0; at < from.size();) {
                const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), from.size() - at));
                if (watch_.Stop() || !from.Read(buffer.data(), now, at)) return;
                self_update_sha256_add(&hash, buffer.data(), now);
                at += now;
                const std::uint64_t hashed = hashed_ += now;
                if (watch_.hashing) watch_.hashing(std::min(hashed, hash_total_), hash_total_);
            }
            std::array<unsigned char, 32> sum{};
            self_update_sha256_finish(&hash, sum.data());
            for (const unsigned char byte : sum)
                for (const int digit : {byte >> 4, byte & 15}) sums[i].push_back("0123456789abcdef"[digit]);
        });
        std::map<const Entry*, std::string> summed;
        for (std::size_t i = 0; i < files.size(); ++i) summed[files[i]] = sums[i];
        std::vector<std::pair<std::string, std::vector<Entry>>> same;
        for (auto& group : groups) {
            std::map<std::string, std::vector<Entry>> by_sum;
            for (Entry& entry : group)
                if (const std::string sum = entry.sum.empty() ? summed[&entry] : entry.sum; !sum.empty()) by_sum[sum].push_back(std::move(entry));
            for (auto& [sum, entries] : by_sum)
                if (Worth(entries)) same.emplace_back(sum, std::move(entries));
        }
        std::vector<std::uint64_t> needs;
        for (const auto& [sum, entries] : same) needs.push_back(entries.front().size);
        SpaceGate::Gate gate(std::move(needs), [this] { return Room(); });
        const auto stop = [this] { return watch_.Stop(); };
        Each(std::min<std::size_t>(same.size(), options_.threads), [&](std::size_t, Packed::Writer& writer) {
            while (const auto i = gate.Take(true, stop)) {
                try {
                    ShareGroup(same[*i].first, same[*i].second, writer);
                } catch (const std::exception&) {
                    ++failed_;
                }
                gate.Done(*i);
            }
        });
        // (Those left are looked at again one by one.)
    }
    // `path` holds what `from` does, checked: as it was there, or made from it.
    bool InStore(const std::string& path, const Entry& from, Packed::Writer& writer) {
        const Content content(from);
        if (Same(content, Content(path, from.size), watch_)) return true;
        if (watch_.Stop() || !content) return false;
        const std::string made = Temporary();
        // A compressed one is taken as it is.
        if (from.packed ? !Copy(from.Path(), made) : !Compress(content, made, writer, true)) return Failed(made);
        watch_.Step("made");
        if (!Same(content, Content(made, from.size), watch_)) return Failed(made);
        watch_.Step("compared");
        (void)::mkdir(Packed::SharedFolder(mods_).c_str(), 0777);
        struct stat before {}, after {};
        const bool damaged = ::stat(path.c_str(), &before) == 0;
        if (std::rename(made.c_str(), path.c_str()) != 0) return Failed(made);
        Disk::SyncFolder(Packed::SharedFolder(mods_));
        watch_.Step("stored");
        (void)::stat(path.c_str(), &after);
        const std::lock_guard lock(lock_);
        if (damaged) totals_.before += static_cast<std::uint64_t>(before.st_size);
        totals_.after += static_cast<std::uint64_t>(after.st_size);
        return true;
    }
    bool Copy(const std::string& path, const std::string& made) {
        const Disk::Handle from(OpenPlain(path));
        struct stat info {};
        if (!from || ::fstat(from.get(), &info) != 0) return false;
        const auto size = static_cast<std::uint64_t>(info.st_size);
        return Fill(made, [&](Disk::BlockWriter& out) {
            std::vector<char> buffer(1u << 20);
            for (std::uint64_t at = 0; at < size;) {
                const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), size - at));
                if (watch_.Stop() || !Disk::ReadAt(from.get(), buffer.data(), now, at) || !out.Write(buffer.data(), now)) return false;
                at += now;
            }
            return true;
        });
    }
    void ShareGroup(const std::string& sum, std::vector<Entry>& entries, Packed::Writer& writer) {
        std::erase_if(entries, [](const Entry& entry) { return !entry.sum.empty(); });
        std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.packed > b.packed; });
        const std::string file = Packed::Make(sum, entries.front().size), path = Packed::SharedFolder(mods_) + "/" + file;
        if (!InStore(path, entries.front(), writer)) return;
        for (std::size_t i = 0; i < entries.size() && !watch_.Stop(); ++i) {
            Entry& entry = entries[i];
            if ((i != 0 && !Same(Content(path, entry.size), Content(entry), watch_)) || !Mark(all_[entry.mod])) continue;
            const std::string made = Temporary(), text = std::string(Packed::kShared) + "/" + file + "\n";
            {
                Disk::Handle out(::open(made.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666));
                if (!out || !Disk::WriteAll(out.get(), text.data(), text.size()) || ::fsync(out.get()) != 0 || !out.Close()) {
                    (void)Failed(made);
                    continue;
                }
            }
            watch_.Step("named");
            if (Replace(entry, made, Packed::Make(entry.real, entry.size, sum))) {
                const std::lock_guard lock(lock_);
                ++totals_.shared;
            } else {
                (void)Failed(made);
            }
        }
    }

    const std::string mods_;
    const std::vector<std::string> chosen_, all_;
    const Options options_;
    const Watcher watch_;
    std::string job_;
    std::atomic<unsigned> temporaries_{0};
    std::atomic<std::uint64_t> done_{0}, hashed_{0}, failed_{0};
    std::uint64_t total_ = 0, hash_total_ = 0;
    std::mutex lock_; // marked_, totals_
    std::set<std::string> marked_;
    Totals totals_;
};

// ---- what there is to save, for the menu ----

struct Space {
    std::uint64_t files = 0, packed = 0; // game files, and how many of them are compressed
    std::uint64_t size = 0;     // what they hold
    std::uint64_t stored = 0;   // what they take (a file shared by n mods: a part of it each)
    std::uint64_t possible = 0; // about what compressing would still save
};
struct Measured {
    std::vector<Space> mods; // as `chosen`
    Space all;
};
// Compresses a few samples of each kind of file and compares a few places of files that may be the same: about, and
// soon.
inline Measured Measure(const std::string& root, const std::vector<std::string>& chosen, const std::vector<std::string>& every,
                        const Watcher& watch = {}) {
    Measured out;
    out.mods.resize(chosen.size());
    std::vector<Entry> entries = List(root, every, watch);
    std::erase_if(entries, [](const Entry& entry) { return entry.stale; });
    std::map<std::string, std::uint64_t> users;
    for (const Entry& entry : entries)
        if (!entry.sum.empty()) ++users[entry.shared];
    const auto place = [&](const Entry& entry) {
        return static_cast<std::size_t>(std::find(chosen.begin(), chosen.end(), every[entry.mod]) - chosen.begin());
    };
    std::map<std::string, std::vector<const Entry*>> kinds;
    for (const Entry& entry : entries) {
        const std::size_t mod = place(entry);
        if (mod == chosen.size()) continue;
        for (Space* space : {&out.mods[mod], &out.all}) {
            ++space->files;
            space->packed += entry.packed;
            space->size += entry.size;
            space->stored += entry.stored + (entry.sum.empty() ? 0 : entry.held / users.at(entry.shared));
        }
        const std::size_t dot = entry.real.find_last_of('.');
        if (!entry.packed && entry.size > kSmall)
            kinds[dot == std::string::npos ? std::string{} : Mods::Lower(entry.real.substr(dot))].push_back(&entry);
    }
    // How much of each kind is left, the kinds that take the most first.
    std::vector<std::pair<std::uint64_t, std::string>> order;
    for (const auto& [kind, files] : kinds) {
        std::uint64_t bytes = 0;
        for (const Entry* entry : files) bytes += entry->size;
        order.emplace_back(bytes, kind);
    }
    std::sort(order.rbegin(), order.rend());
    std::map<std::string, double> left;
    Packed::Writer writer(kLevel);
    std::vector<char> buffer(Packed::kFrame), other(Packed::kFrame);
    for (std::size_t k = 0; k < order.size() && k < 8 && !watch.Stop(); ++k) {
        const auto& files = kinds[order[k].second];
        std::uint64_t in = 0, made = 0;
        for (std::size_t i = 0; i < 8 && !watch.Stop(); ++i) {
            const Entry& entry = *files[files.size() * i / 8];
            const Content from(entry);
            const std::uint64_t frames = (entry.size - 1) / Packed::kFrame + 1, at = frames * i / 8 * Packed::kFrame;
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(Packed::kFrame, entry.size - at));
            if (!from || !from.Read(buffer.data(), now, at)) continue;
            in += now;
            made += writer.Frame(buffer.data(), now, {});
        }
        if (in != 0) left[order[k].second] = static_cast<double>(made) / static_cast<double>(in);
    }
    const auto saved = [&](const Entry& entry) -> std::uint64_t {
        if (entry.packed || entry.size <= kSmall) return 0;
        const std::size_t dot = entry.real.find_last_of('.');
        const auto found = left.find(dot == std::string::npos ? std::string{} : Mods::Lower(entry.real.substr(dot)));
        return found == left.end() || found->second > 0.95 ? 0 : static_cast<std::uint64_t>(static_cast<double>(entry.size) * (1.0 - found->second));
    };
    std::map<std::pair<std::uint64_t, std::string>, std::vector<const Entry*>> twins;
    for (const Entry& entry : entries) {
        if (const std::size_t mod = place(entry); mod != chosen.size()) {
            out.mods[mod].possible += saved(entry);
            out.all.possible += saved(entry);
        }
        if (entry.size > kSmall && entry.real.size() <= Packed::kLongest) twins[{entry.size, Mods::Lower(entry.real)}].push_back(&entry);
    }
    const auto alike = [&](const Entry& a, const Entry& b) {
        const Content one(a), two(b);
        if (!one || !two) return false;
        for (const std::uint64_t part : {0, 1, 2}) {
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(64u << 10, a.size));
            const std::uint64_t at = (a.size - now) / 2 * part;
            if (!one.Read(buffer.data(), now, at) || !two.Read(other.data(), now, at) || std::memcmp(buffer.data(), other.data(), now) != 0)
                return false;
        }
        return true;
    };
    for (const auto& [key, group] : twins) {
        if (group.size() < 2 || watch.Stop()) continue;
        std::vector<char> counted(group.size(), 0);
        for (std::size_t i = 0; i < group.size(); ++i) {
            if (counted[i]) continue;
            std::map<std::size_t, std::uint64_t> per_mod; // what each chosen mod's copies would still take
            bool outside = false; // one stays anyway: it is shared already, or another mod's
            std::uint64_t whole = std::numeric_limits<std::uint64_t>::max();
            std::size_t copies = 0;
            const auto count = [&](const Entry& entry) {
                if (!entry.sum.empty()) {
                    copies += !std::exchange(outside, true);
                    return;
                }
                ++copies;
                if (const std::size_t mod = place(entry); mod == chosen.size()) outside = true;
                else per_mod[mod] += entry.stored - std::min(entry.stored, saved(entry));
                whole = std::min(whole, entry.stored - std::min(entry.stored, saved(entry)));
            };
            count(*group[i]);
            for (std::size_t j = i + 1; j < group.size(); ++j) {
                const Entry &a = *group[i], &b = *group[j];
                if (counted[j] || !(!a.sum.empty() && !b.sum.empty() ? a.sum == b.sum : alike(a, b))) continue;
                counted[j] = 1;
                count(b);
            }
            if (copies < 2 || per_mod.empty()) continue;
            std::uint64_t together = 0;
            for (const auto& [mod, bytes] : per_mod) {
                together += bytes;
                out.mods[mod].possible += outside || per_mod.size() > 1 ? bytes : bytes - std::min(bytes, whole);
            }
            out.all.possible += outside ? together : together - std::min(together, whole);
        }
    }
    return out;
}

// What a job would have to do, beforehand: about.
struct Outlook {
    std::vector<SpaceGate::Item> files; // to be made
    std::uint64_t saving = 0;           // unpacking: what is taken more
    std::uint64_t bytes = 0, hashed = 0; // to be worked on, and read before that to find equal files
};
inline Outlook LookAhead(const std::string& root, const std::vector<std::string>& chosen, const std::vector<std::string>& every, bool unpack,
                         const Watcher& watch = {}) {
    Outlook out;
    std::vector<Entry> entries = List(root, every, watch);
    std::erase_if(entries, [&](const Entry& entry) { return entry.stale; });
    const auto is_chosen = [&](const Entry& entry) { return std::find(chosen.begin(), chosen.end(), every[entry.mod]) != chosen.end(); };
    if (unpack) {
        for (const Entry& entry : entries) {
            if (!entry.packed || !is_chosen(entry)) continue;
            out.files.push_back({entry.size, static_cast<std::int64_t>(entry.stored) - static_cast<std::int64_t>(entry.size)});
            out.bytes += entry.size;
            out.saving += entry.size - std::min(entry.size, entry.stored);
        }
        return out;
    }
    out.saving = Measure(root, chosen, every, watch).all.possible;
    std::map<std::uint64_t, std::array<std::uint64_t, 3>> sizes; // how many, not shared yet, chosen
    for (const Entry& entry : entries) {
        if (entry.size <= kSmall) continue;
        auto& [count, single, ours] = sizes[entry.size];
        ++count;
        single += entry.sum.empty();
        ours += is_chosen(entry);
        if (entry.packed || !is_chosen(entry)) continue;
        out.files.push_back({entry.size, 0});
        out.bytes += entry.size;
    }
    for (const auto& [size, found] : sizes)
        if (found[0] > 1 && found[2] != 0) out.hashed += size * found[1];
    const double part = out.bytes == 0 ? 0 : std::min(1.0, static_cast<double>(out.saving) / static_cast<double>(out.bytes));
    for (SpaceGate::Item& item : out.files) item.gives = static_cast<std::int64_t>(static_cast<double>(item.need) * part);
    return out;
}

} // namespace Eden::ModsPack
