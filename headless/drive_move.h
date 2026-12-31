// SPDX-License-Identifier: GPL-3.0-or-later
// Games, updates, DLC and mods moved between the console and a USB drive, both ways (Move).
//
// The power can go and the drive be pulled out at any moment. So the copy is made under another name, brought to the
// disk, read back and compared with what was read; then it gets its name, that is brought to the disk too, and only then
// the source goes. What was there under that name goes last, or comes back:
//   <to>.move.part    a copy under way, or something on its way out (a folder is never half deleted under its own name)
//   <to>.move.old     what was there, while the new one takes its place
//   <to>.ready        a whole new file that takes the place of another (disk_files.h Replace)
// Sweep does what is to be done about them after a stop. A mod's folder is made in a job folder beside mods/ instead,
// whose journal does the same (mod_temp.h).
//
// The shared files a compressed mod names (packed_name.h) go first. Those of the source stay: ModsPack::Sweep.
#pragma once
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "disk_files.h"
#include "disk_writer.h"
#include "mod_temp.h"
#include "mods.h"
#include "packed_name.h"

namespace Eden::DriveMove {

inline constexpr const char* kPart = ".move.part";
inline constexpr const char* kOld = ".move.old";
inline constexpr std::size_t kBlock = 8u << 20; // (the console writes small blocks slowly)
inline constexpr std::size_t kBlocks = 4;       // read ahead
inline constexpr std::size_t kBatch = 64;       // small files brought to the disk together, no more than kBatchBytes
inline constexpr std::uint64_t kBatchBytes = 32u << 20;
inline constexpr std::uint64_t kCluster = 128u << 10; // what the smallest file takes on a large exFAT drive

struct Item {
    std::string from, to;
    bool tree = false;                // a folder
    std::string from_mods{}, to_mods{}; // set for a mod: the mods folders it is in and goes to (`to` lies in the second)
    bool overwrite = false;           // what is at `to` may go
    std::uint64_t bytes = 0;          // for the caller (Measure)
    bool Mod() const { return !to_mods.empty(); }
};
enum class Same { ask, overwrite, rename, skip }; // what the player wants when the name is taken
enum class Error {
    none,
    cancelled, no_space, read, write,
    different,      // the copy is not what was read
    changed,        // the source, meanwhile
    taken,          // something is at `to`, and is not to go (or is a folder where a file goes, or the other way round)
    shared_missing, // a compressed mod names a shared file that is not there
    name,           // a name in it is not possible on an exFAT drive
    same,           // `from` and `to` are the same, or one is in the other
    left,           // it is at `to`, whole; the source is still there too: it could not go, or the drive does not say
                    // that the new one is on the disk
};
struct Hooks {
    std::function<bool()> stop;                                                      // true: end it
    std::function<void(bool comparing, std::uint64_t done, std::uint64_t total)> progress;
    std::function<void()> on_thread;                                                 // first thing on the reading thread
    std::function<void(const char*)> step;                                           // for the tests: what has just been done
    Disk::Writers* writers = nullptr;                                                // the console slows down what the app itself writes (disk_writer.h)
    bool always_copy = false;                                                        // for the tests: as between two drives
    bool Stop() const { return stop && stop(); }
    void Step(const char* name) const { if (step) step(name); }
};

// ---- names ----

// Whether an exFAT drive can have every name in this path.
inline bool NameOk(std::string_view path) {
    while (!path.empty()) {
        const std::size_t slash = path.find('/');
        const std::string_view name = path.substr(0, slash);
        path.remove_prefix(slash == std::string_view::npos ? path.size() : slash + 1);
        if (name.empty()) continue;
        if (name.size() > 255 || name.back() == '.' || name.back() == ' ') return false; // (also "." and "..")
        for (const char c : name)
            if (static_cast<unsigned char>(c) < 0x20 || std::string_view{"\\:*?\"<>|"}.find(c) != std::string_view::npos) return false;
    }
    return true;
}
// Something is there, or it cannot be told.
inline bool Taken(const std::string& to) { return !Disk::NotThere(to); }
// "name (2).nsp", or (3) ..; "name (2)" for a folder. taken: names that other items of the job will have.
inline std::string FreeName(const std::string& to, bool tree, const std::function<bool(const std::string&)>& taken = {}) {
    const std::size_t slash = to.find_last_of('/'), leaf = slash == std::string::npos ? 0 : slash + 1, dot = to.find_last_of('.');
    const std::size_t end = tree || dot == std::string::npos || dot <= leaf ? to.size() : dot;
    for (int number = 2;; ++number)
        if (std::string name = to.substr(0, end) + " (" + std::to_string(number) + ")" + to.substr(end);
            (!taken || !taken(name)) && (number > 9999 || !Taken(name)))
            return name; // (past 9999 the drive does not answer: Move says so)
}
// Sets the item to what was chosen. False: it is not to be moved (skip), or the player has to be asked.
inline bool Choose(Item& item, Same same, const std::function<bool(const std::string&)>& taken = {}) {
    if (!Taken(item.to) && !(taken && taken(item.to))) return true;
    if (same == Same::overwrite) item.overwrite = true;
    if (same == Same::rename) item.to = FreeName(item.to, item.tree, taken);
    return same == Same::overwrite || same == Same::rename;
}

namespace detail {
inline std::string Parent(const std::string& path) {
    const std::size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string{} : path.substr(0, slash);
}
inline std::int64_t Time(const struct stat& info) {
    return static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1'000'000'000 + static_cast<std::int64_t>(info.st_mtim.tv_nsec);
}
inline bool IsFolder(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}
// (Size and time too: a drive may give several files one number.)
inline bool SameFile(const std::string& a, const std::string& b) {
    struct stat one {}, two {};
    if (a == b) return true;
    if (::stat(a.c_str(), &one) != 0 || ::stat(b.c_str(), &two) != 0) return false;
    return one.st_dev == two.st_dev && one.st_ino == two.st_ino && one.st_mode == two.st_mode && one.st_size == two.st_size &&
           Time(one) == Time(two);
}
inline bool Within(std::string path, const std::string& folder) {
    for (; !path.empty(); path = Parent(path))
        if (SameFile(path, folder)) return true;
    return false;
}
// The folder that is there already on the way to `path`.
inline std::string Nearest(std::string path) {
    while (!path.empty() && !IsFolder(path)) path = Parent(path);
    return path.empty() ? "/" : path;
}
inline bool MakeFolders(const std::string& path, std::vector<std::string>& made) {
    if (path.empty() || IsFolder(path)) return true;
    if (!MakeFolders(Parent(path), made)) return false;
    if (::mkdir(path.c_str(), 0777) != 0) return errno == EEXIST;
    made.push_back(path);
    return true;
}
inline bool Remove(const std::string& path) { return Disk::NotThere(path) || ModInstall::RemoveTree(path); }
// What was at `path`, now that something else is there. (Under the other name first: half of it never comes back.)
inline bool Discard(const std::string& path) {
    const std::string old = path + kOld, part = path + kPart;
    return Remove(part) && std::rename(old.c_str(), part.c_str()) == 0 && Remove(part);
}

// All names in a folder. False: they could not all be read, and what is not known of must not be deleted with the rest.
inline bool Names(const std::string& folder, std::vector<std::string>& names) {
    std::error_code error;
#if defined(__PROSPERO__)
    const auto entries = Eden::ReadNativeDirectory(folder, error);
#else
    std::vector<std::filesystem::directory_entry> entries;
    for (std::filesystem::directory_iterator at{folder, error}, end; !error && at != end; at.increment(error)) entries.push_back(*at);
#endif
    if (error) return false;
    for (const auto& entry : entries) names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    return true;
}

struct Found {
    std::string path; // in the item; empty: the item itself, a file
    bool folder = false;
    std::uint64_t size = 0;
    std::int64_t time = 0;
    bool operator==(const Found&) const = default;
};
inline bool Describe(const std::string& path, Found& found) {
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0 || (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode))) return false;
    found.folder = S_ISDIR(info.st_mode);
    if (found.folder) return true;
    found.size = static_cast<std::uint64_t>(info.st_size);
    found.time = Time(info);
    return true;
}
// Everything in a folder, each folder before what is in it; and the shared files named there. A link is an error.
inline bool Walk(const std::string& root, const std::string& inner, bool marked, std::vector<Found>& out, std::set<std::string>* shared,
                 int depth = 0) {
    const std::string folder = root + inner;
    if (const Disk::Handle real(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW)); !real || depth > 40) return false;
    std::vector<std::string> names;
    if (!Names(folder, names)) return false;
    marked = marked || (shared && Packed::Marked(folder));
    for (const std::string& name : names) {
        Found found{inner + "/" + name};
        if (!Describe(folder + "/" + name, found)) return false;
        out.push_back(found);
        if (found.folder) {
            if (!Walk(root, found.path, marked, out, shared, depth + 1)) return false;
        } else if (const auto packed = marked ? Packed::Parse(name) : std::nullopt; packed && !packed->sum.empty()) {
            shared->insert(Packed::Make(packed->sum, packed->size));
        }
    }
    return true;
}

struct File {
    std::string from, to;
    std::uint64_t size = 0;
    std::int64_t time = 0;
};
struct Contents {
    std::vector<Found> found;
    std::set<std::string> named; // the shared files it needs
    std::vector<File> shared;    // those the target has not (to: only the name)
};
inline Error Look(const Item& item, Contents& out) {
    if (Found self; !Describe(item.from, self) || self.folder != item.tree) return Error::read;
    else if (!item.tree) return out.found.push_back(self), Error::none;
    if (!Walk(item.from, "", false, out.found, item.Mod() ? &out.named : nullptr)) return Error::read;
    for (const std::string& name : out.named) {
        Found here, there;
        const std::string path = Packed::SharedFolder(item.from_mods) + "/" + name;
        if (!Describe(path, here) || here.folder) return Error::shared_missing;
        if (Describe(Packed::SharedFolder(item.to_mods) + "/" + name, there) && !there.folder && there.size == here.size) continue;
        out.shared.push_back({path, name, here.size, here.time});
    }
    return Error::none;
}

// Tells a damaged copy from a good one; no protection against somebody who wants to deceive. Every part but the last
// is a multiple of 32 bytes.
class Sum {
public:
    void Add(const char* data, std::size_t size) {
        length_ += size;
        std::array<std::uint64_t, 4> lanes = lanes_;
        for (; size >= 32; data += 32, size -= 32)
            for (std::size_t i = 0; i < 4; ++i) lanes[i] = Round(lanes[i], Load(data + 8 * i, 8));
        for (std::size_t i = 0; size > 0; ++i) {
            const std::size_t now = std::min<std::size_t>(size, 8);
            lanes[i] = Round(lanes[i], Load(data, now));
            data += now;
            size -= now;
        }
        lanes_ = lanes;
    }
    std::uint64_t Value() const {
        std::uint64_t value = length_ * kTwo;
        for (const std::uint64_t lane : lanes_) {
            value = (value ^ Round(0, lane)) * kOne + kThree;
            value ^= value >> 32;
        }
        return value;
    }

private:
    static constexpr std::uint64_t kOne = 0x9E3779B185EBCA87ull, kTwo = 0xC2B2AE3D27D4EB4Full, kThree = 0x165667B19E3779F9ull;
    static std::uint64_t Load(const char* from, std::size_t size) {
        std::uint64_t value = 0;
        std::memcpy(&value, from, size);
        return value;
    }
    static std::uint64_t Round(std::uint64_t lane, std::uint64_t value) { return std::rotl(lane + value * kTwo, 31) * kOne; }
    std::array<std::uint64_t, 4> lanes_{kOne + kTwo, kTwo, kThree, 0 - kOne};
    std::uint64_t length_ = 0;
};

// The memory for what is read ahead: taken once, for the copying and the comparing (the console is slow to give it).
struct Buffers {
    explicit Buffers(std::uint64_t largest)
        : size(static_cast<std::size_t>(std::clamp<std::uint64_t>((largest + 0xFFFF) & ~0xFFFFull, 0x10000, kBlock))),
          data(new char[size * kBlocks]) {}
    const std::size_t size;
    const std::unique_ptr<char[]> data; // (not cleared)
};

// Files read one after another by a thread of its own, in blocks, and summed up there.
class Reader {
public:
    struct Block {
        char* data = nullptr;
        std::size_t file = 0, size = 0;
        bool first = false, last = false; // of its file
        std::uint64_t sum = 0;            // with the last
        Error error = Error::none;        // set: nothing comes after it
    };
    // copies: the new files are read, not the sources.
    Reader(const std::vector<File>& files, const Buffers& buffers, bool copies, const Hooks& hooks)
        : files_(files), size_(buffers.size), copies_(copies), hooks_(hooks) {
        for (std::size_t i = 0; i < kBlocks; ++i) blocks_[i].data = buffers.data.get() + i * size_;
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) != 0) return;
        (void)pthread_attr_setstacksize(&attributes, 1u << 20);
        threaded_ = pthread_create(&thread_, &attributes, [](void* self) -> void* {
            static_cast<Reader*>(self)->Run();
            return nullptr;
        }, this) == 0;
        pthread_attr_destroy(&attributes);
    }
    ~Reader() {
        if (!threaded_) return;
        {
            const std::lock_guard lock(lock_);
            quit_ = true;
        }
        changed_.notify_all();
        pthread_join(thread_, nullptr);
    }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    // The next block, until the one after it is asked for; null: that was all.
    const Block* Next() {
        if (!threaded_) return Fill(blocks_[0]) ? &blocks_[0] : nullptr;
        std::unique_lock lock(lock_);
        if (std::exchange(lent_, false)) ++used_;
        changed_.notify_all();
        changed_.wait(lock, [this] { return filled_ > used_ || ended_; });
        if (filled_ == used_) return nullptr;
        lent_ = true;
        return &blocks_[used_ % kBlocks];
    }

private:
    void Run() {
        if (hooks_.on_thread) hooks_.on_thread();
        for (bool more = true; more;) {
            {
                std::unique_lock lock(lock_);
                changed_.wait(lock, [this] { return filled_ - used_ < kBlocks || quit_; });
                if (quit_) return;
            }
            more = Fill(blocks_[filled_ % kBlocks]);
            const std::lock_guard lock(lock_);
            if (more) ++filled_;
            else ended_ = true;
            changed_.notify_all();
        }
    }
    bool Fill(Block& block) {
        if (file_ == files_.size()) return false;
        const File& file = files_[file_];
        block = {block.data, file_, static_cast<std::size_t>(std::min<std::uint64_t>(size_, file.size - at_)), at_ == 0};
        if (block.first) {
            struct stat info {};
            open_.emplace(::open((copies_ ? file.to : file.from).c_str(), O_RDONLY | O_NOFOLLOW));
            sum_ = {};
            if (!*open_ || ::fstat(open_->get(), &info) != 0) block.error = Error::read;
            else if (static_cast<std::uint64_t>(info.st_size) != file.size || (!copies_ && Time(info) != file.time))
                block.error = copies_ ? Error::different : Error::changed;
        }
        if (block.error == Error::none && !Disk::ReadAt(open_->get(), block.data, block.size, at_)) block.error = Error::read;
        if (block.error != Error::none) {
            file_ = files_.size();
            return true;
        }
        sum_.Add(block.data, block.size);
        at_ += block.size;
        block.last = at_ == file.size;
        if (!block.last) return true;
        block.sum = sum_.Value();
        open_.reset();
        at_ = 0;
        ++file_;
        return true;
    }

    const std::vector<File>& files_;
    const std::size_t size_;
    const bool copies_;
    const Hooks& hooks_;
    std::array<Block, kBlocks> blocks_;
    std::size_t file_ = 0; // where it is: the reading thread's
    std::uint64_t at_ = 0;
    std::optional<Disk::Handle> open_;
    Sum sum_;
    pthread_t thread_{};
    bool threaded_ = false;
    std::mutex lock_; // the rest
    std::condition_variable changed_;
    std::size_t filled_ = 0, used_ = 0;
    bool lent_ = false, ended_ = false, quit_ = false;
};

inline Error WriteError() { return errno == ENOSPC || errno == EDQUOT ? Error::no_space : Error::write; }
} // namespace detail

// ---- what a stopped move left ----

// At one name. True: something was deleted.
inline bool Tidy(const std::string& path) {
    bool removed = false;
    struct stat info {};
    if (Taken(path + kPart)) removed = detail::Remove(path + kPart);
    if (Taken(path + kOld)) {
        if (::stat(path.c_str(), &info) == 0) removed = detail::Discard(path) || removed;
        else if (Disk::NotThere(path) && std::rename((path + kOld).c_str(), path.c_str()) == 0) (void)Disk::SyncFolder(detail::Parent(path));
    }
    if (::stat((path + Disk::kReady).c_str(), &info) == 0 && S_ISREG(info.st_mode)) removed = Disk::FinishReplace(path + Disk::kReady) || removed;
    return removed;
}
// In a folder things are moved into or out of: the games', mods-shared/ (and mods/<title>/ for cheat files). Mods:
// ModTemp::CleanAll. Not while a move is under way. How many were deleted.
inline std::size_t Sweep(const std::string& folder) {
    std::vector<std::string> names;
    std::set<std::string> left;
    (void)detail::Names(folder, names);
    for (const std::string& name : names)
        for (const std::string_view ending : {std::string_view{kPart}, std::string_view{kOld}, std::string_view{Disk::kReady}})
            if (name.size() > ending.size() && name.ends_with(ending)) left.insert(name.substr(0, name.size() - ending.size()));
    return static_cast<std::size_t>(std::count_if(left.begin(), left.end(), [&](const std::string& name) { return Tidy(folder + "/" + name); }));
}

// ---- moving ----

struct Measured {
    std::uint64_t files = 0, bytes = 0; // with the shared files the target has not
    Error error = Error::none;          // read, shared_missing: it cannot be moved
};
inline Measured Measure(const Item& item) {
    Measured out;
    try {
        detail::Contents contents;
        out.error = detail::Look(item, contents);
        const auto add = [&out](std::uint64_t size) { ++out.files, out.bytes += size; };
        for (const auto& found : contents.found)
            if (!found.folder) add(found.size);
        for (const auto& file : contents.shared) add(file.size);
    } catch (const std::exception&) {
        out.error = Error::read;
    }
    return out;
}

namespace detail {
class Mover {
public:
    Mover(const Item& item, const Hooks& hooks) : item_(item), hooks_(hooks), part_(item.to + kPart) {}
    ~Mover() {
        try {
            CleanUp();
        } catch (const std::exception&) { // (no memory: at the next start)
        }
    }
    Mover(const Mover&) = delete;
    Mover& operator=(const Mover&) = delete;

    Error Run() {
        try {
            return Work();
        } catch (const std::exception&) {
            return placed_ ? Error::left : Error::write;
        }
    }

private:
    bool InJob() const { return item_.Mod() && item_.tree; } // made in a job folder, not beside its place
    std::unique_lock<std::mutex> Lock() const {
        return item_.Mod() ? std::unique_lock(ModTemp::TreeLock()) : std::unique_lock<std::mutex>();
    }

    Error Work() {
        for (const std::string* path : {&item_.from, &item_.to})
            for (const std::string_view ending : {"/", kPart, kOld, Disk::kReady}) // (the last three are deleted by Tidy)
                if (path->empty() || path->ends_with(ending)) return Error::name;
        if (item_.from_mods.empty() == item_.Mod()) return Error::name;
        if (InJob() && (!item_.to.starts_with(item_.to_mods + "/") || item_.to.find("/../") != std::string::npos)) return Error::name;
        if (Within(item_.to, item_.from) || Within(item_.from, item_.to)) return Error::same;
        if (!InJob()) (void)Tidy(item_.to);
        if (const Error error = Free(); error != Error::none) return error;
        if (const Error error = Look(item_, contents_); error != Error::none) return error;
        if (hooks_.Stop()) return Error::cancelled;
        // On the same drive a new name is enough. (Not over another mod: its journal would take the only one for a copy.)
        struct stat from {}, to {};
        if (!hooks_.always_copy && contents_.shared.empty() && !(InJob() && Taken(item_.to)) && ::stat(item_.from.c_str(), &from) == 0 &&
            ::stat(Nearest(item_.to).c_str(), &to) == 0 && from.st_dev == to.st_dev)
            if (const std::optional<Error> done = Rename()) return *done;
        if (const Error error = Prepare(); error != Error::none) return error;
        const Buffers buffers(largest_);
        bool lost = false; // the helper that wrote it: all once more, by the app itself
        Error copied = Copy(buffers, hooks_.writers, &lost);
        if (copied == Error::write && lost && !hooks_.Stop()) copied = Copy(buffers, nullptr, &lost);
        if (copied != Error::none) return copied;
        hooks_.Step("written");
        if (const Error error = Compare(buffers); error != Error::none) return error;
        hooks_.Step("compared");
        if (const Error error = Unchanged(); error != Error::none) return error;
        if (hooks_.Stop()) return Error::cancelled;
        if (const Error error = InJob() ? PlaceMod() : Place(); error != Error::none) return error;
        hooks_.Step("settled");
        return settled_ ? RemoveSource() : Error::left;
    }

    // Whether it may have its place.
    Error Free() const {
        if (!Taken(item_.to)) return Error::none;
        struct stat info {};
        const bool alike = ::stat(item_.to.c_str(), &info) == 0 && (item_.tree ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode));
        return item_.overwrite && alike ? Error::none : Error::taken;
    }

    // Nothing: the two are not on one drive after all.
    std::optional<Error> Rename() {
        const auto lock = Lock();
        if (const Error error = Free(); error != Error::none) return error;
        if (!SharedThere()) return Error::changed;
        if (!MakeFolders(Parent(item_.to), made_)) return Error::write;
        if (!Swap(item_.from)) return errno == EXDEV ? std::nullopt : std::optional(WriteError());
        (void)Disk::SyncFolder(Parent(item_.to));
        (void)Disk::SyncFolder(Parent(item_.from));
        if (Taken(item_.to + kOld)) (void)Discard(item_.to);
        RemoveTitle();
        return Error::none;
    }
    // A game's folder in mods/, when that was its last mod.
    void RemoveTitle() const {
        if (const std::string title = Parent(item_.from); InJob() && title != item_.from_mods) (void)::rmdir(title.c_str());
    }
    // `from` to its place; what is there is beside it then. False, with errno: all is as it was.
    bool Swap(const std::string& from) {
        const std::string old = item_.to + kOld;
        const bool there = Taken(item_.to);
        if (there) {
            if (std::rename(item_.to.c_str(), old.c_str()) != 0) return false;
            (void)Disk::SyncFolder(Parent(item_.to));
            hooks_.Step("aside");
        }
        if (std::rename(from.c_str(), item_.to.c_str()) != 0) {
            const int error = errno;
            if (there) (void)std::rename(old.c_str(), item_.to.c_str()); // (else Sweep does it)
            errno = error;
            return false;
        }
        placed_ = true;
        hooks_.Step("moved");
        return true;
    }

    // The folders, and the list of what goes where.
    Error Prepare() {
        if (!NameOk(item_.to) || !NameOk(part_)) return Error::name;
        for (const Found& found : contents_.found)
            if (!NameOk(found.path)) return Error::name;
        std::uint64_t room = 0;
        const auto count = [&](std::uint64_t size) {
            largest_ = std::max(largest_, size);
            total_ += size;
            room += (size / kCluster + 1) * kCluster;
        };
        for (const Found& found : contents_.found) count(found.size);
        for (const File& file : contents_.shared) count(file.size);
        if (!Disk::RoomFor(Nearest(item_.to), room)) return Error::no_space;

        if (!MakeFolders(InJob() ? item_.to_mods : Parent(item_.to), made_)) return WriteError();
        std::string place = part_;
        if (InJob()) {
            job_ = NewJob(item_.to_mods);
            if (job_.empty()) return WriteError();
            unpacked_ = job_ + "/unpacked";
            place = unpacked_ + "/0";
            for (const std::string& folder : {unpacked_, job_ + "/shared"})
                if (::mkdir(folder.c_str(), 0777) != 0) return WriteError();
        } else {
            part_made_ = true;
            if (!Remove(part_)) return Error::write;
        }
        if (item_.tree && ::mkdir(place.c_str(), 0777) != 0) return WriteError();
        if (item_.tree) folders_.push_back(place);
        // (There already, in a new folder: two names that only differ in capitals.)
        for (const Found& found : contents_.found) {
            if (!found.folder) {
                files_.push_back({item_.from + found.path, place + found.path, found.size, found.time});
                continue;
            }
            folders_.push_back(place + found.path);
            if (::mkdir(folders_.back().c_str(), 0777) != 0) return errno == EEXIST ? Error::name : WriteError();
        }
        for (const File& file : contents_.shared) files_.push_back({file.from, job_ + "/shared/" + file.to, file.size, file.time});
        return Error::none;
    }

    void Progress(bool comparing, std::uint64_t done) const {
        if (hooks_.progress) hooks_.progress(comparing, done, total_);
    }
    Error Copy(const Buffers& buffers, Disk::Writers* writers, bool* lost) {
        const bool again = *lost; // (its files are there, and are made anew)
        std::vector<std::pair<std::unique_ptr<Disk::BlockWriter>, std::size_t>> batch; // written, not known to be on the disk
        std::uint64_t waiting = 0, done = 0;
        const auto failed = [&](const Disk::BlockWriter& file) {
            const Error error = WriteError();
            *lost = file.lost();
            return *lost ? Error::write : error;
        };
        const auto flush = [&] {
            for (const auto& [file, index] : batch)
                if (!file->Shut()) return failed(*file);
            for (const auto& [file, index] : batch) {
                if (!file->Close()) return failed(*file);
                const std::int64_t made = files_[index].time;
                const timespec time{static_cast<time_t>(made / 1'000'000'000), static_cast<long>(made % 1'000'000'000)};
                const timespec times[2] = {time, time};
                (void)::utimensat(AT_FDCWD, files_[index].to.c_str(), times, 0);
            }
            batch.clear();
            waiting = 0;
            return Error::none;
        };
        sums_.assign(files_.size(), 0);
        Reader reader(files_, buffers, false, hooks_);
        while (const Reader::Block* block = reader.Next()) {
            if (hooks_.Stop()) return Error::cancelled;
            if (block->error != Error::none) return block->error;
            const File& file = files_[block->file];
            errno = 0;
            if (block->first) {
                if (!again && Taken(file.to)) return Error::name; // (two names that only differ in capitals)
                batch.emplace_back(std::make_unique<Disk::BlockWriter>(file.to, writers), block->file);
                if (!*batch.back().first) return WriteError();
            }
            Disk::BlockWriter& out = *batch.back().first;
            if (!out.Write(block->data, block->size)) return failed(out);
            waiting += block->size;
            Progress(false, done += block->size);
            if (!block->last) continue;
            hooks_.Step("file");
            sums_[block->file] = block->sum;
            if (batch.size() >= kBatch || waiting >= kBatchBytes)
                if (const Error error = flush(); error != Error::none) return error;
        }
        if (const Error error = flush(); error != Error::none) return error;
        for (const std::string& folder : folders_) settled_ = Disk::FolderSettled(folder) && settled_;
        return Error::none;
    }
    // (What was just written may come from memory, not from the disk: of a large file the system keeps only the end.)
    Error Compare(const Buffers& buffers) {
        std::uint64_t done = 0;
        Reader reader(files_, buffers, true, hooks_);
        while (const Reader::Block* block = reader.Next()) {
            if (hooks_.Stop()) return Error::cancelled;
            if (block->error != Error::none) return block->error == Error::read ? Error::write : block->error;
            Progress(true, done += block->size);
            if (block->last && block->sum != sums_[block->file]) return Error::different;
        }
        return Error::none;
    }
    Error Unchanged() const {
        std::vector<Found> now;
        if (Found self; item_.tree ? !Walk(item_.from, "", false, now, nullptr) : !Describe(item_.from, self)) return Error::read;
        else if (!item_.tree) now.push_back(self);
        if (now != contents_.found) return Error::changed;
        for (const File& file : contents_.shared)
            if (Found self; !Describe(file.from, self) || self.size != file.size || self.time != file.time) return Error::changed;
        return Error::none;
    }

    // The new name, and `file`, on the disk.
    void Settle(const std::string& file) {
        if (!file.empty()) {
            const Disk::Handle opened(::open(file.c_str(), O_RDONLY));
            settled_ = opened && ::fsync(opened.get()) == 0 && settled_;
        }
        settled_ = Disk::FolderSettled(Parent(item_.to)) && settled_;
        for (const std::string& folder : made_) settled_ = Disk::FolderSettled(Parent(folder)) && settled_;
    }
    std::string AnyFile() const { // of the item, at its place
        for (const Found& found : contents_.found)
            if (!found.folder) return item_.to + found.path;
        return {};
    }

    Error Place() {
        const auto lock = Lock();
        if (const Error error = Free(); error != Error::none) return error;
        if (item_.tree) {
            if (!Swap(part_)) return WriteError();
        } else if (Taken(item_.to)) {
            if (!Disk::Replace(part_, item_.to)) return WriteError();
        } else if (std::rename(part_.c_str(), item_.to.c_str()) != 0) {
            return WriteError();
        }
        if (!item_.tree) hooks_.Step("moved");
        placed_ = true;
        Settle(AnyFile());
        if (item_.tree && Taken(item_.to + kOld)) (void)Discard(item_.to);
        return Error::none;
    }

    bool SharedThere() const {
        return std::all_of(contents_.named.begin(), contents_.named.end(), [this](const std::string& name) {
            Found found;
            return Describe(Packed::SharedFolder(item_.to_mods) + "/" + name, found) && !found.folder;
        });
    }
    // The shared files that were copied. added: those that were not there before.
    bool PlaceShared(std::vector<std::string>& added) {
        const std::string folder = Packed::SharedFolder(item_.to_mods);
        if (contents_.shared.empty()) return SharedThere();
        if (!MakeFolders(folder, made_)) return false;
        for (const File& file : contents_.shared) {
            const std::string made = job_ + "/shared/" + file.to, path = folder + "/" + file.to;
            const bool there = Taken(path); // (half of one, or made with another level: this one is known to be whole)
            if (there ? !Disk::Replace(made, path) : std::rename(made.c_str(), path.c_str()) != 0) return false;
            if (!there) added.push_back(path);
        }
        settled_ = Disk::FolderSettled(folder) && settled_;
        hooks_.Step("shared");
        return SharedThere();
    }
    Error PlaceMod() {
        const auto lock = Lock();
        if (const Error error = Free(); error != Error::none) return error;
        std::vector<std::string> added;
        const std::string made = unpacked_ + "/0", aside = unpacked_ + "/old-0", journal = unpacked_ + "/" + ModTemp::kJournal;
        const bool there = Taken(item_.to);
        const auto failed = [&] {
            const Error error = WriteError();
            if (ModTemp::Undo(unpacked_))
                for (const std::string& path : added) (void)::unlink(path.c_str());
            return error;
        };
        errno = 0;
        if (!PlaceShared(added) || !MakeFolders(Parent(item_.to), made_) || !ModTemp::Note(unpacked_, there ? "old-0" : "", item_.to, "0"))
            return failed();
        (void)Disk::SyncFolder(unpacked_);
        hooks_.Step("noted");
        if (there && std::rename(item_.to.c_str(), aside.c_str()) != 0) return failed();
        hooks_.Step("aside");
        if (std::rename(made.c_str(), item_.to.c_str()) != 0) return failed();
        hooks_.Step("moved");
        Settle(AnyFile());
        settled_ = Disk::FolderSettled(unpacked_) && settled_;
        // Emptied and brought to the disk, then deleted: a journal that came back would take the mod out again, and by
        // then the source is gone.
        {
            const Disk::Handle note(::open(journal.c_str(), O_WRONLY));
            if (!note || ::ftruncate(note.get(), 0) != 0) return failed();
            placed_ = true;
            settled_ = ::fsync(note.get()) == 0 && settled_;
        }
        (void)ModTemp::Commit(unpacked_);
        return Error::none;
    }

    // It is whole at its new place, and on the disk. A folder leaves its name at once and is deleted after that.
    Error RemoveSource() {
        if (!item_.tree) return ::unlink(item_.from.c_str()) == 0 ? Error::none : Error::left;
        if (!InJob()) {
            const std::string gone = item_.from + kPart;
            if (!Remove(gone) || std::rename(item_.from.c_str(), gone.c_str()) != 0) return Error::left;
            hooks_.Step("gone");
            (void)Remove(gone);
            return Error::none;
        }
        const std::string job = NewJob(item_.from_mods);
        if (job.empty()) return Error::left;
        bool gone = false;
        {
            const auto lock = Lock();
            gone = std::rename(item_.from.c_str(), (job + "/moved").c_str()) == 0;
            if (gone) RemoveTitle();
        }
        hooks_.Step("gone");
        ModTemp::EndJob(job);
        return gone ? Error::none : Error::left;
    }

    std::string NewJob(const std::string& mods) {
        const std::string jobs = ModTemp::Root(mods);
        const bool there = Taken(jobs);
        std::string job = ModTemp::NewJob(mods);
        if (!there) jobs_made_.push_back(jobs);
        return job;
    }
    void CleanUp() {
        ModTemp::EndJob(job_); // (with the mod that was there, when another took its place)
        for (const std::string& jobs : jobs_made_) (void)::rmdir(jobs.c_str());
        if (placed_) return;
        if (part_made_) (void)Remove(part_);
        const auto lock = Lock();
        for (auto folder = made_.rbegin(); folder != made_.rend(); ++folder) (void)::rmdir(folder->c_str()); // when empty
    }

    const Item item_;
    const Hooks& hooks_;
    const std::string part_;
    Contents contents_;
    std::vector<std::string> made_;    // folders that were not there, on the way to its place
    std::vector<std::string> folders_; // its own
    std::vector<File> files_;
    std::vector<std::uint64_t> sums_;
    std::uint64_t largest_ = 0, total_ = 0;
    std::string job_, unpacked_;
    std::vector<std::string> jobs_made_;
    bool part_made_ = false;
    bool placed_ = false;    // from here on what is at `to` stays
    bool settled_ = true; // the drive has said of everything that it is on the disk
};
} // namespace detail

// Not for two items at once that have to do with the same places. Error::none: it is at `to` and no more at `from`; any
// other but Error::left: the source is as it was, and so is what was at `to` (after Sweep, if the drive was gone).
inline Error Move(const Item& item, const Hooks& hooks = {}) {
    try {
        return detail::Mover(item, hooks).Run();
    } catch (const std::exception&) {
        return Error::write; // (no memory to begin)
    }
}

} // namespace Eden::DriveMove
