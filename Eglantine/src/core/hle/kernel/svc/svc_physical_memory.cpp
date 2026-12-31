// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include "core/hle/kernel/svc/svc_memory_stats.h"
#include "headless/boot_watch.h"
#include <cstdlib>

#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_system_control.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/svc.h"

namespace Kernel::Svc {

/// Set the process heap to a given Size. It can both extend and shrink the heap.
Result SetHeapSize(Core::System& system, u64* out_address, u64 size) {
    MemoryStats::Note(MemoryStats::SetHeapSize, size, true);
    LOG_TRACE(Kernel_SVC, "called, heap_size={:#x}", size);

    // Validate size.
    R_UNLESS(Common::IsAligned(size, HeapSizeAlignment), ResultInvalidSize);
    // Switch 2 titles size their heap from the total memory, which exceeds Switch 1's 8 GiB.
    const size_t max_heap_size =
        (std::max)(MainMemorySizeMax, KSystemControl::Init::GetIntendedMemorySize());
    R_UNLESS(size < max_heap_size, ResultInvalidSize);

    // Set the heap size.
    KProcessAddress address{};
    R_TRY(GetCurrentProcess(system.Kernel())
              .GetPageTable()
              .SetHeapSize(std::addressof(address), size));

    // We succeeded.
    *out_address = GetInteger(address);
    MemoryStats::LastHeapSize().store(size, std::memory_order_relaxed);
    if (size > MemoryStats::LargestHeapSize().load(std::memory_order_relaxed)) {
        MemoryStats::LargestHeapSize().store(size, std::memory_order_relaxed);
        LOG_INFO(Kernel_SVC, "SetHeapSize: the heap grows to {} MiB at {:#x}", size >> 20,
                 GetInteger(address));
    }
    R_SUCCEED();
}

/// Maps memory at a desired address
Result MapPhysicalMemory(Core::System& system, u64 addr, u64 size) {
    MemoryStats::Note(MemoryStats::MapPhysicalMemory, size, true);
    const MemoryStats::Timed timed{MemoryStats::MapPhysicalMemory};
    LOG_DEBUG(Kernel_SVC, "called, addr={:#016x}, size={:#x}", addr, size);

    if (!Common::IsAligned(addr, Core::Memory::LICHII_PAGESIZE)) {
        LOG_ERROR(Kernel_SVC, "Address is not aligned to 4KB, {:#016X}", addr);
        R_THROW(ResultInvalidAddress);
    }

    if (!Common::IsAligned(size, Core::Memory::LICHII_PAGESIZE)) {
        LOG_ERROR(Kernel_SVC, "Size is not aligned to 4KB, {:#X}", size);
        R_THROW(ResultInvalidSize);
    }

    if (size == 0) {
        LOG_ERROR(Kernel_SVC, "Size is zero");
        R_THROW(ResultInvalidSize);
    }

    if (!(addr < addr + size)) {
        LOG_ERROR(Kernel_SVC, "Size causes 64-bit overflow of address");
        R_THROW(ResultInvalidMemoryRegion);
    }

    KProcess* const current_process{GetCurrentProcessPointer(system.Kernel())};
    auto& page_table{current_process->GetPageTable()};

    if (current_process->GetTotalSystemResourceSize() == 0) {
        LOG_ERROR(Kernel_SVC, "System Resource Size is zero");
        R_THROW(ResultInvalidState);
    }

    if (!page_table.Contains(addr, size)) {
        LOG_ERROR(Kernel_SVC,
                  "Address is not within the address space, addr={:#016x}, size={:#016x}", addr,
                  size);
        R_THROW(ResultInvalidMemoryRegion);
    }

    if (!page_table.IsInAliasRegion(addr, size)) {
        LOG_ERROR(Kernel_SVC,
                  "Address is not within the alias region, addr={:#016x}, size={:#016x}", addr,
                  size);
        R_THROW(ResultInvalidMemoryRegion);
    }

    R_RETURN(page_table.MapPhysicalMemory(addr, size));
}

/// Unmaps memory previously mapped via MapPhysicalMemory
Result UnmapPhysicalMemory(Core::System& system, u64 addr, u64 size) {
    MemoryStats::Note(MemoryStats::UnmapPhysicalMemory, size, true);
    const MemoryStats::Timed timed{MemoryStats::UnmapPhysicalMemory};
    LOG_DEBUG(Kernel_SVC, "called, addr={:#016x}, size={:#x}", addr, size);

    if (!Common::IsAligned(addr, Core::Memory::LICHII_PAGESIZE)) {
        LOG_ERROR(Kernel_SVC, "Address is not aligned to 4KB, {:#016X}", addr);
        R_THROW(ResultInvalidAddress);
    }

    if (!Common::IsAligned(size, Core::Memory::LICHII_PAGESIZE)) {
        LOG_ERROR(Kernel_SVC, "Size is not aligned to 4KB, {:#X}", size);
        R_THROW(ResultInvalidSize);
    }

    if (size == 0) {
        LOG_ERROR(Kernel_SVC, "Size is zero");
        R_THROW(ResultInvalidSize);
    }

    if (!(addr < addr + size)) {
        LOG_ERROR(Kernel_SVC, "Size causes 64-bit overflow of address");
        R_THROW(ResultInvalidMemoryRegion);
    }

    KProcess* const current_process{GetCurrentProcessPointer(system.Kernel())};
    auto& page_table{current_process->GetPageTable()};

    if (current_process->GetTotalSystemResourceSize() == 0) {
        LOG_ERROR(Kernel_SVC, "System Resource Size is zero");
        R_THROW(ResultInvalidState);
    }

    if (!page_table.Contains(addr, size)) {
        LOG_ERROR(Kernel_SVC,
                  "Address is not within the address space, addr={:#016x}, size={:#016x}", addr,
                  size);
        R_THROW(ResultInvalidMemoryRegion);
    }

    if (!page_table.IsInAliasRegion(addr, size)) {
        LOG_ERROR(Kernel_SVC,
                  "Address is not within the alias region, addr={:#016x}, size={:#016x}", addr,
                  size);
        R_THROW(ResultInvalidMemoryRegion);
    }

    R_RETURN(page_table.UnmapPhysicalMemory(addr, size));
}

Result MapPhysicalMemoryUnsafe(Core::System& system, uint64_t address, uint64_t size) {
    UNIMPLEMENTED();
    R_THROW(ResultNotImplemented);
}

Result UnmapPhysicalMemoryUnsafe(Core::System& system, uint64_t address, uint64_t size) {
    UNIMPLEMENTED();
    R_THROW(ResultNotImplemented);
}

Result SetUnsafeLimit(Core::System& system, uint64_t limit) {
    UNIMPLEMENTED();
    R_THROW(ResultNotImplemented);
}

// EDEN_NX2_MEM_TRACE: log the heap and physical memory requests of a title (diagnostics).
static bool MemTrace() {
    static const bool trace = std::getenv("EDEN_NX2_MEM_TRACE") != nullptr;
    return trace;
}

// (EglantinePS5) Before the game's first picture (headless/boot_watch.h) a refused heap or memory
// request is noted: a start that then fails most likely failed for it (a digging game 3.2.0's
// SetHeapSize was refused with 0xce01, and the game never showed a picture). EDEN_TEST_BOOT_FAIL
// fails a start on purpose at the game's first heap request; true: refuse that request.
static bool BootFailTest(Core::System& system) {
    using ::Eden::BootWatch::Test;
    const Test test = ::Eden::BootWatch::TakeTest();
    if (test == Test::none) return false;
    auto& thread = GetCurrentThread(system.Kernel());
    LOG_WARNING(Kernel_SVC, "EDEN_TEST_BOOT_FAIL: failing this start on purpose ({}) on guest thread {}",
                test == Test::heap ? "heap" : test == Test::brk ? "break" : test == Test::exit ? "exit" : "hang",
                thread.GetThreadId());
    if (test == Test::heap) return true;
    if (test == Test::brk) Break(system, BreakReason::Panic, 0, 0);
    if (test == Test::exit) system.Exit();
    // The thread stops for good, as a guest fault leaves it (physical_core.cpp): suspended, so its
    // core goes idle as in a real hang, until the session ends. The request is refused.
    thread.RequestSuspend(system.Kernel(), SuspendType::Debug);
    return true;
}

Result SetHeapSize64(Core::System& system, uint64_t* out_address, uint64_t size) {
    if (::Eden::BootWatch::Booting() && size != 0 && BootFailTest(system)) {
        ::Eden::BootWatch::Refused("SetHeapSize", size, ResultOutOfResource.raw);
        R_THROW(ResultOutOfResource);
    }
    const Result result = SetHeapSize(system, out_address, size);
    if (result.IsError()) ::Eden::BootWatch::Refused("SetHeapSize", size, result.raw);
    if (MemTrace()) {
        LOG_INFO(Kernel_SVC, "mem trace: SetHeapSize {:#x} -> {:#x} at {:#x}", size, result.raw,
                 *out_address);
    }
    R_RETURN(result);
}

Result MapPhysicalMemory64(Core::System& system, uint64_t address, uint64_t size) {
    const Result result = MapPhysicalMemory(system, address, size);
    if (result.IsError()) ::Eden::BootWatch::Refused("MapPhysicalMemory", size, result.raw);
    static u64 total{};
    if (MemTrace()) {
        if (result.IsSuccess()) {
            total += size;
        }
        static u32 logs{};
        if (result.IsError() || logs++ < 400) {
            LOG_INFO(Kernel_SVC, "mem trace: MapPhysicalMemory {:#x}+{:#x} -> {:#x} (mapped total {:#x})",
                     address, size, result.raw, total);
        }
    }
    R_RETURN(result);
}

Result UnmapPhysicalMemory64(Core::System& system, uint64_t address, uint64_t size) {
    const Result result = UnmapPhysicalMemory(system, address, size);
    if (MemTrace()) {
        static u32 logs{};
        if (result.IsError() || logs++ < 400) {
            LOG_INFO(Kernel_SVC, "mem trace: UnmapPhysicalMemory {:#x}+{:#x} -> {:#x}", address,
                     size, result.raw);
        }
    }
    R_RETURN(result);
}

Result MapPhysicalMemoryUnsafe64(Core::System& system, uint64_t address, uint64_t size) {
    R_RETURN(MapPhysicalMemoryUnsafe(system, address, size));
}

Result UnmapPhysicalMemoryUnsafe64(Core::System& system, uint64_t address, uint64_t size) {
    R_RETURN(UnmapPhysicalMemoryUnsafe(system, address, size));
}

Result SetUnsafeLimit64(Core::System& system, uint64_t limit) {
    R_RETURN(SetUnsafeLimit(system, limit));
}

Result SetHeapSize64From32(Core::System& system, uint64_t* out_address, uint32_t size) {
    if (::Eden::BootWatch::Booting() && size != 0 && BootFailTest(system)) {
        ::Eden::BootWatch::Refused("SetHeapSize", size, ResultOutOfResource.raw);
        R_THROW(ResultOutOfResource);
    }
    const Result result = SetHeapSize(system, out_address, size);
    if (result.IsError()) ::Eden::BootWatch::Refused("SetHeapSize", size, result.raw);
    R_RETURN(result);
}

Result MapPhysicalMemory64From32(Core::System& system, uint32_t address, uint32_t size) {
    const Result result = MapPhysicalMemory(system, address, size);
    if (result.IsError()) ::Eden::BootWatch::Refused("MapPhysicalMemory", size, result.raw);
    R_RETURN(result);
}

Result UnmapPhysicalMemory64From32(Core::System& system, uint32_t address, uint32_t size) {
    R_RETURN(UnmapPhysicalMemory(system, address, size));
}

Result MapPhysicalMemoryUnsafe64From32(Core::System& system, uint32_t address, uint32_t size) {
    R_RETURN(MapPhysicalMemoryUnsafe(system, address, size));
}

Result UnmapPhysicalMemoryUnsafe64From32(Core::System& system, uint32_t address, uint32_t size) {
    R_RETURN(UnmapPhysicalMemoryUnsafe(system, address, size));
}

Result SetUnsafeLimit64From32(Core::System& system, uint32_t limit) {
    R_RETURN(SetUnsafeLimit(system, limit));
}

} // namespace Kernel::Svc
