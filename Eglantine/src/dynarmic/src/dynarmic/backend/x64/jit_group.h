// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: compiled A64 blocks shared by the JITs of one guest process.
//
// Every guest core keeps its own JIT (Jit::Impl), emitter and code region, and compiles into its
// own region in parallel with the other cores; the blocks are published here by location and any
// core runs any core's blocks. Generated code therefore reads everything that belongs to one core
// (callbacks, TPIDR registers, exclusive-monitor slots, fast dispatch table, JIT object) through
// the JIT state register instead of embedding it (a64_jitstate.h eden_* fields, callback.cpp).
//
// A direct branch to another block is a site whose 32-bit displacement (or, for return stack
// pushes, 64-bit immediate) is naturally aligned: linking it when the destination is compiled
// and unlinking it when the destination is invalidated are single atomic stores through the
// region's writable view, safe while other cores execute the site. An unlinked site targets a
// stub that stores the destination PC and returns to the dispatcher.
//
// All members are guarded by `mutex` except the clear protocol's atomics (see a64_interface.cpp).
//
// Precompilation: `history` lists every location published, in order and across clears: the block
// list a later session compiles ahead of the game (headless/jit_list.h). A host thread that is no
// guest core compiles such a block into a member's region through `precompile` (jit_impl.inc,
// EdenPrecompile); `precompile_mutex` keeps the members alive while it does.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <boost/icl/interval_set.hpp>

#include "common/common_types.h"
#include "common/container/unordered_map.h"
#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/x64/split_map.h"
#include "dynarmic/ir/location_descriptor.h"

namespace Dynarmic::Backend::X64 {

// Guards a group's maps. Critical sections are short (a lookup, or registering one block) and
// the guest cores run on dedicated host CPUs, so waiters spin instead of sleeping in the kernel.
// Not for good (EglantinePS5): the threads that compile ahead take it too, at a low priority on CPUs
// shared with others, and one that lost its CPU with the lock held gets none back from a waiter of
// a higher or the same priority until that one sleeps; a yield does not let it in.
class JitGroupLock {
public:
    void lock() noexcept {
        for (unsigned spins = 0;;) {
            if (!locked.exchange(true, std::memory_order_acquire))
                return;
            while (locked.load(std::memory_order_relaxed)) {
                if (++spins < 4096)
                    __builtin_ia32_pause();
                else
                    std::this_thread::sleep_for(std::chrono::microseconds{50});
            }
        }
    }
    bool try_lock() noexcept {
        return !locked.load(std::memory_order_relaxed) && !locked.exchange(true, std::memory_order_acquire);
    }
    void unlock() noexcept {
        locked.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> locked{false};
};

class JitGroup {
public:
    struct Block {
        const void* entrypoint;
        std::size_t size;
        // The 8 bytes before the entry, in the region's writable view, when they hold the
        // block's location descriptor for the indirect branch cache (a64_emit_x64.cpp).
        u64* header = nullptr;
    };
    // Location descriptor no block has (a PC is a multiple of 4): an invalidated block's header.
    static constexpr u64 dead_header = ~u64(0);
    // An invalidated block answers no indirect branch cache slot any more: one atomic store,
    // seen by every core, while the block's code stays in place.
    static void Kill(const Block& block) {
        if (block.header)
            __atomic_store_n(block.header, dead_header, __ATOMIC_RELEASE);
    }
    enum class SiteKind : u8 {
        Rel32At2,  // jz/jg rel32: 0F 8x rel32
        Rel32At1,  // jmp rel32: E9 rel32
        Imm64At2,  // mov rcx, imm64: 48 B9 imm64
    };
    struct Site {
        const u8* code;      // executable address of the instruction
        u8* write;           // the same bytes in the region's writable view
        const u8* unlinked;  // destination while the target block is not compiled
        SiteKind kind;
    };
    // A site emitted (unlinked) in a block that is not registered yet, with its target.
    struct PendingSite {
        IR::LocationDescriptor target;
        Site site;
    };

    JitGroupLock mutex;
    // Links left unlinked because the target was out of rel32 reach (development report).
    static inline std::atomic<unsigned long long> far_links{0};

    const Block* Find(IR::LocationDescriptor location) const {
        return blocks.Find(location);
    }

    // Points a site at `target`, or at its unlinked destination when `target` is null or out of
    // rel32 reach.
    static void Link(const Site& site, const void* target) {
        const u8* destination = static_cast<const u8*>(target);
        switch (site.kind) {
        case SiteKind::Rel32At2:
        case SiteKind::Rel32At1: {
            const std::size_t opcode = site.kind == SiteKind::Rel32At2 ? 2 : 1;
            const auto displacement = [&](const u8* to) {
                return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(to)) -
                       static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(site.code + opcode + 4));
            };
            std::int64_t value = destination ? displacement(destination) : 0;
            if (destination && value != static_cast<std::int32_t>(value))
                far_links.fetch_add(1, std::memory_order_relaxed);
            if (!destination || value != static_cast<std::int32_t>(value))
                value = displacement(site.unlinked);
            __atomic_store_n(reinterpret_cast<std::uint32_t*>(site.write + opcode),
                             static_cast<std::uint32_t>(static_cast<std::int32_t>(value)), __ATOMIC_RELEASE);
            break;
        }
        case SiteKind::Imm64At2:
            __atomic_store_n(reinterpret_cast<std::uint64_t*>(site.write + 2),
                             reinterpret_cast<std::uint64_t>(destination ? destination : site.unlinked),
                             __ATOMIC_RELEASE);
            break;
        }
    }

    // Publishes a block compiled for `location` covering guest bytes [first, last]: links its own
    // sites to the blocks already compiled, links every site waiting for it, and returns true.
    // Returns false and leaves `result` at the block another core published first (the new
    // block is then never entered, so its sites are dropped).
    bool Register(IR::LocationDescriptor location, Block block, u64 first, u64 last,
                  const std::vector<PendingSite>& own_sites, Block& result) {
        // (EglantinePS5) The two maps grow by rebuilding themselves, under the group's lock (every core's lookups
        // wait): timed when one is about to (Grown below).
        bool grows = blocks.Full(location) || sites.Full(location);
        for (const PendingSite& pending : own_sites)
            grows |= sites.Full(pending.target);
        if (!grows)
            return RegisterBlock(location, block, first, last, own_sites, result);
        const auto before = std::chrono::steady_clock::now();
        const std::size_t block_slots = blocks.Slots(), site_slots = sites.Slots();
        const bool registered = RegisterBlock(location, block, first, last, own_sites, result);
        if (blocks.Slots() != block_slots || sites.Slots() != site_slots)
            Grown(before, block_slots, site_slots);
        return registered;
    }

    // Room for `entries` blocks (and as many link targets) made at once, so that the maps do not grow while the
    // game runs (EDEN_JIT_GROUP_RESERVE; a64_interface.cpp). Under `mutex`.
    void Reserve(std::size_t entries) {
        blocks.Reserve(entries);
        sites.Reserve(entries);
    }

    // The two maps in parts, each growing by itself (EDEN_JIT_GROUP_SPLIT; split_map.h). Before the first block.
    void Split() {
        blocks.Split();
        sites.Split();
    }
    // Rebuilds of a map or a part of one so far, and the time the group's lock was held for them (the hitch report).
    static inline std::atomic<unsigned long long> grown{0}, grown_ns{0};

private:
    // "EDEN_JIT_GROUP grow": a map of the group was rebuilt larger and that took 1 ms or more (the group's lock was
    // held: any core that looked a block up waited). In the host test (1M blocks registered) the rebuilds at
    // 430,080 entries took 10 ms for each of the two maps and those at 860,160 entries 22 ms each; a session of
    // A racing game has about 430k blocks by the time a race starts.
    void Grown(std::chrono::steady_clock::time_point before, std::size_t block_slots, std::size_t site_slots) const {
        const auto took = std::chrono::steady_clock::now() - before;
        const double ms = std::chrono::duration<double, std::milli>(took).count();
        grown.fetch_add(1, std::memory_order_relaxed);
        grown_ns.fetch_add(static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(took).count()), std::memory_order_relaxed);
        if (ms < 1.0)
            return;  // (the small maps of a session's first blocks)
        std::printf("EDEN_JIT_GROUP grow blocks=%zu slots=%zu->%zu targets=%zu slots=%zu->%zu ms=%.2f mono_ns=%lld\n", blocks.Size(), block_slots,
                    blocks.Slots(), sites.Size(), site_slots, sites.Slots(), ms,
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(before.time_since_epoch()).count()));
        std::fflush(stdout);
    }

    bool RegisterBlock(IR::LocationDescriptor location, Block block, u64 first, u64 last,
                       const std::vector<PendingSite>& own_sites, Block& result) {
        const auto [it, inserted] = blocks.Of(location).try_emplace(location, block);
        result = it->second;
        if (!inserted)
            return false;
        if (history.size() < history_limit)
            history.push_back(location.Value());
        ranges.AddRange(boost::icl::discrete_interval<u64>::closed(first, last), location);
        for (const PendingSite& pending : own_sites) {
            if (const Block* const target = blocks.Find(pending.target))
                Link(pending.site, target->entrypoint);
            AddSite(sites.Of(pending.target)[pending.target], pending.site);
        }
        LinkAll(location, block.entrypoint);
        return true;
    }

    // The sites that target a location: a chain in one pool, the newest first. (EglantinePS5: it was a std::vector for each target, two
    // heap allocations for a block made while every other core that compiles waits for the group's lock, and 24 bytes in a slot of the
    // map, which 4 bytes make cheaper to rebuild as it grows. Each site is linked by itself: their order means nothing.)
    struct SiteNode {
        Site site;
        u32 next;  // its number in the pool plus 1; 0: the last
    };
    static constexpr std::size_t site_chunk = 2048;
    void AddSite(u32& first, const Site& site) {
        if (site_count == site_chunks.size() * site_chunk)
            site_chunks.push_back(std::make_unique_for_overwrite<SiteNode[]>(site_chunk));
        site_chunks[site_count / site_chunk][site_count % site_chunk] = SiteNode{site, first};
        first = static_cast<u32>(++site_count);
    }
    void LinkAll(IR::LocationDescriptor location, const void* target) const {
        const u32* const first = sites.Find(location);
        for (u32 at = first ? *first : 0; at != 0;) {
            const SiteNode& node = site_chunks[(at - 1) / site_chunk][(at - 1) % site_chunk];
            Link(node.site, target);
            at = node.next;
        }
    }

public:

    // Forgets the blocks overlapping `invalid`, unlinks every site that targets them and returns
    // their locations. Their code stays in place (a core may still be executing it) until the
    // next full clear.
    std::vector<u64> Invalidate(const boost::icl::interval_set<u64>& invalid) {
        std::vector<u64> invalidated;
        ++invalidations;
        for (const auto& location : ranges.InvalidateRanges(invalid)) {
            if (const Block* const block = blocks.Find(location))
                Kill(*block);
            if (blocks.Of(location).erase(location) == 0)
                continue;
            invalidated.push_back(location.Value());
            LinkAll(location, nullptr);
        }
        return invalidated;
    }

    // Forgets the block compiled for `location` (a demoted fastmem site's block, whose PC range
    // may no longer find it) and unlinks the sites that target it.
    std::vector<u64> InvalidateLocation(IR::LocationDescriptor location) {
        ++invalidations;
        if (const Block* const block = blocks.Find(location))
            Kill(*block);
        if (blocks.Of(location).erase(location) == 0)
            return {};
        LinkAll(location, nullptr);
        return {location.Value()};
    }

    // With every member quiescent: forget all blocks and sites (their regions are reset too).
    void Clear() {
        ++invalidations;
        blocks.Clear();
        sites.Clear();
        site_chunks.clear();
        site_count = 0;
        ranges.ClearCache();
    }

    // Precompilation (see the top of this file). The functions take a member. From `precompile`,
    // -2 means its region is at the reserve kept for the core's own compilations and -3 that the
    // core is compiling there now (it never waits behind a precompilation that could wait).
    // `invalidations` counts range invalidations and clears: a precompiled block is dropped when
    // one happened while it was compiled, because the precompiler reads guest code the game is
    // not about to run and the game may be mapping it at that moment.
    static constexpr std::size_t history_limit = 4'000'000;
    std::vector<u64> history;
    u64 invalidations = 0;
    int (*precompile)(void* member, u64 location) = nullptr;
    std::size_t (*space)(void* member) = nullptr;
    std::mutex precompile_mutex;

    // Speculation (EDEN_JIT_SPEC; a64_interface.cpp, eden_jit_spec_step): the blocks a newly compiled block can
    // go on to (the targets of its direct branches and the return address of its call), compiled on a spare CPU
    // before the game reaches them. A core that compiles a block leaves those locations in `spec_ring` as soon as
    // it has translated the block (a store or two: it never waits); the one speculating thread reads them from
    // there. A slot may be read while it is being replaced or be overwritten unread: a location is only a hint,
    // and a lost or repeated one costs or saves a compilation, never changes what is compiled for it.
    // `precompile_with` is `precompile` that also gives the compiled block's own successors (up to 4, their number
    // in *count) and its size.
    static constexpr std::size_t spec_ring_size = 2048;
    std::atomic<bool> spec_on{false};
    std::atomic<u64> spec_head{0};
    std::array<std::atomic<u64>, spec_ring_size> spec_ring{};
    void SpecPush(u64 location) noexcept {
        spec_ring[spec_head.fetch_add(1, std::memory_order_relaxed) % spec_ring_size].store(location, std::memory_order_relaxed);
    }
    int (*precompile_with)(void* member, u64 location, u64* successors, unsigned* count, std::size_t* size) = nullptr;
    // When the member's core last compiled a block itself (its clock; 0: never): speculative blocks go to the region
    // whose core has compiled nothing for the longest time, so that a core that is compiling finds its region, its
    // translator and its emitter untouched.
    u64 (*last_compile)(void* member) = nullptr;
    // The location the speculating thread is compiling right now (0: none). A core that needs exactly that block
    // waits for it (a64_interface.cpp, GetBlock) instead of compiling it a second time beside it.
    std::atomic<u64> spec_inflight{0};

    // Members (Jit::Impl, type-erased) and the clear protocol.
    std::vector<void*> members;
    std::atomic<bool> clearing{false};
    std::atomic<u64> epoch{0};
    std::mutex park_mutex;
    std::condition_variable parked;
    const void* key = nullptr;

private:
    SplitMap<Block> blocks;
    SplitMap<u32> sites;  // the first of each target's chain (SiteNode)
    std::vector<std::unique_ptr<SiteNode[]>> site_chunks;
    std::size_t site_count = 0;
    BlockRangeInformation<u64> ranges;
};

}  // namespace Dynarmic::Backend::X64
