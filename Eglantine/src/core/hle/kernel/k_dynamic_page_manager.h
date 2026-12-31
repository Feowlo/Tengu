// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "common/alignment.h"
#include "common/logging.h"
#include "core/hle/kernel/k_page_bitmap.h"
#include "core/hle/kernel/k_spin_lock.h"
#include "core/hle/kernel/k_typed_address.h"
#include "core/hle/kernel/memory_types.h"
#include "core/hle/kernel/svc_results.h"

#if defined(__PROSPERO__) // PS5
namespace Common { // (src/memory_pages.cpp)
void* AllocateSparsePages(std::size_t size) noexcept;
void FreeSparsePages(void* base, std::size_t size) noexcept;
void CommitSparsePage(std::uintptr_t page) noexcept;
} // namespace Common
#endif

namespace Kernel {

/// EglantinePS5: EDEN_KERNEL_TABLES_LEAN (default 1; 0: as before). The kernel's page managers keep their pages
/// in a range that gets memory 2 MiB at a time, where a page is handed out, lowest first; the page table heap
/// (nothing asks it for a page: Eden's page tables are its own) does not take every page at the start; and each
/// memory manager counts references for its own pages, not for the whole console's (KMemoryManager::Impl).
/// On the PS5 all of it was real memory from the start: 106 MiB of the heap in an adventure game.
inline bool KernelTablesLean() {
#if defined(__PROSPERO__)
    static const bool lean = [] {
        const char* const value = std::getenv("EDEN_KERNEL_TABLES_LEAN");
        return value == nullptr || value[0] != '0';
    }();
    return lean;
#else
    return false;
#endif
}

class KDynamicPageManager {
public:
    class PageBuffer {
    private:
        u8 m_buffer[PageSize];
    };
    static_assert(sizeof(PageBuffer) == PageSize);

public:
    KDynamicPageManager() = default;
    KDynamicPageManager(const KDynamicPageManager&) = delete;
    KDynamicPageManager& operator=(const KDynamicPageManager&) = delete;
    ~KDynamicPageManager() {
        ReleaseLean();
    }

    template <typename T>
    T* GetPointer(KVirtualAddress addr) {
        return reinterpret_cast<T*>(Backing() + (addr - m_address));
    }

    template <typename T>
    const T* GetPointer(KVirtualAddress addr) const {
        return reinterpret_cast<const T*>(Backing() + (addr - m_address));
    }

    Result Initialize(KVirtualAddress memory, size_t size, size_t align) {
        // We need to have positive size.
        R_UNLESS(size > 0, ResultOutOfMemory);
        ReleaseLean();
#if defined(__PROSPERO__) // PS5
        if (KernelTablesLean() && (m_lean = static_cast<u8*>(Common::AllocateSparsePages(size)))) {
            m_lean_size = size;
            LOG_INFO(Kernel, "EDEN_KERNEL_TABLES_LEAN: a page manager of {} KiB gets memory where its pages are used", size >> 10);
        }
#endif
        if (!m_lean) m_backing_memory.resize(size);

        // Set addresses.
        m_address = memory;
        m_aligned_address = Common::AlignDown(GetInteger(memory), align);

        // Calculate extents.
        const size_t managed_size = m_address + size - m_aligned_address;
        const size_t overhead_size = Common::AlignUp(
            KPageBitmap::CalculateManagementOverheadSize(managed_size / sizeof(PageBuffer)),
            sizeof(PageBuffer));
        R_UNLESS(overhead_size < size, ResultOutOfMemory);

        // Set tracking fields.
        m_size = Common::AlignDown(size - overhead_size, sizeof(PageBuffer));
        m_count = m_size / sizeof(PageBuffer);

        // Clear the management region.
        u64* management_ptr = GetPointer<u64>(m_address + size - overhead_size);
        Commit(management_ptr, overhead_size);
        std::memset(management_ptr, 0, overhead_size);

        // Initialize the bitmap.
        const size_t allocatable_region_size =
            (m_address + size - overhead_size) - m_aligned_address;
        ASSERT(allocatable_region_size >= sizeof(PageBuffer));

        m_page_bitmap.Initialize(management_ptr, allocatable_region_size / sizeof(PageBuffer));

        // Free the pages to the bitmap.
        for (size_t i = 0; i < m_count; i++) {
            // Ensure the freed page is all-zero. (A lean range is, and stays without memory here.)
            if (!m_lean) std::memset(GetPointer<PageBuffer>(m_address) + i, 0, PageSize);

            // Set the bit for the free page.
            m_page_bitmap.SetBit((m_address + (i * sizeof(PageBuffer)) - m_aligned_address) /
                                 sizeof(PageBuffer));
        }

        R_SUCCEED();
    }

    KVirtualAddress GetAddress() const {
        return m_address;
    }
    size_t GetSize() const {
        return m_size;
    }
    size_t GetUsed() const {
        return m_used;
    }
    size_t GetPeak() const {
        return m_peak;
    }
    size_t GetCount() const {
        return m_count;
    }

    PageBuffer* Allocate() {
        // Take the lock.
        // TODO(bunnei): We should disable interrupts here via KScopedInterruptDisable.
        PageBuffer* page{};
        {
            KScopedSpinLock lk(m_lock);

            // Find a random free block (lean: the lowest, so that few 2 MiB pieces get memory).
            s64 soffset = m_page_bitmap.FindFreeBlock(m_lean == nullptr);
            if (soffset < 0) [[unlikely]] {
                return nullptr;
            }

            const size_t offset = static_cast<size_t>(soffset);

            // Update our tracking.
            m_page_bitmap.ClearBit(offset);
            m_peak = (std::max)(m_peak, (++m_used));

            page = GetPointer<PageBuffer>(m_aligned_address) + offset;
        }
        Commit(page, sizeof(PageBuffer)); // (ours now; not under the lock: it may wait for memory)
        return page;
    }

    PageBuffer* Allocate(size_t count) {
        // Take the lock.
        // TODO(bunnei): We should disable interrupts here via KScopedInterruptDisable.
        PageBuffer* pages{};
        {
            KScopedSpinLock lk(m_lock);

            // Find a random free block.
            s64 soffset = m_page_bitmap.FindFreeRange(count);
            if (soffset < 0) [[likely]] {
                return nullptr;
            }

            const size_t offset = static_cast<size_t>(soffset);

            // Update our tracking.
            m_page_bitmap.ClearRange(offset, count);
            m_used += count;
            m_peak = (std::max)(m_peak, m_used);

            pages = GetPointer<PageBuffer>(m_aligned_address) + offset;
        }
        Commit(pages, count * sizeof(PageBuffer));
        return pages;
    }

    void Free(PageBuffer* pb) {
        // Ensure all pages in the heap are zero.
        std::memset(pb, 0, PageSize);

        // Take the lock.
        // TODO(bunnei): We should disable interrupts here via KScopedInterruptDisable.
        KScopedSpinLock lk(m_lock);

        // Set the bit for the free page.
        size_t offset =
            (reinterpret_cast<uint64_t>(pb) - GetInteger(m_aligned_address)) / sizeof(PageBuffer);
        m_page_bitmap.SetBit(offset);

        // Decrement our used count.
        --m_used;
    }

private:
    u8* Backing() {
        return m_lean ? m_lean : m_backing_memory.data();
    }
    const u8* Backing() const {
        return m_lean ? m_lean : m_backing_memory.data();
    }
    /// Memory for these bytes of a lean range (nothing to do for one that has it).
    void Commit([[maybe_unused]] const void* pointer, [[maybe_unused]] size_t bytes) const {
#if defined(__PROSPERO__) // PS5
        if (!m_lean || bytes == 0) return;
        const auto first = reinterpret_cast<std::uintptr_t>(pointer), last = first + bytes - 1;
        for (auto at = first; at < last; at += 0x200000) Common::CommitSparsePage(at);
        Common::CommitSparsePage(last);
#endif
    }
    void ReleaseLean() {
#if defined(__PROSPERO__) // PS5
        if (m_lean) Common::FreeSparsePages(m_lean, m_lean_size);
        m_lean = nullptr;
        m_lean_size = 0;
#endif
    }

    KSpinLock m_lock;
    KPageBitmap m_page_bitmap;
    size_t m_used{};
    size_t m_peak{};
    size_t m_count{};
    KVirtualAddress m_address{};
    KVirtualAddress m_aligned_address{};
    size_t m_size{};

    // TODO(bunnei): Back by host memory until we emulate kernel virtual address space.
    std::vector<u8> m_backing_memory;
    u8* m_lean{}; // (KernelTablesLean: in its place)
    size_t m_lean_size{};
};

} // namespace Kernel
