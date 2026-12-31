// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Shader {

/// EglantinePS5: the memory of a translation's short-lived containers. A translation made tens of
/// thousands of small heap blocks (map and set nodes, a vector per declaration) and freed them
/// again, one at a time, and on the console nearly all of its time went to the heap (a racing
/// game, sampled: 98% of the translating threads' samples under malloc and free).
///
/// While a Scope is alive on a thread, ScratchAllocator takes its blocks from chunks this thread
/// owns: a freed block goes on a list by size and is handed out again, and the chunks go back to
/// the heap all at once when the outermost Scope ends. Without a Scope (GPU emulation's pipeline
/// builds, the offline tools) the allocator is the heap's. The containers below behave as the
/// standard ones do (same hashing, same growth, same iteration order), so a translation's result
/// does not depend on where their memory comes from.
///
/// A container using the allocator must not outlive the Scope it was filled in, nor move to
/// another thread. One that does is noticed when the Scope ends (blocks still out): the chunks
/// are then kept for good instead of freed, so its memory stays valid.
class ScratchArena {
public:
    class Scope {
    public:
        Scope() noexcept;
        ~Scope();

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    };

    [[nodiscard]] static void* Allocate(size_t bytes);
    static void Deallocate(void* block, size_t bytes) noexcept;

    /// Bytes of chunks this thread took from the heap for its scopes, in all (a measurement)
    [[nodiscard]] static size_t ThreadChunkBytes() noexcept;

    /// (early-translate, a measurement) Where a translation's time goes on this thread: its
    /// phases, and the blocks the heap itself served while a Scope was alive (chunks, and
    /// blocks over the arena's limit). The caller clears the record before a translation and
    /// reads it after (vk_nvn_direct_shaders.cpp logs a large translation's).
    enum class Phase : unsigned { Flow, Structure, Ssa, ConstantPropagation, GlobalMemory, Texture, OtherPasses, Emit, Count };
    struct Stats {
        uint64_t phase_ns[static_cast<unsigned>(Phase::Count)];
        uint64_t heap_blocks, heap_bytes, heap_ns, free_ns, chunk_bytes;
        uint64_t predicate_ifs;  ///< PredicateSelectPass changed the program: its Ifs (0: it did not)
    };
    [[nodiscard]] static Stats& ThreadStats() noexcept;

    /// The most this thread's next scopes may take from the heap in all (Stats::heap_bytes; 0: no
    /// limit): the allocation over it throws, and the translation fails. For a translation made
    /// ahead, which must not take the memory from the game (nvn_direct_shader_source::scratch_limit)
    static void SetThreadLimit(size_t bytes) noexcept;
    class PhaseTimer {
    public:
        explicit PhaseTimer(Phase phase_) noexcept
            : phase{phase_}, begin{std::chrono::steady_clock::now()} {}
        ~PhaseTimer() {
            ThreadStats().phase_ns[static_cast<unsigned>(phase)] += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - begin).count());
        }
        PhaseTimer(const PhaseTimer&) = delete;
        PhaseTimer& operator=(const PhaseTimer&) = delete;

    private:
        Phase phase;
        std::chrono::steady_clock::time_point begin;
    };
};

template <typename T>
struct ScratchAllocator {
    using value_type = T;
    using is_always_equal = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;

    ScratchAllocator() noexcept = default;
    template <typename U>
    ScratchAllocator(const ScratchAllocator<U>&) noexcept {}

    [[nodiscard]] T* allocate(size_t count) {
        static_assert(alignof(T) <= 16);
        return static_cast<T*>(ScratchArena::Allocate(count * sizeof(T)));
    }
    void deallocate(T* block, size_t count) noexcept {
        ScratchArena::Deallocate(block, count * sizeof(T));
    }

    template <typename U>
    bool operator==(const ScratchAllocator<U>&) const noexcept {
        return true;
    }
};

template <typename T>
using ScratchVector = std::vector<T, ScratchAllocator<T>>;
template <typename T>
using ScratchDeque = std::deque<T, ScratchAllocator<T>>;
template <typename Key, typename T, typename Compare = std::less<Key>>
using ScratchMap = std::map<Key, T, Compare, ScratchAllocator<std::pair<const Key, T>>>;
template <typename Key, typename Compare = std::less<Key>>
using ScratchSet = std::set<Key, Compare, ScratchAllocator<Key>>;
template <typename Key, typename T, typename Hash = std::hash<Key>,
          typename Equal = std::equal_to<Key>>
using ScratchUnorderedMap =
    std::unordered_map<Key, T, Hash, Equal, ScratchAllocator<std::pair<const Key, T>>>;
template <typename Key, typename Hash = std::hash<Key>, typename Equal = std::equal_to<Key>>
using ScratchUnorderedSet = std::unordered_set<Key, Hash, Equal, ScratchAllocator<Key>>;

} // namespace Shader
