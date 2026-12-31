// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <time.h>
#ifdef __linux__
#include <ucontext.h>
#endif

// A32 fastmem for the PS5 port. HostMemory reserves a window covering the 32-bit guest
// address space, aliases guest pages into it at the kernel's 16 KiB granularity and keeps
// one access byte per 4 KiB page below it. JIT loads/stores test that byte and access the
// window directly, or take the page-table path for blocked pages (unaliased, read-only or
// GPU-tracked) without faulting. The fault handler only covers races with remapping.
namespace Eden::Fastmem {

// The guest's memory as a service (src/guest_memory_service.inc): a write to a slot that is read where
// it lies faults and is promoted. Asked first by a fault handler, so a write that faults for that reason
// is never taken for a fastmem miss. Null until the service runs. The second argument: 1 the access
// was a write, 0 a read, -1 not known.
inline std::atomic<bool (*)(void*, int) noexcept> guest_write_fault{nullptr};
// The 64-bit window (src/host_memory.cpp, Window64): a JIT fault there that it could serve by showing
// the guest's memory; the access then repeats. Asked after guest_write_fault.
inline std::atomic<bool (*)(void*, bool) noexcept> window64_fault{nullptr};
// A window fault that window64_fault refused and that did not come from JIT code (the NVN direct
// renderer reads the game's memory at arena + address): shows the page when it can be shown at all,
// promoting its slot first; false with the reason in the last argument.
inline std::atomic<bool (*)(void*, bool, const char**) noexcept> window64_fault_strict{nullptr};
// (EglantinePS5) A host-code window fault that window64_fault_strict refused although the guest maps
// the page (its 16 KiB piece cannot be shown: out of step with the backing, scattered, no mapping
// left): where the page lies in the backing, as an offset from its window address, and the window
// range [lo, hi) the offset holds for; whether a write-tracked page lies in it. The access is then
// made there (headless/window_step.h). False with the reason in the last argument.
inline std::atomic<bool (*)(void*, bool, std::int64_t*, std::uintptr_t*, std::uintptr_t*, bool*, const char**) noexcept>
    window64_redirect{nullptr};
// (EglantinePS5) The same for one guest page alone, whatever lies beside it (headless/window_redo.h): where it
// lies in the backing, and whether it is write-tracked. False with the reason in the last argument.
inline std::atomic<bool (*)(void*, bool, std::uintptr_t*, bool*, const char**) noexcept> window64_page{nullptr};
// (EglantinePS5) A write-tracked page host code may have written through the backing (window64_redirect's
// `tracked`): its tracker takes it as written (TakeStrictWrites).
inline std::atomic<void (*)(void*) noexcept> window64_note_written{nullptr};

// (EglantinePS5, measurement) How the window served this thread's last fault (Window64::Fault sets
// it, the fault handler reads it): 1 a whole 2 MiB region, 2 a 16 KiB piece; + 4 the slot was
// promoted first; + 8 only the host readers' rule showed it (FaultStrict).
inline constinit thread_local std::uint8_t window64_last_path = 0;
// (EglantinePS5, measurement) What a fault that showed the window something was for. For a piece, Window64::ShowPiece sets the last three:
// not shown since the guest mapped it, shown before and voided since (its slot changed: memory given back or brought back), or a
// write to one shown read-only. The fault handler takes the others from window64_last_path (eden_window64_kinds).
enum Window64Kind : std::uint8_t { KindPromoted = 0, KindWhole, KindFirst, KindAgain, KindReadOnly, Window64Kinds };
inline constinit thread_local std::uint8_t window64_last_kind = KindFirst;

// (EglantinePS5, measurement) The two above for the fault handler: last_path | last_kind << 8 (src/host_memory.cpp). The handler is in the
// ThinLTO target (dynarmic) and had a copy of its own of these variables, which nothing ever set (the linker does not join the emulated
// TLS variable of an LTO unit with that of a plain one: pgo-use413 has __emutls_v...window64_last_path twice): every piece was reported as a first touch, "2 MiB at once" and "wanted again" as 0, and the paths as "?" (run 413c).
extern "C" unsigned eden_window64_last_fault();
// (EglantinePS5, measurement) Where the window's faults spend their time, on every thread, in TSC ticks: the wait for the window's lock,
// and the work of giving a slot its memory (EDEN_FASTMEM64_PROMOTE_OUT: outside that lock); and the pieces shown again beside the one a
// fault was for (EDEN_FASTMEM64_AGAIN_RUN).
struct Window64Times {
    std::atomic<std::uint64_t> wait_ticks{0}, waits{0}, promote_ticks{0}, promotes{0}, promotes_out{0}, again_pieces{0};
};
inline Window64Times window64_times{};

// (EglantinePS5, measurement) Why the window refused this thread's last fault (Window64Fault sets it, 0 at
// its start; the JIT's fault callback reads it through eden_window64_last_refusal and keeps it with the
// site it takes off the window, EDEN_FASTMEM64_PATH_STATS). The names: Window64RefusalNames.
enum Window64Refusal : std::uint8_t {
    RefusedNot = 0,        // not refused by the window (an address outside it, or no window)
    RefusedNoRegion,       // nothing mapped by the guest in the 2 MiB
    RefusedUnmapped,       // the page is not mapped by the guest
    RefusedReadBlocked,    // a page of the 16 KiB allows no access (a read trap, a page without permissions)
    RefusedWriteTracked,   // a write to a write-protected page (GPU write tracking, or read-only for the guest)
    RefusedWriteBeside,    // a write to a writable page that shares its 16 KiB with a write-protected one
    RefusedScattered,      // the 16 KiB's pages are not in line in the backing
    RefusedMisaligned,     // the backing is off 16 KiB against the guest's address
    RefusedPieceCap,       // no CPU page table left for a region in pieces
    RefusedSlotFine,       // a read of a Fine slot (guest_memory_service.inc)
    RefusedSlot,           // the slot refused for another reason (no entry, a mapping call failed, no block)
    RefusedLoaded,         // (a site's reason only) taken from an earlier session's list
    RefusalKinds
};
inline constexpr const char* Window64RefusalNames[RefusalKinds] = {
    "other", "no_region", "unmapped", "read_blocked", "write_tracked", "write_beside", "scattered",
    "misaligned", "piece_cap", "slot_fine", "slot", "loaded"};
inline constinit thread_local std::uint8_t window64_last_refusal = RefusedNot;

// (EglantinePS5) This thread runs a guest core (CPUCore_*: set by headless/performance.cpp, RegisterWorker).
inline constinit thread_local bool guest_core_thread = false;
// (EglantinePS5, measurement) The window's mapping system calls (src/host_memory.cpp Window64,
// src/guest_memory_service.inc), by kind: [0] a 2 MiB region shown nothing again, [1] such a call
// that had to unmap first (the reservation over the mapping refused), [2] pieces of a region shown
// nothing again, [3] pieces shown, [4] a slot shown whole. Calls on every thread; calls and their
// nanoseconds on the guest's cores. Reported on the EDEN_FASTMEM64 line (map_calls).
enum WindowCallKind : unsigned { CallVoid, CallVoidUnmap, CallVoidPieces, CallShowPieces, CallShowSlot, CallKinds };
struct WindowCallCounts {
    std::atomic<std::uint64_t> all[CallKinds]{}, guest[CallKinds]{}, guest_ns[CallKinds]{};
};
inline WindowCallCounts window_calls{};
inline std::uint64_t WindowCallNow() noexcept {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(now.tv_nsec);
}
// Counts one call of `kind` from construction to destruction (async-signal-safe: fault handlers use it).
struct WindowCall {
    unsigned kind;
    std::uint64_t start;
    explicit WindowCall(unsigned k) noexcept : kind(k), start(guest_core_thread ? WindowCallNow() : 0) {}
    WindowCall(const WindowCall&) = delete;
    WindowCall& operator=(const WindowCall&) = delete;
    ~WindowCall() {
        window_calls.all[kind].fetch_add(1, std::memory_order_relaxed);
        if (!guest_core_thread) return;
        window_calls.guest[kind].fetch_add(1, std::memory_order_relaxed);
        window_calls.guest_ns[kind].fetch_add(WindowCallNow() - start, std::memory_order_relaxed);
    }
};

// Select before Core::System (and so HostMemory) is constructed.
void Request(bool enabled) noexcept;
bool Requested() noexcept;
// The 64-bit window (EDEN_FASTMEM64=1): the page table's fastmem arena for 64-bit games, 2^38 bytes
// of address space shown lazily, 2 MiB at a time, from JIT faults. Backported from ProsperoEden
// (GPL-3.0-or-later). Select before Core::System.
inline constexpr unsigned Window64Bits = 38;
void RequestA64(bool enabled) noexcept;
bool RequestedA64() noexcept;
std::uint64_t Window64Base() noexcept;
// (EglantinePS5) Address space around the window that nothing is ever mapped in (EDEN_FASTMEM64_GUARD, default on), for the JIT's
// folded addresses (dynarmic, UserConfig::fastmem_window_guarded): an access there faults, and the window refuses the fault.
inline constexpr std::uint64_t Window64GuardLow = std::uint64_t{32} << 20, Window64GuardHigh = std::uint64_t{64} << 20;
bool Window64Guarded() noexcept;
// Write-tracked guest pages (their addresses, 4 KiB each) that share 16 KiB with a page host code
// wrote through the window: the window opened them with it (window64_fault_strict), so whoever
// tracks them must take them as written. Up to `max` of them, oldest first; not from a fault handler.
std::size_t TakeStrictWrites(std::uint64_t* pages, std::size_t max) noexcept;
// (EglantinePS5, measurement) EDEN_FASTMEM64_SHAPE=1: one line, EDEN_FASTMEM64_SHAPE, of what the window shows now
// (regions whole and in pieces, and how many in pieces could be whole: TLB reach); "" when the switch is off.
void Window64Shape(char* out, std::size_t size) noexcept;
// One line of the window's counters (served and refused faults, regions, drops) for the 5 s report.
void Window64Report(char* out, std::size_t size) noexcept;
// The window faults of host code so far by code address, thread and path, one line ("" when none).
void Window64Sites(char* out, std::size_t size) noexcept;
// (EglantinePS5, measurement) EDEN_FASTMEM64_PATH_STATS=1: one line, a second since the last call (one caller):
// the guest's loads and stores on the window and on the page-table path, the page-table path's by why their
// sites left the window, its busiest sites, and the time in fault handling. "" when the switch is off.
void Window64Paths(char* out, std::size_t size) noexcept;

struct Stats {
    std::uint64_t window;          // window base, 0 without a window
    std::uint64_t mapped_pages;    // 4 KiB guest pages mapped inside the window
    std::uint64_t aliased_chunks;  // 16 KiB chunks aliased into the window
    std::uint64_t direct_reads, direct_writes; // pages whose loads/stores go direct
    std::uint64_t map_calls, unmap_calls, protect_calls; // HostMemory requests
    std::uint64_t kernel_calls, kernel_ns; // mapping system calls and their duration
    std::uint64_t failures;        // mappings the kernel refused (chunk left unaliased)
};
Stats WindowStats() noexcept;

// JIT faults redirected to an access fallback (dynarmic exception handler): races only.
std::uint64_t Faults() noexcept;

// Registers of an interrupted thread in a signal handler's context argument
// (targets without PS5_NATIVE, such as dynarmic, still build for the console).
inline std::uint64_t& ContextRip(void* context) noexcept {
#ifndef __linux__
    // The console's ucontext has 48 bytes the SDK header omits before the registers:
    // libkernel's __Ux86_64_setcontext restores rip from 0xe0 and rsp from 0xf8
    // (qualified by the 2026-09-20 native fault-recovery probe).
    return static_cast<std::uint64_t*>(context)[0xe0 / 8];
#else
    return *reinterpret_cast<std::uint64_t*>(&static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP]);
#endif
}
// Whether the interrupted access was a write (page-fault error code, bit 1).
inline bool ContextFaultWrite(void* context) noexcept {
#ifndef __linux__
    return (static_cast<std::uint64_t*>(context)[0xd8 / 8] & 2) != 0;  // FreeBSD mc_err, after the 64 bytes
#else
    return (static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_ERR] & 2) != 0;
#endif
}
inline std::uint64_t& ContextRsp(void* context) noexcept {
#ifndef __linux__
    return static_cast<std::uint64_t*>(context)[0xf8 / 8];
#else
    return *reinterpret_cast<std::uint64_t*>(&static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RSP]);
#endif
}
// (EglantinePS5) The interrupted thread's flags, and its general registers by FreeBSD's machine-context
// order: 0 rdi, 1 rsi, 2 rdx, 3 rcx, 4 r8, 5 r9, 6 rax, 7 rbx, 8 rbp, 9 r10 ... 14 r15 (rsp and rip
// above). The console's context: FreeBSD's machine context after 64 bytes (headless/crash_report.cpp).
inline constexpr unsigned ContextGprs = 15;
inline std::uint64_t& ContextFlags(void* context) noexcept {
#ifndef __linux__
    return static_cast<std::uint64_t*>(context)[0xf0 / 8];
#else
    return *reinterpret_cast<std::uint64_t*>(&static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_EFL]);
#endif
}
inline std::uint64_t& ContextGpr(void* context, unsigned index) noexcept {
#ifndef __linux__
    return static_cast<std::uint64_t*>(context)[8 + 1 + index];
#else
    static constexpr int linux_order[ContextGprs] = {REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8,  REG_R9,  REG_RAX, REG_RBX,
                                                     REG_RBP, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    return *reinterpret_cast<std::uint64_t*>(&static_cast<ucontext_t*>(context)->uc_mcontext.gregs[linux_order[index]]);
#endif
}

} // namespace Eden::Fastmem
