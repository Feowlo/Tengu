#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include "core/device_memory.h"
namespace Common { void GuestMemoryFreed(std::uint64_t offset, std::size_t bytes) noexcept; void GuestMemoryFreedPart(std::uint64_t offset, std::size_t bytes) noexcept; void GuestMemoryHandedOut(std::uint64_t offset, std::size_t bytes) noexcept; void GuestMemoryInUse(std::uint64_t offset, std::size_t bytes, bool in_use) noexcept; inline constexpr std::size_t GuestFreedSlotBytes = std::size_t{2} << 20; }
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/core.h"
#include "core/hle/kernel/k_page_heap.h"

namespace Kernel {

namespace {
// (EglantinePS5) EDEN_GUEST_FREE_ZERO_EXACT (default 1; 0 = as before): the pages a free gives the heap are cleared
// for the memory service's scanner (EDEN_GUEST_FREE_ZERO, src/guest_memory_service.inc) once, exactly those. Before,
// FreeBlock cleared the whole block each freed page ended in after merging with its free neighbours (a freed 4 KiB page
// beside free ones cleared up to 64 KiB, already clear), and an allocation that split a free block cleared the part it
// gave back (up to ~2 MiB for a 16 KiB chunk of MapPhysicalMemory), memory that was free, so clear, already: bench-gpw-2p
// cleared 11 GiB that way in a 5-minute race, and the game's thread mapping and unmapping course memory spent 58 % of a
// serial 400 ms stretch in memset while the other cores waited (131.1-131.5 s).
bool FreeZeroExact() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_GUEST_FREE_ZERO_EXACT");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
} // namespace

bool EdenChunkRepair() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_GUEST_CHUNK_REPAIR");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}

bool EdenHeapRangeMemo() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_HEAP_RANGE_MEMO");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}

bool EdenHeapDense() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_HEAP_DENSE");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}

void KPageHeap::Initialize(KPhysicalAddress address, size_t size,
                           KVirtualAddress management_address, size_t management_size,
                           const size_t* block_shifts, size_t num_block_shifts) {
    // Check our assumptions.
    ASSERT(Common::IsAligned(GetInteger(address), PageSize));
    ASSERT(Common::IsAligned(size, PageSize));
    ASSERT(0 < num_block_shifts && num_block_shifts <= NumMemoryBlockPageShifts);
    const KVirtualAddress management_end = management_address + management_size;

    // Set our members.
    m_heap_address = address;
    m_heap_size = size;
    m_num_blocks = num_block_shifts;

    // Setup bitmaps.
    m_management_data.resize(management_size / sizeof(u64));
    u64* cur_bitmap_storage{m_management_data.data()};
    for (size_t i = 0; i < num_block_shifts; i++) {
        const size_t cur_block_shift = block_shifts[i];
        const size_t next_block_shift = (i != num_block_shifts - 1) ? block_shifts[i + 1] : 0;
        cur_bitmap_storage = m_blocks[i].Initialize(m_heap_address, m_heap_size, cur_block_shift,
                                                    next_block_shift, cur_bitmap_storage);
    }

    // Ensure we didn't overextend our bounds.
    ASSERT(KVirtualAddress(cur_bitmap_storage) <= management_end);
}

size_t KPageHeap::GetNumFreePages() const {
    size_t num_free = 0;

    for (size_t i = 0; i < m_num_blocks; i++) {
        num_free += m_blocks[i].GetNumFreePages();
    }

    return num_free;
}

KPhysicalAddress KPageHeap::AllocateByLinearSearch(s32 index) {
    const size_t needed_size = m_blocks[index].GetSize();

    for (s32 i = index; i < static_cast<s32>(m_num_blocks); i++) {
        if (const KPhysicalAddress addr = m_blocks[i].PopBlock(false); addr != 0) {
            if (const size_t allocated_size = m_blocks[i].GetSize(); allocated_size > needed_size) {
                this->FreeSplit(addr + needed_size, (allocated_size - needed_size) / PageSize);
            }
            return addr;
        }
    }

    return 0;
}

KPhysicalAddress KPageHeap::AllocateByRandom(s32 index, size_t num_pages, size_t align_pages) {
    // Get the size and required alignment.
    const size_t needed_size = num_pages * PageSize;
    const size_t align_size = align_pages * PageSize;

    // Determine meta-alignment of our desired alignment size.
    const size_t align_shift = std::countr_zero(align_size);

    // Decide on a block to allocate from.
    constexpr size_t MinimumPossibleAlignmentsForRandomAllocation = 4;
    {
        // By default, we'll want to look at all blocks larger than our current one.
        s32 max_blocks = static_cast<s32>(m_num_blocks);

        // Determine the maximum block we should try to allocate from.
        size_t possible_alignments = 0;
        for (s32 i = index; i < max_blocks; ++i) {
            // Add the possible alignments from blocks at the current size.
            possible_alignments += (1 + ((m_blocks[i].GetSize() - needed_size) >> align_shift)) *
                                   m_blocks[i].GetNumFreeBlocks();

            // If there are enough possible alignments, we don't need to look at larger blocks.
            if (possible_alignments >= MinimumPossibleAlignmentsForRandomAllocation) {
                max_blocks = i + 1;
                break;
            }
        }

        // If we have any possible alignments which require a larger block, we need to pick one.
        if (possible_alignments > 0 && index + 1 < max_blocks) {
            // Select a random alignment from the possibilities.
            const size_t rnd = m_rng.GenerateRandom(possible_alignments);

            // Determine which block corresponds to the random alignment we chose.
            possible_alignments = 0;
            for (s32 i = index; i < max_blocks; ++i) {
                // Add the possible alignments from blocks at the current size.
                possible_alignments +=
                    (1 + ((m_blocks[i].GetSize() - needed_size) >> align_shift)) *
                    m_blocks[i].GetNumFreeBlocks();

                // If the current block gets us to our random choice, use the current block.
                if (rnd < possible_alignments) {
                    index = i;
                    break;
                }
            }
        }
    }

    // Pop a block from the index we selected.
    if (KPhysicalAddress addr = m_blocks[index].PopBlock(true); addr != 0) {
        // Determine how much size we have left over.
        if (const size_t leftover_size = m_blocks[index].GetSize() - needed_size;
            leftover_size > 0) {
            // Determine how many valid alignments we can have.
            const size_t possible_alignments = 1 + (leftover_size >> align_shift);

            // Select a random valid alignment.
            const size_t random_offset = m_rng.GenerateRandom(possible_alignments) << align_shift;

            // Free memory before the random offset.
            if (random_offset != 0) {
                this->FreeSplit(addr, random_offset / PageSize);
            }

            // Advance our block by the random offset.
            addr += random_offset;

            // Free memory after our allocated block.
            if (random_offset != leftover_size) {
                this->FreeSplit(addr + needed_size, (leftover_size - random_offset) / PageSize);
            }
        }

        // Return the block we allocated.
        return addr;
    }

    return 0;
}

// (EglantinePS5) EDEN_HEAP_DENSE, k_page_heap.h: a run of free 4 KiB blocks, else of 64 KiB blocks (what the run leaves of the last one goes back),
// else the start of the smallest larger block. The first two lie in 2 MiB blocks that are in use already: a whole free one is a block of its own.
KPhysicalAddress KPageHeap::AllocateDense(s32 index, size_t num_pages, size_t align_pages) {
    for (s32 i = 0; i < 2; ++i) {
        const size_t block_pages = m_blocks[i].GetNumPages(), above_pages = m_blocks[i + 1].GetNumPages();
        const size_t count = (num_pages + block_pages - 1) / block_pages;
        // (Free blocks beside each other make at most two parts of a larger one. No aligned start for more than such a block.)
        if (count > (std::min)(size_t{32}, 2 * (above_pages / block_pages - 1)) || align_pages >= above_pages) {
            continue;
        }
        if (const KPhysicalAddress addr = m_blocks[i].PopRun(count, (std::max)(align_pages / block_pages, size_t{1})); addr != 0) {
            if (const size_t left = count * block_pages - num_pages; left != 0) {
                this->FreeSplit(addr + num_pages * PageSize, left);
            }
            return addr;
        }
    }
    for (s32 i = index; i < static_cast<s32>(m_num_blocks); ++i) {
        if (m_blocks[i].GetNumPages() < num_pages) {
            continue;
        }
        if (const KPhysicalAddress addr = m_blocks[i].PopBlock(false); addr != 0) {
            if (const size_t left = m_blocks[i].GetNumPages() - num_pages; left != 0) {
                this->FreeSplit(addr + num_pages * PageSize, left);
            }
            return addr;
        }
    }
    return 0;
}

void KPageHeap::FreeBlock(KPhysicalAddress block, s32 index) {
    for (;;) {
        const KPhysicalAddress merged = m_blocks[index].PushBlock(block);
        if (merged == 0) {
            if (const size_t size = m_blocks[index].GetSize(); size >= ::Common::GuestFreedSlotBytes) {
                ::Common::GuestMemoryFreed(GetInteger(block) - Core::DramMemoryMap::Base, size);
            } else if (!FreeZeroExact()) {
                ::Common::GuestMemoryFreedPart(GetInteger(block) - Core::DramMemoryMap::Base, size);
            }
            return;
        }
        block = merged;
        ++index;
    }
}

void KPageHeap::HandOut(KPhysicalAddress addr, size_t size) {
    if (addr != 0) {
        ::Common::GuestMemoryHandedOut(GetInteger(addr) - Core::DramMemoryMap::Base, size);
        ::Common::GuestMemoryInUse(GetInteger(addr) - Core::DramMemoryMap::Base, size, true);
    }
}

void KPageHeap::FreeSplit(KPhysicalAddress addr, size_t num_pages) {
    const bool was = m_splitting;
    m_splitting = true;
    this->Free(addr, num_pages);
    m_splitting = was;
}

void KPageHeap::Free(KPhysicalAddress addr, size_t num_pages) {
    // Freeing no pages is a no-op.
    if (num_pages == 0) {
        return;
    }
    if (!m_splitting) { // (what an allocation splits off was not in use)
        ::Common::GuestMemoryInUse(GetInteger(addr) - Core::DramMemoryMap::Base, num_pages * PageSize, false);
    }
    // (EglantinePS5) The freed pages themselves cleared once (after FreeBlock gave whole free slots back: the service
    // clears only slots with a block of their own), unless an allocation split them off a free block.
    struct ClearFreed {
        KPageHeap& heap;
        KPhysicalAddress addr;
        size_t num_pages;
        ~ClearFreed() {
            if (FreeZeroExact() && !heap.m_splitting) {
                ::Common::GuestMemoryFreedPart(GetInteger(addr) - Core::DramMemoryMap::Base, num_pages * PageSize);
            }
        }
    } clear_freed{*this, addr, num_pages};

    // Find the largest block size that we can free, and free as many as possible.
    s32 big_index = static_cast<s32>(m_num_blocks) - 1;
    const KPhysicalAddress start = addr;
    const KPhysicalAddress end = addr + num_pages * PageSize;
    KPhysicalAddress before_start = start;
    KPhysicalAddress before_end = start;
    KPhysicalAddress after_start = end;
    KPhysicalAddress after_end = end;
    while (big_index >= 0) {
        const size_t block_size = m_blocks[big_index].GetSize();
        const KPhysicalAddress big_start = Common::AlignUp(GetInteger(start), block_size);
        const KPhysicalAddress big_end = Common::AlignDown(GetInteger(end), block_size);
        if (big_start < big_end) {
            // Free as many big blocks as we can.
            for (auto block = big_start; block < big_end; block += block_size) {
                this->FreeBlock(block, big_index);
            }
            before_end = big_start;
            after_start = big_end;
            break;
        }
        big_index--;
    }
    ASSERT(big_index >= 0);

    // Free space before the big blocks.
    for (s32 i = big_index - 1; i >= 0; i--) {
        const size_t block_size = m_blocks[i].GetSize();
        while (before_start + block_size <= before_end) {
            before_end -= block_size;
            this->FreeBlock(before_end, i);
        }
    }

    // Free space after the big blocks.
    for (s32 i = big_index - 1; i >= 0; i--) {
        const size_t block_size = m_blocks[i].GetSize();
        while (after_start + block_size <= after_end) {
            this->FreeBlock(after_start, i);
            after_start += block_size;
        }
    }
}

size_t KPageHeap::CalculateManagementOverheadSize(size_t region_size, const size_t* block_shifts,
                                                  size_t num_block_shifts) {
    size_t overhead_size = 0;
    for (size_t i = 0; i < num_block_shifts; i++) {
        const size_t cur_block_shift = block_shifts[i];
        const size_t next_block_shift = (i != num_block_shifts - 1) ? block_shifts[i + 1] : 0;
        overhead_size += KPageHeap::Block::CalculateManagementOverheadSize(
            region_size, cur_block_shift, next_block_shift);
    }
    return Common::AlignUp(overhead_size, PageSize);
}

} // namespace Kernel
