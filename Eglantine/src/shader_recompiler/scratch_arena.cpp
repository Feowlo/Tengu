// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <new>

#include "common/logging.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/scratch_arena.h"

namespace Shader {
namespace {

// Blocks up to SMALL_LIMIT bytes have a list for every 16 bytes, larger ones one for every power
// of two; from the huge limit on a block is the heap's own.
//
// (early-translate) That limit is 256 KiB, "a few a translation at most": true of the median
// stage, not of the largest. A translation of ~220k SPIR-V words (a racing game's largest
// vertex shaders; measured on a fixture's body repeated) asks for ~170 such blocks, 56 MiB of
// the 58 it asks the heap for: the IR block pool's chunks (32 blocks of 12 KiB, ~360 KiB each:
// ~80 of them), the instruction pool's (~1 MiB each), the passes' growing tables. On the
// console each is a request to the heap's shared spaces (heap_arenas.inc: 256 KiB and more is
// never a thread arena's), from a worker at the lowest priority. What they cost there is not
// known: ScratchArena::Stats counts them and their time for the large translations' log line.
// EDEN_RC_SCRATCH_HUGE_KB=N (read once; default 256: as before; at most 65536): blocks under
// N KiB are the arena's too, those over 256 KiB with a list for every quarter step of a power
// of two (a pool chunk of 360 KiB takes 384, not 512) and cut from chunks of their own
// (BIG_CHUNK, 8 MiB, or the block's size when it is larger), so the chunk being filled keeps
// its room for the small blocks: ~10 requests to the heap for such a translation, and a freed
// large block (a table's size before it grew) is handed out again. Not the default: on Linux
// it gains nothing (the time is the fresh pages', 29 ms against 20 with glibc keeping its
// memory, whichever way they are asked for), and a stage of 47k words takes 16 MiB of chunks
// for 9 MiB of blocks. Where the memory comes from changes no result (the same SPIR-V for the
// fixtures with 8192; EDEN_RC_SCRATCH=2 checks the arena against the heap).
constexpr size_t GRANULE = 16;
constexpr size_t SMALL_LIMIT = 512;
constexpr size_t SMALL_CLASSES = SMALL_LIMIT / GRANULE + 1;
constexpr size_t POWER_LIMIT = size_t{256} << 10; // below: a list for every power of two
constexpr size_t POWER_CLASSES = 9;               // 1 KiB .. 256 KiB
constexpr size_t QUARTER_CLASSES = 4 * 9;         // 256 KiB .. 64 MiB in quarter steps
constexpr size_t LARGE_CLASSES = POWER_CLASSES + QUARTER_CLASSES;
const size_t HUGE_LIMIT = [] {
    const char* const setting{std::getenv("EDEN_RC_SCRATCH_HUGE_KB")};
    const long kib{setting != nullptr ? std::atol(setting) : 256};
    return static_cast<size_t>(kib < 256 ? 256 : kib > 65536 ? 65536 : kib) << 10;
}();
// The first chunk stays under what the console's heap serves from the thread's own arena
// (heap_arenas.inc EDEN_HEAP_SMALL_REQUEST, 256 KiB); later ones double up to MAX_CHUNK.
constexpr size_t FIRST_CHUNK = size_t{128} << 10;
constexpr size_t MAX_CHUNK = size_t{4} << 20;
constexpr size_t BIG_CHUNK = size_t{8} << 20;

struct Chunk {
    Chunk* next;
    size_t size; // with this header
};
constexpr size_t CHUNK_HEADER = (sizeof(Chunk) + GRANULE - 1) & ~(GRANULE - 1);

struct FreeBlock {
    FreeBlock* next;
};

// Trivially constructible and destructible: no thread-exit hook; a thread's chunks are gone when
// its outermost scope ends.
struct State {
    unsigned depth;
    bool reported;
    Chunk* chunks;
    Chunk* big; // (early-translate) the large blocks' chunks
    char* big_cursor;
    char* big_end;
    char* cursor;
    char* end;
    size_t next_chunk;
    size_t live;
    size_t chunk_bytes;
    std::array<FreeBlock*, SMALL_CLASSES> small;
    std::array<FreeBlock*, LARGE_CLASSES> large;
};

thread_local State state;
thread_local ScratchArena::Stats stats;
thread_local size_t limit; // (SetThreadLimit)

void CheckLimit(size_t bytes) {
    if (limit != 0 && stats.heap_bytes + bytes > limit) {
        throw RuntimeError("over {} MiB of scratch memory", limit >> 20);
    }
}

uint64_t NowNs() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

/// The heap's own block for a scope (a chunk, a block over the limit), counted
void* HeapBlock(size_t bytes) {
    CheckLimit(bytes);
    const uint64_t begin{NowNs()};
    void* const block{std::malloc(bytes)};
    if (block == nullptr) {
        throw std::bad_alloc{};
    }
    ++stats.heap_blocks;
    stats.heap_bytes += bytes;
    stats.heap_ns += NowNs() - begin;
    return block;
}

/// The size a request is served with and the list it belongs to (small: bytes / 16)
struct SizeClass {
    size_t bytes;
    FreeBlock** list;
};

SizeClass ClassOf(State& self, size_t bytes) noexcept {
    if (bytes <= SMALL_LIMIT) {
        const size_t rounded{bytes == 0 ? GRANULE : (bytes + GRANULE - 1) & ~(GRANULE - 1)};
        return {rounded, &self.small[rounded / GRANULE]};
    }
    if (bytes < POWER_LIMIT) {
        const size_t rounded{std::bit_ceil(bytes)};
        return {rounded, &self.large[static_cast<size_t>(std::countr_zero(rounded)) - 10]};
    }
    // Quarter steps: 2^n * (4 + k) / 4 for k in 0..3, the smallest one holding the request
    const size_t log{static_cast<size_t>(std::bit_width(bytes)) - 1};
    const size_t step{size_t{1} << (log - 2)};
    const size_t rounded{(bytes + step - 1) & ~(step - 1)};
    const size_t rounded_log{static_cast<size_t>(std::bit_width(rounded)) - 1};
    const size_t quarter{(rounded >> (rounded_log - 2)) & 3};
    return {rounded, &self.large[POWER_CLASSES + (rounded_log - 18) * 4 + quarter]};
}

/// big: a block of a large list (its served size over POWER_LIMIT), which lies in the large
/// blocks' chunks; the others lie in the chunks filled one after another (a few a translation
/// of each kind)
bool Owns(const State& self, const void* block, bool big) noexcept {
    const auto address{reinterpret_cast<uintptr_t>(block)};
    for (const Chunk* chunk = big ? self.big : self.chunks; chunk != nullptr; chunk = chunk->next) {
        const auto begin{reinterpret_cast<uintptr_t>(chunk)};
        if (address - begin < chunk->size) {
            return true;
        }
    }
    return false;
}

void* Bump(State& self, size_t bytes) {
    if (bytes > POWER_LIMIT) {
        // A large block, from the large blocks' own chunks: the chunk being filled with small
        // blocks keeps its room
        if (static_cast<size_t>(self.big_end - self.big_cursor) < bytes) {
            const size_t size{(std::max)(BIG_CHUNK, bytes + CHUNK_HEADER)};
            auto* const chunk{static_cast<Chunk*>(HeapBlock(size))};
            chunk->size = size;
            chunk->next = self.big;
            self.big = chunk;
            self.chunk_bytes += size;
            stats.chunk_bytes += size;
            if (size - CHUNK_HEADER - bytes < static_cast<size_t>(self.big_end - self.big_cursor)) {
                // (a block with a chunk of its own: the chunk before has more room left)
                return reinterpret_cast<char*>(chunk) + CHUNK_HEADER;
            }
            self.big_cursor = reinterpret_cast<char*>(chunk) + CHUNK_HEADER;
            self.big_end = reinterpret_cast<char*>(chunk) + size;
        }
        void* const block{self.big_cursor};
        self.big_cursor += bytes;
        return block;
    }
    if (static_cast<size_t>(self.end - self.cursor) < bytes) {
        size_t size{self.next_chunk != 0 ? self.next_chunk : FIRST_CHUNK};
        if (size < bytes + CHUNK_HEADER) {
            size = bytes + CHUNK_HEADER;
        }
        auto* const chunk{static_cast<Chunk*>(HeapBlock(size))};
        chunk->next = self.chunks;
        chunk->size = size;
        self.chunks = chunk;
        self.chunk_bytes += size;
        stats.chunk_bytes += size;
        self.cursor = reinterpret_cast<char*>(chunk) + CHUNK_HEADER;
        self.end = reinterpret_cast<char*>(chunk) + size;
        if (self.next_chunk < MAX_CHUNK) {
            self.next_chunk = (self.next_chunk != 0 ? self.next_chunk : FIRST_CHUNK) * 2;
        }
    }
    void* const block{self.cursor};
    self.cursor += bytes;
    return block;
}

} // Anonymous namespace

ScratchArena::Scope::Scope() noexcept {
    ++state.depth;
}

ScratchArena::Scope::~Scope() {
    State& self{state};
    if (--self.depth != 0) {
        return;
    }
    if (self.live != 0) {
        // A container outlived its scope: its blocks must stay valid, so nothing is given back
        // (the next scope goes on in the same chunks).
        if (!self.reported) {
            self.reported = true;
            LOG_ERROR(Shader, "Scratch arena: {} blocks still in use at the end of a translation; "
                              "this thread's chunks are kept",
                      self.live);
        }
        return;
    }
    const uint64_t begin{NowNs()};
    for (Chunk* list : {self.chunks, self.big}) {
        for (Chunk* chunk = list; chunk != nullptr;) {
            Chunk* const next{chunk->next};
            std::free(chunk);
            chunk = next;
        }
    }
    stats.free_ns += NowNs() - begin;
    self.chunks = nullptr;
    self.big = nullptr;
    self.big_cursor = nullptr;
    self.big_end = nullptr;
    self.cursor = nullptr;
    self.end = nullptr;
    self.next_chunk = 0;
    self.small.fill(nullptr);
    self.large.fill(nullptr);
}

void* ScratchArena::Allocate(size_t bytes) {
    State& self{state};
    if (self.depth == 0) {
        return ::operator new(bytes);
    }
    if (bytes >= HUGE_LIMIT) {
        CheckLimit(bytes);
        const uint64_t begin{NowNs()};
        void* const block{::operator new(bytes)};
        ++stats.heap_blocks;
        stats.heap_bytes += bytes;
        stats.heap_ns += NowNs() - begin;
        return block;
    }
    const SizeClass size_class{ClassOf(self, bytes)};
    void* block{*size_class.list};
    if (block != nullptr) {
        *size_class.list = static_cast<FreeBlock*>(block)->next;
    } else {
        block = Bump(self, size_class.bytes);
    }
    ++self.live;
    return block;
}

void ScratchArena::Deallocate(void* block, size_t bytes) noexcept {
    if (block == nullptr) {
        return;
    }
    State& self{state};
    if (bytes >= HUGE_LIMIT) {
        const uint64_t begin{self.depth != 0 ? NowNs() : 0};
        ::operator delete(block);
        if (self.depth != 0) {
            stats.free_ns += NowNs() - begin;
        }
        return;
    }
    if (self.chunks == nullptr && self.big == nullptr) {
        ::operator delete(block);
        return;
    }
    const SizeClass size_class{ClassOf(self, bytes)};
    if (!Owns(self, block, size_class.bytes > POWER_LIMIT)) {
        ::operator delete(block);
        return;
    }
    auto* const free_block{static_cast<FreeBlock*>(block)};
    free_block->next = *size_class.list;
    *size_class.list = free_block;
    --self.live;
}

size_t ScratchArena::ThreadChunkBytes() noexcept {
    return state.chunk_bytes;
}

ScratchArena::Stats& ScratchArena::ThreadStats() noexcept {
    return stats;
}

void ScratchArena::SetThreadLimit(size_t bytes) noexcept {
    limit = bytes;
}

} // namespace Shader
