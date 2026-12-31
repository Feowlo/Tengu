// SPDX-License-Identifier: GPL-3.0-or-later
// A game and its updates as one .nup file in which equal files lie once. Every update in it holds its whole tree, as it is
// in its own file, and stays playable (nup_container.h JoinedMark, HoldsVersions); one can be taken out again (Remove).
//
// Write takes the content from a reader (nup_join_job.h: the opened originals; the check: made-up files) and goes from
// that straight into <name>.nup.join.part, without a copy on the way. The originals are only read. Whatever ends it
// leaves nothing but that part, which is deleted here, or at the next start (leftovers.h).
//
// What gets smaller is compressed: up to kFrame in one zstd frame, larger in frames of that size with a seek table at the
// end (zstd's seekable format, as packed_file.h has it). The reader then decodes only the frames a read touches, for a
// member of any size, and nothing decoded goes to the console's storage (nup_container.h JoinedFrame).
#pragma once
#include <pthread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <zstd.h>
#ifdef EDEN_JOIN_OPENSSL // (several times as fast: it uses the processor's own instructions)
#include <openssl/evp.h>
#endif

#include "nup_slim.h"

namespace Eden::NupJoin {

using Disk::Handle;
using Disk::ReadAt;
using NupSlim::Error;
using NupSlim::Extent;
using NupSlim::kNone;
using NupSlim::kStep;
using Digest = std::array<std::uint8_t, 32>;

inline constexpr std::string_view kPart = ".join.part"; // <name>.nup.join.part
inline constexpr char kMark[8] = "joined1";             // nup_container.h JoinedMark
inline constexpr std::size_t kFrame = 256u << 10;       // nup_container.h JoinedFrame
inline constexpr std::uint64_t kWhole = 16u << 20;      // a file up to this is held in memory whole, a larger one in pieces of it
inline constexpr std::uint64_t kBatch = 32u << 20;      // of such files, or of a larger one, handed on at a time
inline constexpr std::size_t kPiece = 2u << 20;         // read by one reader at a time (Game::beside)
inline constexpr std::size_t kAhead = 2;                // so many of these wait between one step and the next
inline constexpr int kLevel = 4;                        // (9: 0.4 % smaller, half as fast; mods_pack.h kLevel)
// Compressed when it is smaller by a 32nd at least: less is not worth the decoding.
constexpr bool Worth(std::uint64_t packed, std::uint64_t size) { return packed + size / 32 < size; }

struct Item {
    std::string name;
    std::uint64_t size = 0;
};
struct Tree {
    std::string name;
    std::vector<Tree> folders;
    std::vector<std::uint32_t> files; // in Game::items
    bool Empty() const { return folders.empty() && files.empty(); }
};
struct Part {
    std::uint8_t kind = 0; // 0: the base game, 1: an update
    std::uint64_t title = 0;
    std::uint32_t version = 0;
    Tree exefs, romfs;                // an update's: all of it
    std::vector<std::uint32_t> notes; // files beside those two, for later (nup_join_job.h: the base's layout)
    std::vector<std::uint8_t> meta;
};
struct Game {
    std::vector<Part> parts; // the base first
    std::vector<Item> items; // of all parts, in the order they are to lie in the file
    // Reads all `size` bytes at `offset` of an item, or says false. Asked from one thread at a time, not the caller's.
    using Read = std::function<bool(std::uint32_t item, void* to, std::size_t size, std::uint64_t offset)>;
    Read read;
    // More readers of the same, each with files and keys of its own: they are asked at the same time as `read`, each
    // again from one thread at a time. (Two threads in one reader would get wrong bytes: it decrypts in place.)
    struct Reader {
        Read read;
        std::function<bool(void* to, std::size_t size, std::uint64_t offset)> whole; // the base's program file, where there is one
    };
    std::vector<Reader> beside;
    std::uint64_t Bytes() const {
        std::uint64_t all = 0;
        for (const Item& item : items) all += item.size;
        return all;
    }
};
// The files of a tree in the order that stays the same when the file is written anew: folders first, each to its end.
inline void Walk(const Tree& tree, const std::function<void(std::uint32_t)>& each) {
    for (const Tree& folder : tree.folders) Walk(folder, each);
    for (const std::uint32_t file : tree.files) each(file);
}
struct Watcher {
    std::function<bool()> stop;                                 // true: end it
    std::function<void(std::uint64_t, std::uint64_t)> progress; // bytes done, of; from any thread, as `stop` is asked
    std::function<void()> on_thread;                            // first thing on each further thread: its priority
    std::function<void(const char*)> step;                      // for the tests: what has just been done
    unsigned threads = 6;
    bool Stop() const { return stop && stop(); }
    void Step(const char* name) const { if (step) step(name); }
};
// Where an item's content lies in the file.
struct Stored {
    std::uint64_t size = 0, offset = 0, stored = 0;
    Digest sha{};
    std::uint8_t codec = 0;
};

class Sha {
public:
#ifdef EDEN_JOIN_OPENSSL
    Sha() : hash_(EVP_MD_CTX_new(), &EVP_MD_CTX_free) { EVP_DigestInit_ex(hash_.get(), EVP_sha256(), nullptr); }
    void Add(const void* data, std::size_t size) { EVP_DigestUpdate(hash_.get(), data, size); }
    Digest Finish() {
        Digest out{};
        EVP_DigestFinal_ex(hash_.get(), out.data(), nullptr);
        return out;
    }

private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash_;
#else
    Sha() { self_update_sha256_start(&hash_); }
    void Add(const void* data, std::size_t size) { self_update_sha256_add(&hash_, data, size); }
    Digest Finish() {
        Digest out{};
        self_update_sha256_finish(&hash_, out.data());
        return out;
    }

private:
    self_update_sha256 hash_;
#endif
};
inline Digest DigestOf(const void* data, std::size_t size) {
    Sha sha;
    sha.Add(data, size);
    return sha.Finish();
}

// One record of a package's metadata (nup_container.cpp MetaType).
inline void AddMeta(std::vector<std::uint8_t>& meta, std::uint16_t type, const void* data, std::size_t size) {
    if (size == 0) return;
    const std::uint16_t head[2]{type, 0};
    const std::uint32_t length = static_cast<std::uint32_t>(size);
    const auto put = [&](const void* from, std::size_t bytes) {
        const auto* at = static_cast<const std::uint8_t*>(from);
        meta.insert(meta.end(), at, at + bytes);
    };
    put(head, sizeof(head));
    put(&length, sizeof(length));
    put(data, size);
}

// A zstd encoder for each thread.
class Packer {
public:
    explicit Packer(unsigned threads) {
        for (unsigned i = 0; i < std::max(threads, 1u); ++i) {
            contexts_.emplace_back(ZSTD_createCCtx(), &ZSTD_freeCCtx);
            if (!contexts_.back()) continue;
            ZSTD_CCtx_setParameter(contexts_.back().get(), ZSTD_c_compressionLevel, kLevel);
            ZSTD_CCtx_setParameter(contexts_.back().get(), ZSTD_c_checksumFlag, 1); // (damaged data is an error, not wrong bytes)
        }
    }
    // One frame, into Room(size) bytes; its size, 0: it failed.
    static std::size_t Room(std::size_t size) { return ZSTD_compressBound(size); }
    std::size_t Frame(unsigned thread, const char* data, std::size_t size, char* to) {
        ZSTD_CCtx* const context = contexts_[thread].get();
        const std::size_t made = context ? ZSTD_compress2(context, to, Room(size), data, size) : 0;
        return context && !ZSTD_isError(made) ? made : 0;
    }

private:
    std::vector<std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)>> contexts_;
};
using Frames = std::vector<std::pair<std::uint32_t, std::uint32_t>>; // of each: compressed, real
// zstd's seek table: a frame every decoder skips.
inline std::vector<char> SeekTable(const Frames& frames) {
    std::vector<char> out;
    const auto put = [&](std::uint32_t value) {
        const char* from = reinterpret_cast<const char*>(&value);
        out.insert(out.end(), from, from + 4);
    };
    put(0x184D2A5E);
    put(static_cast<std::uint32_t>(frames.size() * 8 + 9));
    for (const auto& [packed, real] : frames) put(packed), put(real);
    put(static_cast<std::uint32_t>(frames.size()));
    out.push_back(0); // no checksums in the table: the frames have theirs
    put(0x8F92EAB1);
    return out;
}

// A table of contents being made. What is named alike and holds the same is one record, folders with all in them too:
// an update's whole tree takes no more than what it changed.
class Table {
public:
    static constexpr std::uint32_t kFile = 0x80000000; // a child that is a file

    std::uint32_t AddFile(const std::string& name, const Stored& stored) {
        const std::uint32_t called = Name(name);
        const auto [at, fresh] = known_files_.try_emplace({called, name.size(), stored.size, stored.sha}, static_cast<std::uint32_t>(files.size()));
        if (fresh) {
            NupSlim::File file{};
            file.name_offset = called;
            file.name_length = static_cast<std::uint32_t>(name.size());
            file.size = stored.size;
            file.sha256 = stored.sha;
            if (stored.size != 0) {
                file.extent_offset = stored.offset;
                file.extent_size = stored.stored;
                file.codec = stored.codec;
            }
            files.push_back(file);
        }
        return at->second | kFile;
    }
    std::uint32_t AddFolder(const std::string& name, const std::vector<std::uint32_t>& inside) {
        const std::uint32_t called = Name(name);
        const auto [at, fresh] = known_folders_.try_emplace({called, name.size(), inside}, static_cast<std::uint32_t>(dirs.size()));
        if (fresh) {
            NupSlim::Dir dir{};
            dir.name_offset = called;
            dir.name_length = static_cast<std::uint32_t>(name.size());
            dir.first_child = static_cast<std::uint32_t>(children.size());
            dir.child_count = static_cast<std::uint32_t>(inside.size());
            dirs.push_back(dir);
            children.insert(children.end(), inside.begin(), inside.end());
        }
        return at->second;
    }
    // The table as it lies in the file.
    std::vector<std::uint8_t> Bytes(const std::vector<NupSlim::Package>& packages) const {
        NupSlim::TocHeader header{};
        header.magic = 0x01434F54;
        header.package_count = static_cast<std::uint32_t>(packages.size());
        header.dir_count = dirs.size();
        header.file_count = files.size();
        header.pool_offset = sizeof(header) + packages.size() * sizeof(NupSlim::Package) + dirs.size() * sizeof(NupSlim::Dir) +
                             files.size() * sizeof(NupSlim::File) + children.size() * 4;
        header.pool_size = pool_.size();
        std::vector<std::uint8_t> out;
        out.reserve(header.pool_offset + pool_.size() + 16);
        const auto put = [&](const void* data, std::size_t size) {
            const auto* from = static_cast<const std::uint8_t*>(data);
            out.insert(out.end(), from, from + size);
        };
        put(&header, sizeof(header));
        put(packages.data(), packages.size() * sizeof(NupSlim::Package));
        put(dirs.data(), dirs.size() * sizeof(NupSlim::Dir));
        put(files.data(), files.size() * sizeof(NupSlim::File));
        for (const std::uint32_t child : children) {
            const std::uint32_t id = child & kFile ? (child & ~kFile) + static_cast<std::uint32_t>(dirs.size()) : child;
            put(&id, sizeof(id));
        }
        put(pool_.data(), pool_.size());
        out.resize((out.size() + 15) & ~std::size_t{15});
        return out;
    }

    std::vector<NupSlim::Dir> dirs;
    std::vector<NupSlim::File> files;
    std::vector<std::uint32_t> children;

private:
    std::uint32_t Name(const std::string& name) {
        const auto [at, fresh] = names_.try_emplace(name, static_cast<std::uint32_t>(pool_.size()));
        if (fresh) pool_ += name;
        return at->second;
    }
    std::string pool_;
    std::unordered_map<std::string, std::uint32_t> names_;
    std::map<std::tuple<std::uint32_t, std::uint64_t, std::uint64_t, Digest>, std::uint32_t> known_files_;
    std::map<std::tuple<std::uint32_t, std::uint64_t, std::vector<std::uint32_t>>, std::uint32_t> known_folders_;
};

// How large a game's table of contents can get at most: the room kept for it before the content is known.
inline std::uint64_t TableBound(const Game& game) {
    std::set<std::string_view> names{"package", "exefs", "romfs"};
    std::uint64_t dirs = game.parts.size(), files = 0, children = game.parts.size() * 2, pool = 0;
    const std::function<void(const Tree&)> walk = [&](const Tree& tree) {
        ++dirs;
        files += tree.files.size();
        children += tree.folders.size() + tree.files.size();
        names.insert(tree.name);
        for (const Tree& folder : tree.folders) walk(folder);
    };
    for (const Part& part : game.parts) {
        walk(part.exefs), walk(part.romfs);
        files += part.notes.size();
        children += part.notes.size();
    }
    for (const Item& item : game.items) names.insert(item.name);
    for (const std::string_view name : names) pool += name.size();
    return (sizeof(NupSlim::TocHeader) + game.parts.size() * sizeof(NupSlim::Package) + dirs * sizeof(NupSlim::Dir) +
            files * sizeof(NupSlim::File) + children * 4 + pool + 15) & ~15ull;
}

// About what the file will take uncompressed, before anything is read: what has another part's name and size is taken for
// the same. (One that differs all the same is written too, and the storage is looked at again as the file grows.)
inline std::uint64_t SizeBound(const Game& game) {
    std::set<std::pair<std::string, std::uint64_t>> known;
    std::uint64_t bytes = sizeof(NupSlim::Superblock) + TableBound(game);
    const auto add = [&](const std::string& at, std::uint32_t index) {
        const Item& item = game.items[index];
        if (known.emplace(at + item.name, item.size).second) bytes += (item.size + 15) & ~15ull;
    };
    const std::function<void(const Tree&, const std::string&)> walk = [&](const Tree& tree, const std::string& at) {
        for (const std::uint32_t file : tree.files) add(at, file);
        for (const Tree& folder : tree.folders) walk(folder, at + folder.name + "/");
    };
    for (const Part& part : game.parts) {
        const std::string own = std::to_string(part.kind) + "." + std::to_string(part.version);
        walk(part.exefs, "exefs " + own + "/");
        walk(part.romfs, "romfs/");
        for (const std::uint32_t file : part.notes) add("notes " + own + "/", file);
        bytes += part.meta.size() + 16;
    }
    return bytes;
}

namespace detail {
inline bool PlainName(const std::string& name) {
    return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos && name.find('\0') == std::string::npos;
}
inline bool PlainNames(const Tree& tree, std::size_t depth = 0) {
    return depth < 100 && std::all_of(tree.folders.begin(), tree.folders.end(), [&](const Tree& folder) {
               return PlainName(folder.name) && PlainNames(folder, depth + 1);
           });
}

// A few threads that stay: Do has them all work together, the one that asks among them.
class Crew {
public:
    // on_thread: first thing on each further one.
    Crew(std::size_t threads, const std::function<void()>& on_thread) : on_thread_(on_thread) {
        pthread_attr_t attributes;
        if (threads < 2 || pthread_attr_init(&attributes) != 0) return;
        (void)pthread_attr_setstacksize(&attributes, 1u << 20);
        for (std::size_t i = 1; i < threads; ++i)
            if (pthread_t thread; pthread_create(&thread, &attributes, [](void* self) -> void* {
                    static_cast<Crew*>(self)->Work();
                    return nullptr;
                }, this) == 0) threads_.push_back(thread);
        pthread_attr_destroy(&attributes);
    }
    ~Crew() {
        {
            const std::lock_guard lock(lock_);
            over_ = true;
        }
        asked_.notify_all();
        for (const pthread_t thread : threads_) pthread_join(thread, nullptr);
    }
    Crew(const Crew&) = delete;
    Crew& operator=(const Crew&) = delete;

    // work(index, thread) for each index; thread: 0 (this one) to the number of them - 1. It throws nothing.
    void Do(std::size_t count, const std::function<void(std::size_t, unsigned)>& work) {
        if (count == 0) return;
        const bool alone = count == 1 || threads_.empty();
        next_ = 0;
        count_ = count;
        work_ = &work;
        if (!alone) {
            {
                const std::lock_guard lock(lock_);
                busy_ = threads_.size();
                ++turn_;
            }
            asked_.notify_all();
        }
        for (std::size_t i; (i = next_++) < count;) work(i, 0);
        if (alone) return;
        std::unique_lock lock(lock_);
        done_.wait(lock, [this] { return busy_ == 0; });
    }

private:
    void Work() {
        if (on_thread_) on_thread_();
        std::unique_lock lock(lock_);
        const unsigned own = ++names_;
        for (std::uint64_t seen = 0;;) {
            asked_.wait(lock, [&] { return over_ || turn_ != seen; });
            if (over_) return;
            seen = turn_;
            lock.unlock();
            for (std::size_t i; (i = next_++) < count_;) (*work_)(i, own);
            lock.lock();
            if (--busy_ == 0) done_.notify_all();
        }
    }
    const std::function<void()> on_thread_;
    std::vector<pthread_t> threads_;
    std::mutex lock_;
    std::condition_variable asked_, done_;
    std::uint64_t turn_ = 0;
    std::size_t busy_ = 0, count_ = 0;
    unsigned names_ = 0;
    bool over_ = false;
    std::atomic<std::size_t> next_{0};
    const std::function<void(std::size_t, unsigned)>* work_ = nullptr;
};
// Large pieces of memory of one size, used again: new ones for each step cost more time than what is done in them, with
// all threads waiting for each other at it.
using Room = std::unique_ptr<char[]>;
class Rooms {
public:
    explicit Rooms(std::size_t size) : size_(size) {}
    Room Take() {
        {
            const std::lock_guard lock(lock_);
            if (!kept_.empty()) {
                Room one = std::move(kept_.back());
                kept_.pop_back();
                return one;
            }
        }
        return Room(new char[size_]);
    }
    void Give(Room one) {
        const std::lock_guard lock(lock_);
        if (one) kept_.push_back(std::move(one));
    }

private:
    const std::size_t size_;
    std::mutex lock_;
    std::vector<Room> kept_;
};

// The superblock and the table are the last to be written, over the room kept at the start.
inline bool Finish(Disk::BlockWriter& out, const std::vector<std::uint8_t>& table, std::uint64_t blob, std::uint64_t size,
                   const std::vector<NupSlim::Package>& packages) {
    NupSlim::Superblock super{};
    std::memcpy(super.magic, "NUP\1", 4);
    super.header_size = sizeof(super);
    super.header_version = 1;
    super.toc_offset = sizeof(super);
    super.toc_size = table.size();
    const Digest digest = DigestOf(table.data(), table.size());
    std::memcpy(super.toc_sha256, digest.data(), digest.size());
    super.blob_offset = blob;
    super.file_size = size;
    super.package_count = static_cast<std::uint32_t>(packages.size());
    Sha identity;
    for (const NupSlim::Package& p : packages) {
        std::uint8_t text[13];
        std::memcpy(text, &p.title_id, 8);
        std::memcpy(text + 8, &p.version, 4);
        text[12] = p.kind;
        identity.Add(text, sizeof(text));
    }
    const Digest uuid = identity.Finish();
    std::memcpy(super.uuid, uuid.data(), sizeof(super.uuid));
    std::memcpy(super.reserved, kMark, sizeof(kMark));
    return sizeof(super) + table.size() <= blob && out.WriteAt(sizeof(super), table.data(), table.size()) &&
           out.WriteAt(0, &super, sizeof(super)) && out.Close();
}

// The growing file: its place, a wait for the disk now and then, and room left on the storage.
class Output {
public:
    Output(const std::string& path, Disk::Writers* helper) : folder_(path.substr(0, path.find_last_of('/'))), out_(path, helper, true) {}
    Error Put(const void* data, std::size_t size) {
        if (!out_ || !out_.Write(data, size)) return Failed();
        at_ += size;
        if (at_ - synced_ < (256u << 20)) return Error::none;
        if (!out_.Sync()) return Failed();
        synced_ = at_;
        return Disk::RoomFor(folder_, 0) ? Error::none : Error::no_space;
    }
    Error Zeros(std::uint64_t size) {
        const std::vector<char> zeros(static_cast<std::size_t>(std::min<std::uint64_t>(size, kStep)));
        while (size > 0) {
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(size, zeros.size()));
            if (const Error error = Put(zeros.data(), now); error != Error::none) return error;
            size -= now;
        }
        return Error::none;
    }
    Error Align() { return Zeros((16 - at_ % 16) % 16); }
    Error Failed() {
        lost = out_.lost();
        return !lost && !Disk::RoomFor(folder_, 0) ? Error::no_space : Error::write;
    }
    std::uint64_t at() const { return at_; }
    Disk::BlockWriter& file() { return out_; }
    bool lost = false; // the helper is gone: made again, it is written here

private:
    const std::string folder_;
    Disk::BlockWriter out_;
    std::uint64_t at_ = 0, synced_ = 0;
};
#define EDEN_JOIN_TRY(what) \
    if (const Error failed_ = (what); failed_ != Error::none) return failed_

// Handed from one thread to the next, in order. Whoever takes waits for more, whoever puts for room.
template <class T> class Line {
public:
    // False: nobody takes it any more.
    bool Put(T one) {
        std::unique_lock lock(lock_);
        moved_.wait(lock, [this] { return closed_ || waiting_.size() < kAhead; });
        if (closed_) return false;
        waiting_.push_back(std::move(one));
        moved_.notify_all();
        return true;
    }
    // Nothing: that was all, or it was closed.
    std::optional<T> Take() {
        std::unique_lock lock(lock_);
        moved_.wait(lock, [this] { return closed_ || ended_ || !waiting_.empty(); });
        if (closed_ || waiting_.empty()) return std::nullopt;
        std::optional<T> one(std::move(waiting_.front()));
        waiting_.pop_front();
        moved_.notify_all();
        return one;
    }
    void End() { Set(ended_); }     // no more comes
    void Close() { Set(closed_); }  // both sides let go
    bool closed() const {
        const std::lock_guard lock(lock_);
        return closed_;
    }

private:
    void Set(bool& what) {
        const std::lock_guard lock(lock_);
        what = true;
        moved_.notify_all();
    }
    mutable std::mutex lock_;
    std::condition_variable moved_;
    std::deque<T> waiting_;
    bool ended_ = false, closed_ = false;
};
// A thread that is waited for at the end, whatever that end is.
class Beside {
public:
    explicit Beside(std::function<void()> work) : work_(std::move(work)) {
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) != 0) return;
        started_ = pthread_attr_setstacksize(&attributes, 2u << 20) == 0 && pthread_create(&thread_, &attributes, [](void* self) -> void* {
                                                                                static_cast<Beside*>(self)->work_();
                                                                                return nullptr;
                                                                            }, this) == 0;
        pthread_attr_destroy(&attributes);
    }
    ~Beside() { Wait(); }
    Beside(const Beside&) = delete;
    Beside& operator=(const Beside&) = delete;
    void Wait() { if (std::exchange(started_, false)) pthread_join(thread_, nullptr); }
    bool started() const { return started_; }

private:
    const std::function<void()> work_;
    pthread_t thread_{};
    bool started_ = false;
};
// The seconds something took, of all its turns together.
class Clock {
public:
    template <class Work> auto operator()(const Work& work) {
        const auto began = std::chrono::steady_clock::now();
        struct End {
            Clock& clock;
            std::chrono::steady_clock::time_point began;
            ~End() { clock.seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); }
        } end{*this, began};
        return work();
    }
    double seconds = 0;
};

// Three steps at the same time: one thread reads, some compress, and the caller's writes; each hands what it did to the
// next in the order of the items, so the file is the same as if it was made one by one.
class Writer {
public:
    Writer(const Game& game, const std::string& path, const Watcher& watch, Disk::Writers* helper)
        : game_(game), watch_(watch), total_(game.Bytes()), readers_(1 + game.beside.size(), {}), packer_(watch.threads),
          packers_(std::max(watch.threads, 1u), watch.on_thread), out_(path, helper) {}
    bool lost() const { return out_.lost; }

    Error Run(std::vector<Stored>* places, std::uint64_t* size) {
        const std::uint64_t blob = sizeof(NupSlim::Superblock) + TableBound(game_);
        EDEN_JOIN_TRY(out_.Zeros(blob));
        watch_.Step("begun");
        places->assign(game_.items.size(), {});
        {
            const auto guarded = [this](Error (Writer::*step)()) {
                Error error = Error::read;
                try {
                    error = (this->*step)();
                } catch (const std::exception&) {
                }
                if (error != Error::none) End(error);
            };
            Beside packing([&] { guarded(&Writer::PackAll); }), reading([&] { guarded(&Writer::ReadAll); });
            Error error = packing.started() && reading.started() ? Error::none : Error::read;
            try {
                if (error == Error::none) error = WriteAll(*places);
            } catch (const std::exception&) {
                error = Error::write;
            }
            if (error != Error::none) End(error);
        } // (both have ended here)
        EDEN_JOIN_TRY(error_);
        std::fprintf(stderr, "[Tengu] one file: reading took %.1f s, compressing %.1f s, writing %.1f s, side by side\n", reading_.seconds,
                     packing_.seconds, writing_.seconds);
        std::vector<NupSlim::Package> packages;
        Table table;
        for (const Part& part : game_.parts) {
            NupSlim::Package package{};
            package.title_id = part.title;
            package.version = part.version;
            package.kind = part.kind;
            package.exefs_dir = part.exefs.Empty() ? kNone : Folder(table, part.exefs, "exefs", *places);
            package.romfs_dir = part.romfs.Empty() ? kNone : Folder(table, part.romfs, "romfs", *places);
            std::vector<std::uint32_t> inside;
            for (const std::uint32_t dir : {package.exefs_dir, package.romfs_dir})
                if (dir != kNone) inside.push_back(dir);
            for (const std::uint32_t file : part.notes) inside.push_back(table.AddFile(game_.items[file].name, (*places)[file]));
            package.root_dir = table.AddFolder("package", inside);
            if (!part.meta.empty()) {
                EDEN_JOIN_TRY(out_.Align());
                package.meta_offset = out_.at();
                package.meta_size = static_cast<std::uint32_t>(part.meta.size());
                EDEN_JOIN_TRY(out_.Put(part.meta.data(), part.meta.size()));
            }
            packages.push_back(package);
        }
        *size = out_.at();
        const std::vector<std::uint8_t> bytes = table.Bytes(packages);
        return Finish(out_.file(), bytes, blob, *size, packages) ? Error::none : out_.Failed();
    }

private:
    using Key = std::pair<std::uint64_t, Digest>; // a content: its size and its sum
    static constexpr std::size_t kFiles = 4096; // in a row
    // (Of each frame zstd wants 64 bytes and a 256th more room than it holds.)
    static constexpr std::size_t kPacked = kBatch + kBatch / 128 + (kFiles + kBatch / kFrame) * 128;
    struct Frame {
        std::size_t from, real, to; // in Load::data, its size, in Load::packed
        std::size_t made = 0;       // 0: it failed
    };
    // What goes from step to step: small files in a row, or a piece of a large one.
    struct Load {
        std::uint32_t first = 0; // the item, or the first of them
        bool large = false;
        Room data;                      // none: a large one that is held already
        std::vector<std::size_t> files; // where each begins there, and the end
        // A large one's:
        std::vector<char> samples;    // with its first piece: frames from all over it
        std::uint64_t at = 0;
        bool last = true;
        std::optional<Digest> before; // its sum, when it was read once already
        // After the second step:
        std::vector<Digest> sums;         // of each small file; the large one's with its last piece
        std::vector<std::uint32_t> owner; // the item that holds the same: itself, or one before it
        Room packed;
        std::vector<Frame> frames;
        std::vector<std::size_t> own; // each small file's first frame, and the end
        bool gains = false;           // (a large one's: it is compressed)
        std::size_t Size(std::size_t file) const { return files[file + 1] - files[file]; }
    };

    void End(Error error) {
        {
            const std::lock_guard lock(lock_);
            if (error_ == Error::none) error_ = error;
        }
        read_.Close();
        packed_.Close();
        summed_.notify_all();
    }
    std::uint32_t Folder(Table& table, const Tree& tree, const std::string& name, const std::vector<Stored>& places) {
        std::vector<std::uint32_t> inside;
        for (const Tree& folder : tree.folders) inside.push_back(Folder(table, folder, folder.name, places));
        for (const std::uint32_t file : tree.files) inside.push_back(table.AddFile(game_.items[file].name, places[file]));
        return table.AddFolder(name, inside);
    }
    void Tell(std::uint64_t done) {
        told_ = std::max(told_, std::min(done, total_));
        if (watch_.progress) watch_.progress(told_, total_);
    }

    // ---- the first step ----

    Error ReadAll() {
        for (std::size_t i = 0; i < game_.items.size();) {
            if (watch_.Stop()) return Error::cancelled;
            if (game_.items[i].size > kWhole) {
                EDEN_JOIN_TRY(ReadLarge(static_cast<std::uint32_t>(i)));
                ++i;
            } else {
                EDEN_JOIN_TRY(ReadSeveral(&i));
            }
            if (read_.closed()) return Error::none; // (whoever closed it said why)
        }
        read_.End();
        return Error::none;
    }
    // Fills each, by all readers together, a long one in parts.
    struct Want {
        std::uint32_t index;
        char* to;
        std::size_t size;
        std::uint64_t at;
    };
    bool Read(const std::vector<Want>& wants) {
        std::vector<Want> parts;
        for (const Want& want : wants)
            for (std::size_t at = 0; at < want.size; at += kPiece)
                parts.push_back({want.index, want.to + at, std::min(kPiece, want.size - at), want.at + at});
        std::atomic<bool> well{true};
        reading_([&] {
            readers_.Do(parts.size(), [&](std::size_t i, unsigned thread) {
                if (!well) return;
                const Want& part = parts[i];
                try {
                    if (watch_.Stop() || !(thread == 0 ? game_.read : game_.beside[thread - 1].read)(part.index, part.to, part.size, part.at)) well = false;
                } catch (const std::exception&) {
                    well = false;
                }
            });
        });
        return well;
    }
    // What it is when that failed.
    Error Unread() const { return watch_.Stop() ? Error::cancelled : Error::read; }
    void HandOn(Load load) {
        if (read_.Put(std::move(load))) ++handed_;
    }
    Error ReadSeveral(std::size_t* next) {
        Load load;
        load.first = static_cast<std::uint32_t>(*next);
        load.files.push_back(0);
        std::vector<Want> wants;
        std::uint64_t held = 0;
        load.data = rooms_.Take();
        for (; *next < game_.items.size() && load.files.size() <= kFiles; ++*next) {
            const std::uint64_t size = game_.items[*next].size;
            if (size > kWhole || held + size > kBatch) break;
            wants.push_back({static_cast<std::uint32_t>(*next), load.data.get() + held, static_cast<std::size_t>(size), 0});
            load.files.push_back(static_cast<std::size_t>(held += size));
        }
        if (!Read(wants)) return Unread();
        Tell(done_ += held);
        HandOn(std::move(load));
        return Error::none;
    }
    // Read once when no file before it has its size, else its content is looked at first.
    Error ReadLarge(std::uint32_t index) {
        const std::uint64_t size = game_.items[index].size;
        const auto pieces = [&](const std::function<bool(Room&, std::size_t, std::uint64_t)>& take) {
            for (std::uint64_t at = 0; at < size;) {
                if (watch_.Stop()) return Error::cancelled;
                Room piece = rooms_.Take();
                const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(kBatch, size - at));
                if (!Read({{index, piece.get(), now, at}})) return Unread();
                if (!take(piece, now, at)) break; // (it was closed)
                rooms_.Give(std::move(piece));    // (if it is still here)
                at += now;
                Tell(done_ + at);
            }
            return Error::none;
        };
        std::optional<Digest> before;
        if (!sizes_.insert(size).second) {
            Sha hash;
            EDEN_JOIN_TRY(pieces([&](Room& piece, std::size_t bytes, std::uint64_t) {
                hash.Add(piece.get(), bytes);
                return true;
            }));
            before = hash.Finish();
            // The sums of all before it are known once the second step has had them.
            std::unique_lock lock(lock_);
            summed_.wait(lock, [this] { return error_ != Error::none || packs_ == handed_; });
            if (error_ != Error::none) return Error::none;
            if (const auto known = known_.find({size, *before}); known != known_.end()) {
                Load load;
                load.first = index;
                load.large = true;
                load.owner = {known->second};
                lock.unlock();
                done_ += size;
                HandOn(std::move(load));
                return Error::none;
            }
        }
        // 32 frames spread evenly over it tell whether it gets smaller.
        const std::uint64_t frames = size / kFrame;
        constexpr std::size_t kSamples = 32;
        std::vector<char> samples(kSamples * kFrame);
        std::vector<Want> wants;
        for (std::size_t i = 0; i < kSamples; ++i) wants.push_back({index, samples.data() + i * kFrame, kFrame, frames * i / kSamples * kFrame});
        if (!Read(wants)) return Unread();
        EDEN_JOIN_TRY(pieces([&](Room& piece, std::size_t bytes, std::uint64_t at) {
            Load load;
            load.first = index;
            load.large = true;
            load.samples = std::exchange(samples, {});
            load.at = at;
            load.last = at + bytes == size;
            load.before = before;
            load.data = std::move(piece);
            load.files = {0, bytes};
            HandOn(std::move(load));
            return !read_.closed();
        }));
        done_ += size;
        return Error::none;
    }

    // ---- the second ----

    Error PackAll() {
        while (std::optional<Load> load = read_.Take()) {
            if (watch_.Stop()) return Error::cancelled;
            EDEN_JOIN_TRY(packing_([&] { return load->large ? PackLarge(*load) : PackSeveral(*load); }));
            {
                const std::lock_guard lock(lock_);
                ++packs_;
            }
            summed_.notify_all();
            if (!packed_.Put(std::move(*load))) return Error::none;
        }
        if (!read_.closed()) packed_.End();
        return Error::none;
    }
    // The item that holds this content already; else this one does from now on.
    std::uint32_t Owner(const Key& content, std::uint32_t index) {
        const std::lock_guard lock(lock_);
        return known_.try_emplace(content, index).first->second;
    }
    // All frames of `load` compressed.
    void Pack(Load& load, const std::function<void(std::size_t)>& beside = {}) {
        if (!load.frames.empty()) load.packed = packed_rooms_.Take();
        std::size_t to = 0;
        for (Frame& frame : load.frames) {
            frame.to = to;
            to += Packer::Room(frame.real);
        }
        const std::size_t more = beside ? 1 : 0;
        packers_.Do(load.frames.size() + more, [&](std::size_t i, unsigned thread) {
            if (i < more) return beside(i);
            Frame& frame = load.frames[i - more];
            frame.made = packer_.Frame(thread, load.data.get() + frame.from, frame.real, load.packed.get() + frame.to);
        });
    }
    static void Cut(Load& load, std::size_t from, std::size_t end) {
        for (; from < end; from += kFrame) load.frames.push_back({from, std::min(kFrame, end - from), 0});
    }
    Error PackSeveral(Load& load) {
        const std::size_t count = load.files.size() - 1;
        load.sums.resize(count);
        packers_.Do(count, [&](std::size_t i, unsigned) { load.sums[i] = DigestOf(load.data.get() + load.files[i], load.Size(i)); });
        // Each new content once, in order; frame by frame, else all wait for the one that has the largest file.
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t index = load.first + static_cast<std::uint32_t>(i);
            load.owner.push_back(load.Size(i) == 0 ? index : Owner({load.Size(i), load.sums[i]}, index));
            load.own.push_back(load.frames.size());
            if (load.owner[i] == index) Cut(load, load.files[i], load.files[i + 1]);
        }
        load.own.push_back(load.frames.size());
        Pack(load);
        return Error::none;
    }
    Error PackLarge(Load& load) {
        if (!load.data) return Error::none; // (held already)
        if (load.at == 0) {
            sum_ = Sha();
            std::atomic<std::uint64_t> packed{0};
            const std::size_t room = Packer::Room(kFrame), count = load.samples.size() / kFrame;
            std::vector<char> out(room * std::max(watch_.threads, 1u));
            packers_.Do(count, [&](std::size_t i, unsigned thread) {
                const std::size_t made = packer_.Frame(thread, load.samples.data() + i * kFrame, kFrame, out.data() + thread * room);
                packed += made == 0 ? kFrame : made;
            });
            gains_ = Worth(packed, load.samples.size());
            load.samples = {};
        }
        load.gains = gains_;
        if (gains_) Cut(load, 0, load.files.back());
        // (Its sum beside the frames: one thread's work, as it goes in order.)
        Pack(load, [&](std::size_t) { sum_.Add(load.data.get(), load.files.back()); });
        if (!load.last) return Error::none;
        load.sums = {sum_.Finish()};
        if (load.before && *load.before != load.sums.front()) return Error::read; // (it does not read the same twice)
        (void)Owner({game_.items[load.first].size, load.sums.front()}, load.first);
        return Error::none;
    }

    // ---- the third ----

    Error WriteAll(std::vector<Stored>& places) {
        while (std::optional<Load> load = packed_.Take()) {
            if (watch_.Stop()) return Error::cancelled;
            EDEN_JOIN_TRY(writing_([&] { return load->large ? PutLarge(*load, places) : PutSeveral(*load, places); }));
            rooms_.Give(std::move(load->data));
            packed_rooms_.Give(std::move(load->packed));
            if (!load->large || load->last) watch_.Step("copied");
        }
        return Error::none;
    }
    Error PutSeveral(const Load& load, std::vector<Stored>& places) {
        for (std::size_t i = 0; i + 1 < load.files.size(); ++i) {
            Stored& place = places[load.first + i];
            const std::size_t size = load.Size(i), first = load.own[i], end = load.own[i + 1];
            if (size == 0) {
                place.sha = load.sums[i];
                continue;
            }
            if (load.owner[i] != load.first + i) {
                place = places[load.owner[i]];
                continue;
            }
            std::vector<char> tail;
            std::uint64_t packed = 0;
            bool failed = false;
            for (std::size_t k = first; k < end; ++k) {
                failed = failed || load.frames[k].made == 0;
                packed += load.frames[k].made;
            }
            if (end - first > 1) {
                tail = SeekTable(Table_(load.frames.begin() + static_cast<std::ptrdiff_t>(first), load.frames.begin() + static_cast<std::ptrdiff_t>(end)));
                packed += tail.size();
            }
            const bool smaller = !failed && Worth(packed, size);
            EDEN_JOIN_TRY(out_.Align());
            place = {size, out_.at(), smaller ? packed : size, load.sums[i], static_cast<std::uint8_t>(smaller ? 1 : 0)};
            if (!smaller) {
                EDEN_JOIN_TRY(out_.Put(load.data.get() + load.files[i], size));
                continue;
            }
            for (std::size_t k = first; k < end; ++k) EDEN_JOIN_TRY(out_.Put(load.packed.get() + load.frames[k].to, load.frames[k].made));
            EDEN_JOIN_TRY(out_.Put(tail.data(), tail.size()));
        }
        return Error::none;
    }
    static Frames Table_(std::vector<Frame>::const_iterator from, std::vector<Frame>::const_iterator end) {
        Frames frames;
        for (; from != end; ++from) frames.emplace_back(static_cast<std::uint32_t>(from->made), static_cast<std::uint32_t>(from->real));
        return frames;
    }
    Error PutLarge(const Load& load, std::vector<Stored>& places) {
        Stored& place = places[load.first];
        if (!load.data) {
            place = places[load.owner.front()];
            return Error::none;
        }
        if (load.at == 0) {
            EDEN_JOIN_TRY(out_.Align());
            const std::uint64_t size = game_.items[load.first].size;
            place = {size, out_.at(), size, {}, 0};
            frames_.clear();
        }
        if (!load.gains) EDEN_JOIN_TRY(out_.Put(load.data.get(), load.files.back()));
        for (const Frame& frame : load.frames) {
            if (frame.made == 0) return Error::write;
            EDEN_JOIN_TRY(out_.Put(load.packed.get() + frame.to, frame.made));
        }
        const Frames now = Table_(load.frames.begin(), load.frames.end());
        frames_.insert(frames_.end(), now.begin(), now.end());
        if (!load.last) return Error::none;
        place.sha = load.sums.front();
        if (load.gains) {
            const std::vector<char> tail = SeekTable(frames_);
            EDEN_JOIN_TRY(out_.Put(tail.data(), tail.size()));
            place.codec = 1;
            place.stored = out_.at() - place.offset;
        }
        return Error::none;
    }

    const Game& game_;
    const Watcher& watch_;
    const std::uint64_t total_;
    Line<Load> read_, packed_;
    Rooms rooms_{kBatch}, packed_rooms_{kPacked};
    std::mutex lock_; // error_, known_, packs_
    std::condition_variable summed_;
    Error error_ = Error::none; // the first there was
    std::map<Key, std::uint32_t> known_; // -> the item that holds it
    std::uint64_t packs_ = 0;
    // The first step's own:
    std::uint64_t handed_ = 0, done_ = 0, told_ = 0;
    std::set<std::uint64_t> sizes_; // of the large files so far
    Crew readers_;
    Clock reading_;
    // The second's:
    Packer packer_;
    Crew packers_;
    Sha sum_;
    bool gains_ = false;
    Clock packing_;
    // The third's:
    Output out_;
    Frames frames_;
    Clock writing_;
};
} // namespace detail

// Writes the file, on the disk when this returns; places: where each item lies, with its content's SHA-256 as it was
// read. Anything but Error::none: the file is gone again.
inline Error Write(const Game& game, const std::string& part, const Watcher& watch, Disk::Writers* helper, std::vector<Stored>* places,
                   std::uint64_t* size) {
    for (const Part& one : game.parts)
        if (!detail::PlainNames(one.exefs) || !detail::PlainNames(one.romfs)) return Error::damaged;
    if (game.parts.empty() || game.items.size() >= Table::kFile / 2 || TableBound(game) > NupSlim::kMaxToc ||
        !std::all_of(game.items.begin(), game.items.end(), [](const Item& item) { return detail::PlainName(item.name); }))
        return Error::damaged;
    Error error = Error::write;
    bool lost = false;
    for (int turn = 0; turn < 2 && error == Error::write && (turn == 0 || (lost && !watch.Stop())); ++turn) {
        detail::Writer writer(game, part, watch, helper);
        error = writer.Run(places, size);
        lost = writer.lost();
    }
    if (error == Error::write && watch.Stop()) error = Error::cancelled; // (the helper is let go by a stop)
    if (error != Error::none) (void)::unlink(part.c_str());
    return error;
}

// The written table against what was asked for: every part, every path in it with its content's SHA-256, and where that
// lies. (That the places hold the content is seen by reading: nup_join_job.cpp.)
inline bool SameTables(const Game& game, const std::vector<Stored>& places, const std::string& part) {
    const Handle in(::open(part.c_str(), O_RDONLY));
    struct stat info {};
    NupSlim::Toc toc;
    if (!in || ::fstat(in.get(), &info) != 0 || !toc.Load(in.get(), static_cast<std::uint64_t>(info.st_size)) ||
        std::memcmp(toc.super.reserved, kMark, sizeof(kMark)) != 0 || toc.packages.size() != game.parts.size())
        return false;
    const auto same = [&](const Part& asked, const NupSlim::Package& p) {
        auto written = NupSlim::Tree(toc, p.root_dir);
        bool well = true;
        const auto look = [&](const std::string& at, std::uint32_t index) {
            const auto found = written.find(at + game.items[index].name);
            if (found == written.end()) {
                well = false;
                return;
            }
            const NupSlim::File& file = toc.files[found->second];
            const Stored& stored = places[index];
            well = well && file.size == game.items[index].size && file.sha256 == stored.sha && file.extent_offset == stored.offset &&
                   file.extent_size == stored.stored && file.codec == stored.codec;
            written.erase(found);
        };
        const std::function<void(const Tree&, const std::string&)> walk = [&](const Tree& folder, const std::string& at) {
            for (const std::uint32_t index : folder.files) look(at, index);
            for (const Tree& below : folder.folders) walk(below, at + below.name + "/");
        };
        walk(asked.exefs, "exefs/");
        walk(asked.romfs, "romfs/");
        for (const std::uint32_t index : asked.notes) look("", index);
        return well && written.empty() && (p.exefs_dir == kNone) == asked.exefs.Empty() && (p.romfs_dir == kNone) == asked.romfs.Empty();
    };
    for (std::size_t i = 0; i < game.parts.size(); ++i) {
        const Part& asked = game.parts[i];
        const NupSlim::Package& p = toc.packages[i];
        std::vector<std::uint8_t> meta(p.meta_size);
        if (p.title_id != asked.title || p.version != asked.version || p.kind != asked.kind || p.meta_size != asked.meta.size() ||
            !ReadAt(in.get(), meta.data(), meta.size(), p.meta_offset) || meta != asked.meta || !same(asked, p))
            return false;
    }
    return true;
}

// ---- an update taken out again ----

struct Held {
    std::uint32_t version = 0;
    std::uint64_t frees = 0; // what the file is smaller by without it
};
// The updates of a joined file, newest first; none for any other file. Reads its table of contents only.
inline std::vector<Held> Updates(const std::string& path) {
    const Handle in(::open(path.c_str(), O_RDONLY));
    struct stat info {};
    NupSlim::Toc toc;
    if (!in || ::fstat(in.get(), &info) != 0 || !toc.Load(in.get(), static_cast<std::uint64_t>(info.st_size)) ||
        std::memcmp(toc.super.reserved, kMark, sizeof(kMark)) != 0)
        return {};
    std::map<Extent, unsigned> users;
    std::vector<std::set<Extent>> of;
    for (const NupSlim::Package& p : toc.packages) {
        std::set<Extent>& own = of.emplace_back();
        for (const auto& [name, index] : NupSlim::Tree(toc, p.root_dir))
            if (const NupSlim::File& file = toc.files[index]; file.size != 0) own.insert({file.extent_offset, file.extent_size});
        for (const Extent& extent : own) ++users[extent];
    }
    std::vector<Held> held;
    for (std::size_t i = 0; i < toc.packages.size(); ++i) {
        if (toc.packages[i].kind != 1) continue;
        Held one{toc.packages[i].version, 0};
        for (const Extent& extent : of[i])
            if (users[extent] == 1) one.frees += extent.size;
        held.push_back(one);
    }
    std::sort(held.begin(), held.end(), [](const Held& a, const Held& b) { return a.version > b.version; });
    return held;
}

namespace detail {
// The file again without one package: what stays is copied as it is.
inline Error Rewrite(int from, const NupSlim::Toc& toc, std::size_t without, const std::string& part, const Watcher& watch, Disk::Writers* helper,
                     bool* lost) {
    std::vector<NupSlim::Package> packages;
    std::map<Extent, std::uint64_t> extents; // -> their new places
    std::uint64_t bytes = 0, done = 0;
    for (std::size_t i = 0; i < toc.packages.size(); ++i) {
        if (i == without) continue;
        packages.push_back(toc.packages[i]);
        for (const auto& [name, index] : NupSlim::Tree(toc, toc.packages[i].root_dir))
            if (const NupSlim::File& file = toc.files[index]; file.size != 0) extents.insert({{file.extent_offset, file.extent_size}, 0});
        if (toc.packages[i].meta_size != 0) extents.insert({{toc.packages[i].meta_offset, toc.packages[i].meta_size}, 0});
    }
    for (const auto& [extent, place] : extents) bytes += extent.size;
    // (The table gets no larger: it only loses records.)
    const std::uint64_t blob = (sizeof(NupSlim::Superblock) + toc.bytes.size() + 15) & ~15ull;
    Output out(part, helper);
    const auto copy = [&]() -> Error {
        EDEN_JOIN_TRY(out.Zeros(blob));
        watch.Step("begun");
        std::vector<char> buffer(kStep);
        for (auto& [extent, place] : extents) {
            EDEN_JOIN_TRY(out.Align());
            place = out.at();
            for (std::uint64_t at = 0; at < extent.size;) {
                if (watch.Stop()) return Error::cancelled;
                const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(kStep, extent.size - at));
                if (!ReadAt(from, buffer.data(), now, extent.offset + at)) return Error::read;
                EDEN_JOIN_TRY(out.Put(buffer.data(), now));
                at += now;
                done += now;
                if (watch.progress) watch.progress(done, bytes * 2);
            }
            watch.Step("copied");
        }
        Table table;
        std::map<std::uint32_t, std::uint32_t> moved; // folders
        const std::function<std::uint32_t(std::uint32_t)> folder = [&](std::uint32_t dir) {
            if (const auto found = moved.find(dir); found != moved.end()) return found->second;
            const NupSlim::Dir& record = toc.dirs[dir];
            std::vector<std::uint32_t> inside;
            for (std::uint32_t i = 0; i < record.child_count; ++i) {
                const std::uint32_t child = toc.children[record.first_child + i];
                if (child < toc.dirs.size()) {
                    inside.push_back(folder(child));
                    continue;
                }
                const NupSlim::File& file = toc.files[child - toc.dirs.size()];
                Stored stored{file.size, 0, file.extent_size, file.sha256, file.codec};
                if (file.size != 0) stored.offset = extents.at({file.extent_offset, file.extent_size});
                inside.push_back(table.AddFile(toc.Name(file.name_offset, file.name_length), stored));
            }
            return moved[dir] = table.AddFolder(toc.Name(record.name_offset, record.name_length), inside);
        };
        for (NupSlim::Package& p : packages) {
            if (p.meta_size != 0) p.meta_offset = extents.at({p.meta_offset, p.meta_size});
            p.root_dir = folder(p.root_dir);
            if (p.exefs_dir != kNone) p.exefs_dir = folder(p.exefs_dir);
            if (p.romfs_dir != kNone) p.romfs_dir = folder(p.romfs_dir);
        }
        return Finish(out.file(), table.Bytes(packages), blob, out.at(), packages) ? Error::none : out.Failed();
    };
    const Error error = copy();
    *lost = out.lost;
    return error;
}
// The new file against the old one: each package that stays, every path in it, and the data byte for byte.
inline Error SameWithout(int from, const NupSlim::Toc& before, std::size_t without, const std::string& part, const Watcher& watch) {
    const Handle in(::open(part.c_str(), O_RDONLY));
    struct stat info {};
    NupSlim::Toc after;
    if (!in || ::fstat(in.get(), &info) != 0 || !after.Load(in.get(), static_cast<std::uint64_t>(info.st_size)) ||
        after.packages.size() + 1 != before.packages.size() || std::memcmp(after.super.reserved, kMark, sizeof(kMark)) != 0)
        return Error::different;
    std::set<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>> pairs; // (old place, new place, size)
    for (std::size_t i = 0, at = 0; i < before.packages.size(); ++i) {
        if (i == without) continue;
        const NupSlim::Package &x = before.packages[i], &y = after.packages[at++];
        if (x.title_id != y.title_id || x.version != y.version || x.kind != y.kind || x.flags != y.flags || x.meta_size != y.meta_size)
            return Error::different;
        if (x.meta_size != 0) pairs.insert({x.meta_offset, y.meta_offset, x.meta_size});
        const std::pair<std::uint32_t, std::uint32_t> trees[]{{x.root_dir, y.root_dir}, {x.exefs_dir, y.exefs_dir}, {x.romfs_dir, y.romfs_dir}};
        for (const auto& [old_dir, new_dir] : trees) {
            const auto was = NupSlim::Tree(before, old_dir), is = NupSlim::Tree(after, new_dir);
            if (was.size() != is.size()) return Error::different;
            for (auto a = was.begin(), b = is.begin(); a != was.end(); ++a, ++b) {
                const NupSlim::File &one = before.files[a->second], &two = after.files[b->second];
                if (a->first != b->first || one.size != two.size || one.extent_size != two.extent_size || one.sha256 != two.sha256 || one.codec != two.codec)
                    return Error::different;
                if (one.size != 0) pairs.insert({one.extent_offset, two.extent_offset, one.extent_size});
            }
        }
    }
    std::uint64_t bytes = 0, done = 0;
    for (const auto& [old_place, new_place, size] : pairs) bytes += size;
    std::vector<char> one(kStep), two(kStep);
    for (const auto& [old_place, new_place, size] : pairs)
        for (std::uint64_t at = 0; at < size;) {
            if (watch.Stop()) return Error::cancelled;
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(kStep, size - at));
            if (!ReadAt(from, one.data(), now, old_place + at) || !ReadAt(in.get(), two.data(), now, new_place + at)) return Error::read;
            if (std::memcmp(one.data(), two.data(), now) != 0) return Error::different;
            at += now;
            done += now;
            if (watch.progress) watch.progress(bytes + done, bytes * 2);
        }
    return Error::none;
}
} // namespace detail

// Takes one update out of a joined file, for good. The last one stays. Anything but Error::none: the file is as it was.
inline Error Remove(const std::string& path, std::uint32_t version, const Watcher& watch = {}, Disk::Writers* helper = nullptr) {
    const Handle in(::open(path.c_str(), O_RDONLY));
    struct stat info {};
    if (!in || ::fstat(in.get(), &info) != 0) return Error::read;
    NupSlim::Toc toc;
    if (!toc.Load(in.get(), static_cast<std::uint64_t>(info.st_size))) return Error::damaged;
    if (std::memcmp(toc.super.reserved, kMark, sizeof(kMark)) != 0) return Error::nothing;
    std::size_t updates = 0, found = toc.packages.size();
    for (std::size_t i = 0; i < toc.packages.size(); ++i) {
        if (toc.packages[i].kind != 1) continue;
        ++updates;
        if (toc.packages[i].version == version) found = i;
    }
    if (found == toc.packages.size() || updates < 2) return Error::nothing;
    std::uint64_t stays = static_cast<std::uint64_t>(info.st_size);
    for (const Held& held : Updates(path))
        if (held.version == version) stays -= std::min(stays, held.frees);
    const std::string folder = path.substr(0, path.find_last_of('/')), part = path + std::string(kPart);
    (void)::unlink(part.c_str());
    if (!Disk::RoomFor(folder, stays)) return Error::no_space;
    Error error = Error::write;
    bool lost = false;
    for (int turn = 0; turn < 2 && error == Error::write && (turn == 0 || (lost && !watch.Stop())); ++turn)
        error = detail::Rewrite(in.get(), toc, found, part, watch, helper, &lost);
    if (error == Error::write && watch.Stop()) error = Error::cancelled;
    if (error == Error::none) {
        watch.Step("written");
        error = detail::SameWithout(in.get(), toc, found, part, watch);
    }
    if (error == Error::none) {
        watch.Step("compared");
        struct stat now {};
        if (watch.Stop()) error = Error::cancelled;
        else if (::stat(path.c_str(), &now) != 0 || now.st_ino != info.st_ino || now.st_size != info.st_size || now.st_mtime != info.st_mtime)
            error = Error::changed;
        else if (!Disk::Replace(part, path)) error = Error::write;
    }
    if (error != Error::none) {
        (void)::unlink(part.c_str());
        return error;
    }
    watch.Step("replaced");
    return Error::none;
}
#undef EDEN_JOIN_TRY

} // namespace Eden::NupJoin
