// SPDX-License-Identifier: GPL-3.0-or-later
// A compressed file any part of which can be read: zstd frames of 256 KiB each, then their sizes, in zstd's own
// "seekable format" (a skippable frame at the end). So `zstd -d` on a PC gives the file back as well. Each frame
// carries a checksum: damaged data is an error, never wrong bytes.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <zstd.h>

namespace Eden::Packed {

inline constexpr std::size_t kFrame = 256u << 10;
inline constexpr std::uint32_t kTableMagic = 0x184D2A5E, kSeekMagic = 0x8F92EAB1;
inline constexpr std::size_t kTableEnds = 8 + 9; // the skippable frame's header, and the table's footer

// Reads `size` bytes at `offset`; false when they cannot all be read.
using ReadAt = std::function<bool(void*, std::size_t, std::uint64_t)>;
using Write = std::function<bool(const void*, std::size_t)>;

struct FreeC { void operator()(ZSTD_CCtx* c) const { ZSTD_freeCCtx(c); } };
struct FreeD { void operator()(ZSTD_DCtx* d) const { ZSTD_freeDCtx(d); } };

// Compresses frame by frame; Finish writes the table.
class Writer {
public:
    explicit Writer(int level) : context_(ZSTD_createCCtx()), out_(ZSTD_compressBound(kFrame)) {
        if (!context_) return;
        ZSTD_CCtx_setParameter(context_.get(), ZSTD_c_compressionLevel, level);
        ZSTD_CCtx_setParameter(context_.get(), ZSTD_c_checksumFlag, 1);
    }
    // One frame's bytes (kFrame of them, fewer only for the last). Its compressed size; 0: it failed.
    std::size_t Frame(const void* data, std::size_t size, const Write& write) {
        if (!context_) return 0;
        const std::size_t made = ZSTD_compress2(context_.get(), out_.data(), out_.size(), data, size);
        if (ZSTD_isError(made) || (write && !write(out_.data(), made))) return 0;
        table_.push_back({static_cast<std::uint32_t>(made), static_cast<std::uint32_t>(size)});
        return made;
    }
    bool Finish(const Write& write) {
        std::vector<char> tail;
        const auto put = [&](std::uint32_t value) {
            const char* from = reinterpret_cast<const char*>(&value);
            tail.insert(tail.end(), from, from + 4);
        };
        put(kTableMagic);
        put(static_cast<std::uint32_t>(table_.size() * 8 + 9));
        for (const auto& [packed, real] : table_) put(packed), put(real);
        put(static_cast<std::uint32_t>(table_.size()));
        tail.push_back(0); // no checksums in the table: the frames have theirs
        put(kSeekMagic);
        table_.clear();
        return write(tail.data(), tail.size());
    }

private:
    std::unique_ptr<ZSTD_CCtx, FreeC> context_;
    std::vector<char> out_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> table_;
};

// The decoded frames read last, of all files together, and the decoders. Safe from several threads.
class Cache {
public:
    using Bytes = std::shared_ptr<std::vector<unsigned char>>;
    static constexpr std::size_t kFrames = 32; // 8 MiB

    static Cache& Shared() {
        static Cache cache;
        return cache;
    }
    Bytes Find(std::uint64_t file, std::uint32_t frame) {
        const std::lock_guard lock(mutex_);
        for (auto at = kept_.begin(); at != kept_.end(); ++at)
            if (at->file == file && at->frame == frame) {
                kept_.splice(kept_.begin(), kept_, at);
                return at->bytes;
            }
        return {};
    }
    void Keep(std::uint64_t file, std::uint32_t frame, Bytes bytes) {
        Bytes out; // freed after the lock
        const std::lock_guard lock(mutex_);
        kept_.push_front({file, frame, std::move(bytes)});
        if (kept_.size() <= kFrames) return;
        out = std::move(kept_.back().bytes);
        kept_.pop_back();
    }
    bool Decode(void* out, std::size_t real, const void* in, std::size_t packed) {
        std::unique_ptr<ZSTD_DCtx, FreeD> context;
        {
            const std::lock_guard lock(mutex_);
            if (!decoders_.empty()) {
                context = std::move(decoders_.back());
                decoders_.pop_back();
            }
        }
        if (!context) context.reset(ZSTD_createDCtx());
        if (!context) return false;
        const bool whole = ZSTD_decompressDCtx(context.get(), out, real, in, packed) == real;
        const std::lock_guard lock(mutex_);
        if (decoders_.size() < 8) decoders_.push_back(std::move(context));
        return whole;
    }
    std::uint64_t NewFile() {
        const std::lock_guard lock(mutex_);
        return ++files_;
    }

private:
    struct Kept {
        std::uint64_t file;
        std::uint32_t frame;
        Bytes bytes;
    };
    std::mutex mutex_;
    std::list<Kept> kept_;
    std::vector<std::unique_ptr<ZSTD_DCtx, FreeD>> decoders_;
    std::uint64_t files_ = 0;
};

// Reads such a file. Nothing is read before the first Read; Read may be called from several threads.
class Reader {
public:
    // stored: the compressed file's size; real: what its name says it holds.
    Reader(ReadAt read, std::uint64_t stored, std::uint64_t real) : read_(std::move(read)), stored_(stored), real_(real) {}

    std::uint64_t size() const { return real_; }
    // How many bytes were read: fewer than asked at the end, and up to the damage in a damaged file.
    std::size_t Read(void* data, std::size_t size, std::uint64_t offset) {
        if (offset >= real_ || size == 0 || !Open()) return 0;
        size = static_cast<std::size_t>(std::min<std::uint64_t>(size, real_ - offset));
        auto* out = static_cast<unsigned char*>(data);
        std::size_t done = 0;
        while (done < size) {
            const std::uint64_t at = offset + done;
            const auto frame = static_cast<std::uint32_t>(at / kFrame);
            const std::size_t skip = static_cast<std::size_t>(at % kFrame), real = RealSize(frame);
            const std::size_t now = std::min(size - done, real - skip);
            if (skip == 0 && now == real && real == kFrame) { // a whole frame: straight to where it goes
                if (!Unpack(frame, out + done)) return done;
            } else {
                Cache::Bytes bytes = Cache::Shared().Find(id_, frame);
                if (!bytes) {
                    bytes = std::make_shared<std::vector<unsigned char>>(real);
                    if (!Unpack(frame, bytes->data())) return done;
                    Cache::Shared().Keep(id_, frame, bytes);
                }
                std::memcpy(out + done, bytes->data() + skip, now);
            }
            done += now;
        }
        return done;
    }
    // Whether its table is whole and holds what the name says.
    bool Open() {
        const std::lock_guard lock(mutex_);
        if (state_ == 0) state_ = Load() ? 1 : 2;
        return state_ == 1;
    }

private:
    std::size_t RealSize(std::uint32_t frame) const {
        return static_cast<std::size_t>(std::min<std::uint64_t>(kFrame, real_ - std::uint64_t{frame} * kFrame));
    }
    bool Unpack(std::uint32_t frame, void* out) {
        const std::uint64_t from = places_[frame];
        std::vector<char> packed(static_cast<std::size_t>(places_[frame + 1] - from));
        return read_(packed.data(), packed.size(), from) &&
               Cache::Shared().Decode(out, RealSize(frame), packed.data(), packed.size());
    }
    bool Load() {
        if (real_ == 0) return false;
        const std::uint64_t frames = (real_ - 1) / kFrame + 1;
        const std::uint64_t table = frames * 8 + kTableEnds;
        if (frames > std::numeric_limits<std::uint32_t>::max() / 8 || stored_ < table) return false;
        std::vector<std::uint32_t> words(static_cast<std::size_t>(frames * 2 + 2));
        std::array<unsigned char, 9> foot{};
        if (!read_(words.data(), words.size() * 4, stored_ - table) || !read_(foot.data(), foot.size(), stored_ - foot.size())) return false;
        std::uint32_t count = 0, magic = 0;
        std::memcpy(&count, foot.data(), 4);
        std::memcpy(&magic, foot.data() + 5, 4);
        if (words[0] != kTableMagic || words[1] != table - 8 || count != frames || foot[4] != 0 || magic != kSeekMagic) return false;
        places_.assign(1, 0);
        places_.reserve(static_cast<std::size_t>(frames + 1));
        for (std::uint32_t i = 0; i < frames; ++i) {
            const std::uint32_t packed = words[2 + i * 2];
            if (packed == 0 || packed > ZSTD_compressBound(kFrame) || words[3 + i * 2] != RealSize(i)) return false;
            places_.push_back(places_.back() + packed);
        }
        return places_.back() == stored_ - table;
    }

    ReadAt read_;
    const std::uint64_t stored_, real_, id_ = Cache::Shared().NewFile();
    std::mutex mutex_;
    int state_ = 0; // 0: its table not read yet, 1: whole, 2: damaged
    std::vector<std::uint64_t> places_; // where each frame begins, and the last one's end
};

} // namespace Eden::Packed
