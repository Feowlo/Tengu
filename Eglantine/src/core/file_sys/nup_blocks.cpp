// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_sys/nup_blocks.h"
#include "core/file_sys/read_times.h" // EglantinePS5

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <new>
#include <span>
#include <thread>
#include <utility>

#include <fmt/format.h>
#include <openssl/evp.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#include "common/cityhash.h"
#include "common/fs/cache_use.h"
#include "common/logging.h"
#include "common/thread.h"
#include "core/file_sys/vfs/vfs.h"
#include "headless/boot_watch.h"

namespace FileSys {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t MiB = 1024 * 1024;
/// Bytes read from the container at a time by the pass.
constexpr std::size_t AheadChunk = 2 * MiB;
/// The side store is written in pieces of this size, one system call each (nup_container.cpp, EDEN_NUP_SPILL_WRITE_KIB).
constexpr std::size_t SideChunkBytes = 4 * MiB;
/// Pieces of it that may wait in memory for a slow write.
constexpr std::size_t SideBacklog = 8;
/// The list grows, and reads see it, every so many decoded bytes.
constexpr u64 PublishEvery = 4 * MiB;
/// A read is served in parts of this size.
constexpr u64 PartBytes = 2 * MiB;
/// Raw blocks this close to each other in the container are read in one call.
constexpr u64 JoinGap = 128 * 1024;
constexpr std::size_t BlockHeader = 3;
/// A member of more blocks (a list of 128 MiB) is not read this way.
constexpr std::size_t MaxBlocks = 16 * MiB;

double Lap(Clock::time_point& from) {
    const auto now = Clock::now();
    const double seconds = std::chrono::duration<double>(now - from).count();
    from = now;
    return seconds;
}

u32 HashOf(const u8* data, std::size_t length) {
    return static_cast<u32>(Common::CityHash64(reinterpret_cast<const char*>(data), length));
}

u32 Le24(const u8* p) {
    return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16;
}

/// A read of the container that tries again a few times (a read fails for a moment after rest mode).
bool ReadBacking(const VirtualFile& backing, u8* data, std::size_t length, u64 offset) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (backing->Read(data, length, static_cast<std::size_t>(offset)) == length) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20 << attempt});
    }
    return false;
}

/// Several positional reads and writes at once where the system has them, else one at a time through the stream.
#ifdef _WIN32
using FileUse = std::unique_lock<std::shared_mutex>;
#else
using FileUse = std::shared_lock<std::shared_mutex>;
#endif

bool ReadFileAt(const Common::FS::IOFile& file, u8* data, std::size_t length, u64 at) {
    const std::size_t got = file.ReadAt(data, length, static_cast<s64>(at));
    if (got != SIZE_MAX) {
        return got == length;
    }
    return file.Seek(static_cast<s64>(at)) && file.ReadSpan(std::span{data, length}) == length;
}

bool WriteFileAt(const Common::FS::IOFile& file, const u8* data, std::size_t length, u64 at) {
    const std::size_t put = file.WriteAt(data, length, static_cast<s64>(at));
    if (put != SIZE_MAX) {
        return put == length;
    }
    return file.Seek(static_cast<s64>(at)) && file.WriteSpan(std::span<const u8>{data, length}) == length &&
           file.Flush();
}

} // namespace

/// Closes the kept file: [side store][block list][hashes][this].
struct NupBlocks::Trailer {
    static constexpr std::array<char, 8> Magic{'N', 'U', 'P', 'B', 'L', 'K', '0', '1'};

    std::array<char, 8> magic{};
    u64 extent_size{};
    u64 size{};
    u64 side_size{};
    u64 block_count{};
    u64 hash_count{};
    u64 first_header{};
    u64 list_hash{};
    u64 own_hash{};  ///< of everything above

    u64 Hash() const {
        return Common::CityHash64(reinterpret_cast<const char*>(this), offsetof(Trailer, own_hash));
    }
};

/// The container's extent, read ahead by a few threads, in order for the one thread that takes it.
class NupBlocks::ReadAhead {
public:
    ReadAhead(const VirtualFile& backing_, u64 base_, u64 size_, unsigned readers)
        : backing{backing_}, base{base_}, size{size_}, slots(readers * 2 + 2) {
        threads.reserve(readers);
        for (unsigned i = 0; i < readers; ++i) {
            try {
                threads.emplace_back([this] { Run(); });
            } catch (...) {
                if (threads.empty()) {
                    throw;
                }
                break;  // fewer do
            }
        }
    }

    ~ReadAhead() {
        {
            std::scoped_lock lock{mutex};
            stop = true;
        }
        moved.notify_all();
        for (auto& thread : threads) {
            thread.join();
        }
    }

    ReadAhead(const ReadAhead&) = delete;
    ReadAhead& operator=(const ReadAhead&) = delete;

    /// The next `length` bytes, valid until the next call; null past the end or when they cannot be read.
    const u8* Take(std::size_t length) {
        if (length > size - taken) {
            return nullptr;
        }
        if (const u8* const whole = Here(length); whole != nullptr) {
            return whole;
        }
        // They reach into the next chunk.
        joined.resize(length);
        for (std::size_t done = 0; done < length;) {
            const std::size_t left = ChunkSize(chunk) - within;
            const std::size_t count = std::min(length - done, left != 0 ? left : AheadChunk);
            const u8* const part = Here(count);
            if (part == nullptr) {
                return nullptr;
            }
            std::memcpy(joined.data() + done, part, count);
            done += count;
        }
        return joined.data();
    }

    u64 Taken() const {
        return taken;
    }

private:
    struct Slot {
        std::unique_ptr<u8[]> bytes;
        bool ready{};
        bool ok{};
    };

    std::size_t ChunkSize(u64 index) const {
        return static_cast<std::size_t>(std::min<u64>(AheadChunk, size - index * AheadChunk));
    }

    /// `length` bytes of the chunk the taker is in, after moving to the next one when this one is used up; null when
    /// they reach past it, or cannot be read.
    const u8* Here(std::size_t length) {
        if (within == ChunkSize(chunk)) {
            {
                std::scoped_lock lock{mutex};
                slots[chunk % slots.size()].ready = false;
                ++chunk;
            }
            moved.notify_all();
            within = 0;
            held = false;
        }
        if (failed || length > ChunkSize(chunk) - within) {
            return nullptr;
        }
        Slot& slot = slots[chunk % slots.size()];
        if (!held) {
            std::unique_lock lock{mutex};
            moved.wait(lock, [&] { return slot.ready; });
            held = true;
            if (!slot.ok) {
                failed = true;
                return nullptr;
            }
        }
        const u8* const at = slot.bytes.get() + within;
        within += length;
        taken += length;
        return at;
    }

    void Run() {
        Common::SetCurrentThreadName("NupReadAhead");
        std::unique_lock lock{mutex};
        while (true) {
            moved.wait(lock, [&] { return stop || next * AheadChunk >= size || next < chunk + slots.size(); });
            if (stop || next * AheadChunk >= size) {
                return;
            }
            const u64 index = next++;
            Slot& slot = slots[index % slots.size()];
            lock.unlock();
            if (!slot.bytes) {
                slot.bytes.reset(new (std::nothrow) u8[AheadChunk]);
            }
            const bool ok =
                slot.bytes && ReadBacking(backing, slot.bytes.get(), ChunkSize(index), base + index * AheadChunk);
            lock.lock();
            slot.ok = ok;
            slot.ready = true;
            moved.notify_all();
        }
    }

    const VirtualFile& backing;
    const u64 base;
    const u64 size;
    std::mutex mutex;
    std::condition_variable moved;
    std::vector<Slot> slots;
    u64 next{};   // the next chunk to read (mutex)
    u64 chunk{};  // the taker's chunk (it alone writes it, under mutex)
    bool stop{};
    // The taker's own
    std::size_t within{};
    bool held{};
    bool failed{};
    u64 taken{};
    std::vector<u8> joined;
    std::vector<std::thread> threads;
};

void NupBlocks::Place::Pass(const Block& block) {
    content += block.Size();
    header += BlockHeader + block.Stored();
    if (block.Kind() == Type::Compressed) {
        side += block.Size();
        ++hash;
    }
}

NupBlocks::NupBlocks(VirtualFile backing_, u64 extent_offset_, u64 extent_size_, u64 size_, Options options_)
    : backing{std::move(backing_)}, extent_offset{extent_offset_}, extent_size{extent_size_}, size{size_},
      options{std::move(options_)} {}

NupBlocks::~NupBlocks() {
    file.Close();
    if (!path.empty()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
}

// ---- the block list --------------------------------------------------------------------------------------------------

void NupBlocks::Append(const std::vector<Block>& more, const std::vector<u32>& more_hashes) {
    std::unique_lock lock{list_mutex};
    for (const Block& block : more) {
        if (blocks.size() % PlaceEvery == 0) {
            places.push_back(end);
        }
        blocks.push_back(block);
        end.Pass(block);
    }
    hashes.insert(hashes.end(), more_hashes.begin(), more_hashes.end());
}

std::vector<NupBlocks::Piece> NupBlocks::Find(u64 from, u64 to) const {
    std::vector<Piece> found;
    std::shared_lock lock{list_mutex};
    const auto after = std::upper_bound(places.begin(), places.end(), from,
                                        [](u64 value, const Place& place) { return value < place.content; });
    if (after == places.begin()) {
        return found;
    }
    std::size_t index = static_cast<std::size_t>(after - places.begin() - 1) * PlaceEvery;
    Place at = *(after - 1);
    for (; index < blocks.size() && at.content < to; ++index) {
        const Block& block = blocks[index];
        if (block.Size() != 0 && at.content + block.Size() > from) {
            const bool compressed = block.Kind() == Type::Compressed;
            found.push_back({block, at, compressed && at.hash < hashes.size() ? hashes[at.hash] : 0});
        }
        at.Pass(block);
    }
    return found;
}

// ---- the side store --------------------------------------------------------------------------------------------------

bool NupBlocks::OpenSide() {
    std::error_code ec;
    std::filesystem::create_directories(options.work.parent_path(), ec);
    std::unique_lock lock{file_mutex};
    path = options.work;
    file.Open(path, Common::FS::FileAccessMode::Write);
    file.Close();
    file.Open(path, Common::FS::FileAccessMode::ReadWrite);
    if (!file.IsOpen()) {
        return false;
    }
#ifndef _WIN32
    // Unlinked while open: the system frees it when the process ends, however it ends.
    if (!options.keep) {
        std::filesystem::remove(path, ec);
        path.clear();
    }
#endif
    return true;
}

/// Adds decoded bytes to the side store (the pass's thread only). False once it cannot be written.
bool NupBlocks::AddSide(const u8* data, std::size_t length) {
    while (length != 0) {
        std::shared_ptr<SideChunk> chunk;
        {
            std::unique_lock lock{side_mutex};
            if (side_chunks.empty() || side_chunks.back()->size == SideChunkBytes) {
                side_moved.wait(lock, [&] { return side_failed || side_chunks.size() < SideBacklog; });
                if (side_failed) {
                    return false;
                }
                chunk = std::make_shared<SideChunk>();
                chunk->at = side_size;
                chunk->bytes = std::make_unique_for_overwrite<u8[]>(SideChunkBytes);
                side_chunks.push_back(chunk);
            } else {
                chunk = side_chunks.back();
            }
        }
        // (Not under the lock: reads only want what the list covers, which was added before.)
        const std::size_t count = std::min(length, SideChunkBytes - chunk->size);
        std::memcpy(chunk->bytes.get() + chunk->size, data, count);
        bool full;
        {
            std::scoped_lock lock{side_mutex};
            chunk->size += count;
            side_size += count;
            full = chunk->size == SideChunkBytes;
        }
        if (full) {
            side_moved.notify_all();
        }
        data += count;
        length -= count;
    }
    return true;
}

bool NupBlocks::ReadSide(u8* data, std::size_t length, u64 at) {
    while (length != 0) {
        std::size_t count = 0;
        {
            std::unique_lock lock{side_mutex};
            if (at < side_written) {
                count = static_cast<std::size_t>(std::min<u64>(length, side_written - at));
                lock.unlock();
                FileUse use{file_mutex};
                if (!file.IsOpen() || !ReadFileAt(file, data, count, at)) {
                    return false;
                }
            } else {
                for (const auto& chunk : side_chunks) {
                    if (at >= chunk->at && at < chunk->at + chunk->size) {
                        count = std::min(length, static_cast<std::size_t>(chunk->at + chunk->size - at));
                        std::memcpy(data, chunk->bytes.get() + (at - chunk->at), count);
                        break;
                    }
                }
                if (count == 0) {
                    return false;
                }
            }
        }
        data += count;
        at += count;
        length -= count;
    }
    return true;
}

/// Writes the side store's full pieces, and the last one once nothing is added any more (a thread of its own).
void NupBlocks::WriteSide() {
    Common::SetCurrentThreadName("NupSideStore");
    std::unique_lock lock{side_mutex};
    while (true) {
        side_moved.wait(lock, [&] {
            return side_closed || side_failed ||
                   (!side_chunks.empty() && side_chunks.front()->size == SideChunkBytes);
        });
        if (side_chunks.empty() || side_failed) {
            return;
        }
        const auto chunk = side_chunks.front();
        lock.unlock();
        bool ok;
        {
            FileUse use{file_mutex};
            ok = WriteFileAt(file, chunk->bytes.get(), chunk->size, chunk->at);
        }
        lock.lock();
        if (!ok) {
            // (What is not written stays in memory: a pass that is over is served from there.)
            side_failed = true;
            side_moved.notify_all();
            return;
        }
        side_written = chunk->at + chunk->size;
        side_chunks.pop_front();
        side_moved.notify_all();
    }
}

/// Puts the block list behind the side store, all of which is written, and moves the file to its kept name.
bool NupBlocks::SaveList() {
    std::vector<u8> list;
    Trailer trailer;
    trailer.magic = Trailer::Magic;
    trailer.extent_size = extent_size;
    trailer.size = size;
    trailer.side_size = side_size;
    {
        std::shared_lock lock{list_mutex};
        trailer.block_count = blocks.size();
        trailer.hash_count = hashes.size();
        trailer.first_header = places.front().header;
        const std::size_t block_bytes = blocks.size() * sizeof(Block);
        const std::size_t hash_bytes = hashes.size() * sizeof(u32);
        list.resize(block_bytes + hash_bytes + sizeof(Trailer));
        std::memcpy(list.data(), blocks.data(), block_bytes);
        if (hash_bytes != 0) {
            std::memcpy(list.data() + block_bytes, hashes.data(), hash_bytes);
        }
    }
    const std::size_t list_bytes = list.size() - sizeof(Trailer);
    trailer.list_hash = Common::CityHash64(reinterpret_cast<const char*>(list.data()), list_bytes);
    trailer.own_hash = trailer.Hash();
    std::memcpy(list.data() + list_bytes, &trailer, sizeof(Trailer));

    std::error_code ec;
    std::filesystem::create_directories(options.kept.parent_path(), ec);
    std::unique_lock lock{file_mutex};
    if (!WriteFileAt(file, list.data(), list.size(), side_size)) {
        return false;
    }
    file.Close();
    std::filesystem::rename(path, options.kept, ec);
    const bool renamed = !ec;
    file.Open(renamed ? options.kept : path, Common::FS::FileAccessMode::Read);
    if (renamed) {
        path.clear();
    }
    return renamed;
}

/// Takes the list an earlier launch kept, when it is whole and fits the extent.
bool NupBlocks::Adopt(const Trailer& trailer, const std::vector<u8>& list) {
    std::vector<Block> read_blocks(static_cast<std::size_t>(trailer.block_count));
    std::vector<u32> read_hashes(static_cast<std::size_t>(trailer.hash_count));
    const std::size_t block_bytes = read_blocks.size() * sizeof(Block);
    std::memcpy(read_blocks.data(), list.data(), block_bytes);
    if (!read_hashes.empty()) {
        std::memcpy(read_hashes.data(), list.data() + block_bytes, read_hashes.size() * sizeof(u32));
    }
    for (const Block& block : read_blocks) {
        if (block.Kind() > Type::Compressed || block.Size() > ZSTD_BLOCKSIZE_MAX ||
            block.Stored() > ZSTD_BLOCKSIZE_MAX) {
            return false;
        }
    }
    {
        std::unique_lock lock{list_mutex};
        end = {};
        end.header = trailer.first_header;
    }
    Append(read_blocks, read_hashes);
    std::vector<std::pair<Block, u64>> looks;
    {
        std::shared_lock lock{list_mutex};
        if (end.content != size || end.side != trailer.side_size || end.hash != trailer.hash_count ||
            (end.header != extent_size && end.header + 4 != extent_size)) {  // (4: the frame's checksum)
            return false;
        }
        // Some of the block headers it speaks of, spread over the extent, are looked at there.
        constexpr std::size_t Looks = 16;
        for (std::size_t i = 0; i < Looks; ++i) {
            const std::size_t at = i * (places.size() - 1) / (Looks - 1);
            looks.emplace_back(blocks[at * PlaceEvery], places[at].header);
        }
    }
    for (const auto& [block, header] : looks) {
        std::array<u8, BlockHeader> bytes{};
        const u32 stored = block.Kind() == Type::Compressed ? block.extra : block.Size();
        if (!ReadBacking(backing, bytes.data(), bytes.size(), extent_offset + header) ||
            Le24(bytes.data()) >> 1 != (static_cast<u32>(block.Kind()) | stored << 2)) {
            return false;
        }
    }
    return true;
}

bool NupBlocks::Load() {
    std::error_code ec;
    const u64 bytes = std::filesystem::file_size(options.kept, ec);
    if (ec) {
        return false;
    }
    const auto began = Clock::now();
    const bool loaded = [&] {
        Trailer trailer;
        std::vector<u8> list;
        {
            std::unique_lock lock{file_mutex};
            file.Open(options.kept, Common::FS::FileAccessMode::Read);
            if (!file.IsOpen() || bytes < sizeof(Trailer) ||
                !ReadFileAt(file, reinterpret_cast<u8*>(&trailer), sizeof(trailer), bytes - sizeof(trailer)) ||
                trailer.magic != Trailer::Magic || trailer.own_hash != trailer.Hash() ||
                trailer.extent_size != extent_size || trailer.size != size || trailer.block_count == 0 ||
                trailer.block_count > MaxBlocks || trailer.hash_count > trailer.block_count) {
                return false;
            }
            const u64 list_bytes = trailer.block_count * sizeof(Block) + trailer.hash_count * sizeof(u32);
            if (bytes != trailer.side_size + list_bytes + sizeof(trailer)) {
                return false;
            }
            list.resize(static_cast<std::size_t>(list_bytes));
            if (!ReadFileAt(file, list.data(), list.size(), trailer.side_size) ||
                Common::CityHash64(reinterpret_cast<const char*>(list.data()), list.size()) != trailer.list_hash) {
                return false;
            }
        }
        if (!Adopt(trailer, list)) {
            return false;
        }
        std::scoped_lock lock{side_mutex};
        side_size = side_written = trailer.side_size;
        side_closed = true;
        return true;
    }();
    if (!loaded) {
        LOG_WARNING(Loader, "NUP member {}: its kept block list is damaged or of another file: removed, made again",
                    options.name);
        Clear();
        std::filesystem::remove(options.kept, ec);
        return false;
    }
    Common::FS::TouchCacheFile(options.kept);
    Common::FS::MarkCacheFolderUsed(options.kept.parent_path());
    LOG_INFO(Loader,
             "NUP member {} ({} MiB): read at random by its kept block list ({} blocks, {} of them compressed, {} MiB "
             "decoded in the same file), read in {:.0f} ms",
             options.name, size >> 20, blocks.size(), hashes.size(), side_size >> 20,
             std::chrono::duration<double, std::milli>(Clock::now() - began).count());
    return true;
}

/// Forgets everything a pass or a kept file gave.
void NupBlocks::Clear() {
    {
        std::unique_lock lock{list_mutex};
        blocks = {};
        hashes = {};
        places = {};
        end = {};
    }
    {
        std::scoped_lock lock{side_mutex};
        side_chunks.clear();
        side_size = side_written = 0;
        side_closed = side_failed = false;
    }
    std::unique_lock lock{file_mutex};
    file.Close();
    if (!path.empty()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        path.clear();
    }
}

// ---- the pass --------------------------------------------------------------------------------------------------------

/// The first read (mutex held).
void NupBlocks::Start() {
    front = 0;
    if (options.keep && Load()) {
        front = size;
        state = State::Ready;
        return;
    }
    state = State::Building;
    try {
        std::thread{[self = shared_from_this()] { self->Build(); }}.detach();
    } catch (...) {
        state = State::Unusable;
    }
}

/// Reads up to `content` are served from now on. False when a read found the member unusable meanwhile.
bool NupBlocks::Publish(u64 content) {
    {
        std::scoped_lock lock{mutex};
        if (state != State::Building) {
            return false;
        }
        front = content;
        if (content == size) {
            state = State::Ready;
        }
    }
    moved.notify_all();
    return true;
}

/// Whether the pass is to end because no file of the member is open. Decided under the lock every read takes first: a
/// read under way has its file open, and one that comes later sees Stopping.
bool NupBlocks::StopIfUnwanted() {
    std::scoped_lock lock{mutex};
    if (state != State::Building || !options.wanted || options.wanted()) {
        return false;
    }
    state = State::Stopping;
    return true;
}

void NupBlocks::GiveUp(const std::string& why, bool remove_kept) {
    {
        std::scoped_lock lock{mutex};
        if (state == State::Unusable) {
            return;
        }
        state = State::Unusable;
    }
    moved.notify_all();
    LOG_WARNING(Loader, "NUP member {}: not read by its blocks ({}): decoded from its start instead", options.name,
                why);
    if (remove_kept) {
        std::error_code ec;
        std::filesystem::remove(options.kept, ec);
    }
}

void NupBlocks::Build() {
    Common::SetCurrentThreadName("NupBlocks");
    std::string why;
    State result = State::Unusable;
    std::thread writer;
    const auto close_side = [&](bool drop) {
        {
            std::scoped_lock lock{side_mutex};
            side_closed = true;
            side_failed |= drop;
        }
        side_moved.notify_all();
        if (writer.joinable()) {
            writer.join();
        }
    };
    try {
        if (!OpenSide()) {
            why = "its side store cannot be created";
        } else {
            writer = std::thread{[this] { WriteSide(); }};
            result = Pass(why);
        }
    } catch (const std::exception& e) {
        result = State::Unusable;
        why = e.what();
    }
    if (result != State::Ready) {
        close_side(true);
        if (result == State::Unusable) {
            GiveUp(why, false);
            Clear();
            return;
        }
        LOG_INFO(Loader, "NUP member {}: finding its blocks stopped (no file of it open any more)", options.name);
        {
            std::scoped_lock lock{mutex};
            Clear();
            state = State::Idle;
        }
        moved.notify_all();
        return;
    }

    // Every read is served from here on. What is left: the end of the side store, and keeping it.
    auto lap = Clock::now();
    close_side(false);
    const double left = Lap(lap);
    bool failed;
    {
        std::scoped_lock lock{side_mutex};
        failed = side_failed;
    }
    bool usable;
    {
        std::scoped_lock lock{mutex};
        usable = state == State::Ready;
    }
    const bool kept = options.keep && !failed && why.empty() && usable && SaveList();
    if (kept) {
        Common::FS::MarkCacheFolderUsed(options.kept.parent_path());
        if (options.on_kept) {
            options.on_kept();
        }
    }
    LOG_INFO(Loader, "NUP member {}: the rest of its side store took {:.1f} s to write; {}", options.name, left,
             kept           ? "kept for later launches with the block list"
             : !why.empty() ? why.c_str()
             : failed       ? "not kept: it could not be written (served from memory)"
             : options.keep ? "not kept: the block list could not be written"
                            : "not kept (EDEN_NUP_KEEP_GAME_MIB, no room, or no SHA-256): made again at every launch");
}

/// Goes through the frame. Ready: every read can be served (`why`, when set, says why it is not to be kept). Idle:
/// nobody has the member open any more. Unusable: `why`.
NupBlocks::State NupBlocks::Pass(std::string& why) {
    const auto unusable = [&why](std::string reason) {
        why = std::move(reason);
        return State::Unusable;
    };
    const auto began = Clock::now();
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Normal);  // (a read waits)
    bool raised = true;
    ReadAhead ahead{backing, extent_offset, extent_size, std::max(options.readers, 1U)};
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx{ZSTD_createDCtx(), &ZSTD_freeDCtx};
    if (!dctx || ZSTD_isError(ZSTD_decompressBegin(dctx.get()))) {
        return unusable("no decoder");
    }
    // A round buffer, as ZSTD_decompressContinue asks: the last window stays in it while the next block is written.
    const std::size_t ring_least = ZSTD_decodingBufferSize_min(options.window, ZSTD_CONTENTSIZE_UNKNOWN);
    if (options.window > MaxWindow || ZSTD_isError(ring_least)) {
        return unusable("its window is too large");
    }
    const std::size_t ring_size = ring_least + 4 * MiB;
    const auto ring = std::make_unique_for_overwrite<u8[]>(ring_size);
    std::size_t ring_at = 0;

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> sha{nullptr, &EVP_MD_CTX_free};
    if (options.sha256 != std::array<u8, 0x20>{}) {
        sha.reset(EVP_MD_CTX_new());
        if (sha && EVP_DigestInit_ex(sha.get(), EVP_sha256(), nullptr) != 1) {
            sha.reset();
        }
    }

    // The side store may take so much of the member; from `look_at` on, one that grows twice as fast ends it early.
    const u64 side_most = size / 100 * options.side_percent;
    const u64 look_at = std::min<u64>(64 * MiB, size / 8);
    const u64 fast_percent = std::min<u64>(2 * options.side_percent, 100);
    std::vector<Block> fresh;
    std::vector<u32> fresh_hashes;
    std::array<u64, 3> by_type{};
    std::size_t block_count = 0;
    u64 content = 0;
    u64 published = 0;
    u64 side = 0;
    u64 logged = 0;
    double read_s = 0, decode_s = 0, hash_s = 0, side_s = 0;
    Block block;
    bool first_header = true;
    auto lap = Clock::now();
    const auto times = [&] {
        const double seconds = std::chrono::duration<double>(Clock::now() - began).count();
        return fmt::format("{:.1f} s, {:.0f} MiB/s (waited {:.1f} s for the container; decode {:.1f} s, hash {:.1f} s, "
                           "side store {:.1f} s)",
                           seconds, seconds > 0 ? static_cast<double>(ahead.Taken() >> 20) / seconds : 0.0, read_s,
                           decode_s, hash_s, side_s);
    };

    LOG_INFO(Loader,
             "NUP member {} ({} MiB, {} MiB compressed): one zstd frame: its blocks are found in one pass, then read at "
             "random (EDEN_NUP_BLOCKS)",
             options.name, size >> 20, extent_size >> 20);

    while (const std::size_t next = ZSTD_nextSrcSizeToDecompress(dctx.get())) {
        const auto input = ZSTD_nextInputType(dctx.get());
        const u64 at = ahead.Taken();
        const u8* const source = ahead.Take(next);
        read_s += Lap(lap);
        if (source == nullptr) {
            return unusable(fmt::format("byte {} of the compressed data cannot be read", at));
        }
        if (input == ZSTDnit_skippableFrame) {
            return unusable("not one zstd frame");
        }
        if (input == ZSTDnit_blockHeader) {
            if (std::exchange(first_header, false)) {
                std::unique_lock lock{list_mutex};
                end = {};
                end.header = at;
            }
            const u32 header = Le24(source);
            const u32 type = (header >> 1) & 3;
            const u32 stored = header >> 3;  // (zstd refuses the reserved type and a size over its bound below)
            block = {type << 30, stored};
            if (stored == 0) {
                if (type != 0) {
                    return unusable(fmt::format("an empty block at byte {}", at));  // (no packer writes one)
                }
                fresh.push_back(block);  // no bytes follow
                ++block_count;
            }
        }
        if (ring_size - ring_at < ZSTD_BLOCKSIZE_MAX + 64) {
            ring_at = 0;
        }
        u8* const out = ring.get() + ring_at;
        const std::size_t made = [&] {
            const ReadTimes::Zstd timed{next};
            return ZSTD_decompressContinue(dctx.get(), out, ring_size - ring_at, source, next);
        }();
        if (ZSTD_isError(made)) {
            return unusable(
                fmt::format("byte {} of the compressed data does not decode: {}", at, ZSTD_getErrorName(made)));
        }
        if (input != ZSTDnit_block && input != ZSTDnit_lastBlock) {
            continue;
        }
        decode_s += Lap(lap);
        if (made > size - content) {
            return unusable("more data than the file size");
        }
        const Type type = block.Kind();
        block.type_size |= static_cast<u32>(made);
        if (type == Type::Rle) {
            block.extra = source[0];
        }
        ring_at += made;
        content += made;
        if (sha && made != 0) {
            if (EVP_DigestUpdate(sha.get(), out, made) != 1) {
                sha.reset();
            }
            hash_s += Lap(lap);
        }
        if (type == Type::Compressed) {
            side += made;
            fresh_hashes.push_back(HashOf(out, made));
            if (side > side_most || (content >= look_at && side > content / 100 * fast_percent)) {
                return unusable(fmt::format("compressed blocks hold {} of its first {} MiB; EDEN_NUP_BLOCK_SIDE_PERCENT {}",
                                            side >> 20, content >> 20, options.side_percent));
            }
            if (!AddSide(out, made)) {
                return unusable("its side store cannot be written");
            }
            side_s += Lap(lap);
        }
        fresh.push_back(block);
        ++by_type[static_cast<std::size_t>(type)];
        if (++block_count > MaxBlocks) {
            return unusable("too many blocks");
        }
        // (The last byte is only served once the frame has ended where it should.)
        if (content - published >= PublishEvery && content < size) {
            Append(fresh, fresh_hashes);
            fresh.clear();
            fresh_hashes.clear();
            published = content;
            if (!Publish(content)) {
                return unusable("a read failed");
            }
            if (StopIfUnwanted()) {
                return State::Idle;
            }
            if (const bool wait = waiting.load(std::memory_order_relaxed) != 0; wait != raised) {
                raised = wait;
                Common::SetCurrentThreadPriority(wait ? Common::ThreadPriority::Normal : Common::ThreadPriority::Low);
            }
            if (content >> 30 != logged) {
                logged = content >> 30;
                LOG_INFO(Loader, "NUP member {}: blocks found up to {} of {} MiB in {}; compressed ones hold {} MiB",
                         options.name, content >> 20, size >> 20, times(), side >> 20);
            }
        }
    }
    if (content != size || ahead.Taken() != extent_size) {
        return unusable("the frame does not end at the file size");
    }
    if (sha) {
        std::array<u8, 0x20> digest{};
        unsigned int length = 0;
        if (EVP_DigestFinal_ex(sha.get(), digest.data(), &length) != 1 || digest != options.sha256) {
            LOG_WARNING(Loader, "NUP member {} does not match its recorded SHA-256; not kept", options.name);
            why = "not kept: its SHA-256 differs from the recorded one";
        }
    } else if (options.keep) {
        why = "not kept: its SHA-256 could not be checked";
    }
    Append(fresh, fresh_hashes);
    if (!Publish(size)) {
        return unusable("a read failed");
    }
    LOG_INFO(Loader,
             "NUP member {}: {} blocks ({} raw, {} rle, {} compressed) found in {}; the compressed ones hold {} MiB, "
             "decoded in the side store; the list takes {} KiB",
             options.name, block_count, by_type[0], by_type[1], by_type[2], times(), side >> 20,
             (block_count * sizeof(Block) + by_type[2] * sizeof(u32)) >> 10);
    return State::Ready;
}

// ---- reads -----------------------------------------------------------------------------------------------------------

std::optional<std::size_t> NupBlocks::Read(u8* data, std::size_t length, u64 offset) {
    const u64 to = offset + length;
    {
        std::unique_lock lock{mutex};
        moved.wait(lock, [this] { return state != State::Stopping; });
        if (state == State::Idle) {
            Start();
        }
        if (state == State::Building && front < to) {
            const auto began = Clock::now();
            ::Eden::BootWatch::PrepareWait prepare;
            waiting.fetch_add(1, std::memory_order_relaxed);
            while (state == State::Building && front < to) {
                moved.wait(lock);
                prepare.Update(front, to);
            }
            waiting.fetch_sub(1, std::memory_order_relaxed);
            if (const double seconds = std::chrono::duration<double>(Clock::now() - began).count(); seconds >= 1.0) {
                LOG_INFO(Loader, "NUP member {}: a read at {} MiB waited {:.1f} s for its blocks", options.name,
                         offset >> 20, seconds);
            }
        }
        if (state == State::Unusable || front < to) {
            return std::nullopt;
        }
    }
    for (u64 from = offset; from < to;) {
        const u64 until = std::min(to, from + PartBytes);
        bool short_read = false;
        if (!ReadPart(data + (from - offset), from, until, short_read)) {
            return std::nullopt;
        }
        if (short_read) {
            LOG_ERROR(Loader, "NUP member {}: short read of the container for byte {}", options.name, from);
            return 0;
        }
        from = until;
    }
    return length;
}

bool NupBlocks::ReadPart(u8* data, u64 from, u64 to, bool& short_read) {
    thread_local std::vector<u8> scratch;
    const auto pieces = Find(from, to);
    // They must follow each other from `from` to `to`.
    u64 covered = from;
    for (const Piece& piece : pieces) {
        if (piece.place.content > covered) {
            break;
        }
        covered = piece.place.content + piece.block.Size();
    }
    if (covered < to) {
        GiveUp("its block list has a gap", true);
        return false;
    }

    // The part of a piece this read wants: from where in the block, how much, and where it goes.
    struct Part {
        u64 skip;
        std::size_t count;
        u8* out;
    };
    const auto part_of = [&](const Piece& piece) {
        const u64 start = std::max(from, piece.place.content);
        const u64 stop = std::min(to, piece.place.content + piece.block.Size());
        return Part{start - piece.place.content, static_cast<std::size_t>(stop - start), data + (start - from)};
    };
    std::vector<const Piece*> raw;
    std::vector<const Piece*> compressed;
    for (const Piece& piece : pieces) {
        switch (piece.block.Kind()) {
        case Type::Raw:
            raw.push_back(&piece);
            break;
        case Type::Compressed:
            compressed.push_back(&piece);
            break;
        case Type::Rle: {
            const Part part = part_of(piece);
            std::memset(part.out, static_cast<int>(piece.block.extra), part.count);
            break;
        }
        }
    }

    // Raw blocks: from the container, neighbours in one call, the headers between them compared with the list.
    const auto body = [](const Piece& piece) { return piece.place.header + BlockHeader; };
    for (std::size_t i = 0; i < raw.size();) {
        const Part first = part_of(*raw[i]);
        const u64 low = body(*raw[i]) + first.skip;
        u64 high = low + first.count;
        std::size_t last = i + 1;
        for (; last < raw.size() && body(*raw[last]) - high <= JoinGap; ++last) {
            high = body(*raw[last]) + part_of(*raw[last]).count;  // (only the read's first piece may start late)
        }
        if (last == i + 1) {
            if (!ReadBacking(backing, first.out, first.count, extent_offset + low)) {
                short_read = true;
                return true;
            }
        } else {
            scratch.resize(static_cast<std::size_t>(high - low));
            if (!ReadBacking(backing, scratch.data(), scratch.size(), extent_offset + low)) {
                short_read = true;
                return true;
            }
            for (std::size_t k = i; k < last; ++k) {
                const Piece& piece = *raw[k];
                if (k != i && Le24(scratch.data() + (piece.place.header - low)) >> 1 != piece.block.Size() << 2) {
                    GiveUp(fmt::format("the block at byte {} is not the listed one", piece.place.header), true);
                    return false;
                }
                const Part part = part_of(piece);
                std::memcpy(part.out, scratch.data() + (body(piece) + part.skip - low), part.count);
            }
        }
        i = last;
    }

    // Compressed blocks: they follow each other in the side store. Whole ones, for their hashes.
    if (!compressed.empty()) {
        const u64 low = compressed.front()->place.side;
        const u64 high = compressed.back()->place.side + compressed.back()->block.Size();
        scratch.resize(static_cast<std::size_t>(high - low));
        if (!ReadSide(scratch.data(), scratch.size(), low)) {
            GiveUp("its side store cannot be read", true);
            return false;
        }
        for (const Piece* const piece : compressed) {
            const u8* const bytes = scratch.data() + (piece->place.side - low);
            if (HashOf(bytes, piece->block.Size()) != piece->hash) {
                GiveUp("its side store is damaged", true);
                return false;
            }
            const Part part = part_of(*piece);
            std::memcpy(part.out, bytes + part.skip, part.count);
        }
    }
    return true;
}

} // namespace FileSys
