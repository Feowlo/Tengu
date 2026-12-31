// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "common/fs/file.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys {

// (EglantinePS5) Random access into one long zstd frame that is mostly raw blocks (EDEN_NUP_BLOCKS).
//
// A packer that finds nothing to compress stores a block as it is: its bytes lie in the container behind a 3-byte
// header. A tennis game's RomFS (7.6 GiB in one frame) is such a file: 97% of the blocks at its start are raw.
// Those need no decoding, only to be found. So the frame is gone through once, start to end:
//  - zstd itself decodes it (ZSTD_decompressContinue, block by block, with the window, the entropy tables, the repeat
//    offsets and the checks of a normal decode), so what a compressed block holds never depends on code of our own;
//  - of each block its type and sizes are noted (8 bytes), and what the compressed ones decode to goes to a side store;
//  - nothing else is written: a read then takes raw blocks from the container and compressed ones from the side store.
// The pass reads the whole extent: the blocks are small there (8 KiB on average), so reading only their headers would be
// about a million small reads, slower than one sequential one.
// Reads up to where the pass has come are served while it goes on. Its bytes are checked against the member's SHA-256
// as they go by, and the side store with the block list behind it (one file) is kept for later launches only when they
// match. Each compressed block has a hash in the list, checked when it is read, and the raw blocks' headers a read
// passes over are compared with the list.
// Whatever does not fit (a side store over its bound, damage, no room) ends it: Read then says so, and the caller
// decodes the member as a stream, as before.
class NupBlocks : public std::enable_shared_from_this<NupBlocks> {
public:
    struct Options {
        std::string name;                ///< for the log
        std::array<u8, 0x20> sha256{};   ///< of the decoded member; zero: not recorded
        u64 window{};                    ///< the frame's
        std::filesystem::path work;      ///< the side store while it is written
        std::filesystem::path kept;      ///< where it is kept
        bool keep{};                     ///< whether it is (else `work` is a temporary file)
        unsigned side_percent = 25;      ///< the side store's bound, of the member's size
        unsigned readers = 3;            ///< threads reading the container ahead of the decoder
        std::function<bool()> wanted;    ///< false: nobody has the member open any more, the pass stops
        std::function<void()> on_kept;   ///< called after a side store was kept
    };

    /// The largest window whose member is read this way (the pass holds it in memory).
    static constexpr u64 MaxWindow = 32ULL << 20;

    NupBlocks(VirtualFile backing, u64 extent_offset, u64 extent_size, u64 size, Options options);
    ~NupBlocks();

    /// Reads [offset, offset + length), which lies in the member. Waits for the pass where it has not come that far.
    /// The bytes read (0: the container could not be read); nothing when the member cannot be read this way.
    std::optional<std::size_t> Read(u8* data, std::size_t length, u64 offset);

private:
    /// Stopping: the pass found nobody has the member open, and is clearing up; a read then waits and starts another.
    enum class State { Idle, Building, Stopping, Ready, Unusable };
    enum class Type : u32 { Raw = 0, Rle = 1, Compressed = 2 };

    struct Block {
        u32 type_size{};  ///< type << 30 | the bytes it decodes to
        u32 extra{};      ///< Compressed: its bytes in the container. Rle: the byte it repeats.

        Type Kind() const {
            return static_cast<Type>(type_size >> 30);
        }
        u32 Size() const {
            return type_size & 0x3FFFFFFF;
        }
        /// Its bytes in the container after its header.
        u32 Stored() const {
            return Kind() == Type::Raw ? Size() : Kind() == Type::Rle ? 1 : extra;
        }
    };
    static_assert(sizeof(Block) == 8);

    /// Where a block starts: in the member, in the extent (its header) and in the side store; and its hash's number.
    struct Place {
        u64 content{};
        u64 header{};
        u64 side{};
        u64 hash{};

        void Pass(const Block& block);
    };
    static constexpr std::size_t PlaceEvery = 64;

    struct Piece {
        Block block;
        Place place;
        u32 hash{};
    };

    struct SideChunk {
        u64 at{};
        std::size_t size{};
        std::unique_ptr<u8[]> bytes;
    };

    struct Trailer;
    class ReadAhead;

    // The block list
    void Append(const std::vector<Block>& more, const std::vector<u32>& more_hashes);
    std::vector<Piece> Find(u64 from, u64 to) const;

    // The side store and its file
    bool OpenSide();
    bool AddSide(const u8* data, std::size_t length);
    bool ReadSide(u8* data, std::size_t length, u64 at);
    void WriteSide();
    bool SaveList();
    bool Load();
    bool Adopt(const Trailer& trailer, const std::vector<u8>& list);

    // The pass
    void Start();
    void Build();
    State Pass(std::string& why);
    bool Publish(u64 content);
    bool StopIfUnwanted();
    void Clear();
    void GiveUp(const std::string& why, bool remove_kept);

    /// Reads [from, to), a part of a read. False when the member turned out not to be readable this way.
    bool ReadPart(u8* data, u64 from, u64 to, bool& short_read);

    const VirtualFile backing;
    const u64 extent_offset;
    const u64 extent_size;
    const u64 size;
    const Options options;

    std::mutex mutex;
    std::condition_variable moved;
    State state = State::Idle;
    u64 front{};  ///< reads are served up to here
    std::atomic<unsigned> waiting{0};

    mutable std::shared_mutex list_mutex;
    std::vector<Block> blocks;
    std::vector<u32> hashes;    ///< of the compressed blocks' decoded bytes, in order
    std::vector<Place> places;  ///< of every PlaceEvery-th block
    Place end;                  ///< past the last block

    std::mutex side_mutex;
    std::condition_variable side_moved;
    std::deque<std::shared_ptr<SideChunk>> side_chunks;  ///< not in the file yet
    u64 side_size{};
    u64 side_written{};
    bool side_closed{};  ///< nothing is added any more
    bool side_failed{};

    std::shared_mutex file_mutex;  ///< exclusive: opened, closed, renamed
    Common::FS::IOFile file;
    std::filesystem::path path;  ///< removed with this object; empty once kept or unlinked
};

} // namespace FileSys
