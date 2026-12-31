// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstring>
#include <cstddef>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstdint>
#include <memory>
#include <mutex>
#include <sys/mman.h>

extern "C" int eden_flex_room(std::size_t bytes); // (src/thread_start.c)
extern "C" std::size_t eden_flex_keep(void);
#if defined(__PROSPERO__) || defined(PS5_NATIVE)
extern "C" std::int32_t sceKernelReserveVirtualRange(void**, std::size_t, int, std::size_t);
extern "C" std::int32_t sceKernelMapDirectMemory(void**, std::size_t, int, int, std::int64_t, std::size_t);
extern "C" int eden_direct_raw(std::size_t bytes, std::int64_t* physical); // (src/direct_memory.c)
#endif

namespace Eden {
#if defined(__PROSPERO__) || defined(PS5_NATIVE)
// (EglantinePS5) EDEN_FIBER_STACK_KIB (default 256; 0: as before): a fiber stack is 2 MiB of address space, of which
// only the top so many KiB have memory at first; the rest comes 64 KiB and more at a time as the stack gets there.
// Every stack had its 2 MiB at once: a game's ~163 fibers took all the flexible memory that can be mapped (168 MiB)
// and 158 MiB of the heap beside it (EDEN_THREADS in run 442; 184 in a racing game), nearly all of it never used.
//   - The stacks lie in one reserved range, each above 64 KiB that never get memory (an overflow is a fault there, as
//     at the guard page before).
//   - Memory is always one piece from the lowest address touched up to the stack's top, so whatever lies above the stack
//     pointer once a call was made has it: no system call is handed a buffer without memory. (The kernel's own copy
//     into a page without memory would fail with EFAULT and not grow the stack. But a system call is made in a function of
//     the system's library: the call to it writes its return address below every local of the caller, that write is
//     the program's and faults, and the piece then reaches from there up over the whole buffer, touched or not. Checked on
//     Linux with read() and recvmsg() into untouched locals of 1.2 and 1.5 MB. It does not hold for a `syscall`
//     instruction inlined into the function that has the buffer: there is none in the app's code, and none may come.)
//   - The kernel also writes a signal's frame: each handler that can run on a guest core has SA_ONSTACK.
//   - A fault below that piece comes to Fault(), first thing in the fault handlers (fastmem_handler.cpp,
//     guest_memory_service.inc, crash_report.cpp). Fibers run only on the guest cores' threads, which take signals on a stack
//     of their own (crash_report.h, UseSignalStack); a handler's own access below the piece comes the same way.
//     Nothing there but atomics and system calls: the fault can come with any lock held.
//   - New memory is flexible memory (eden_flex_keep and EDEN_THREAD_FLEX_KEEP_MIB leave room for it), else direct memory.
//     With neither, the fault goes on to the crash report (alive record: fiber_stack_refused).
class StackArena {
public:
    static constexpr std::size_t Size = std::size_t{2} << 20, Gap = 65536, Stride = Size + Gap, Step = 65536, Slots = 512;
    static std::size_t First() noexcept { // the memory a stack starts with
        static const std::size_t first = [] {
            const char* const value = std::getenv("EDEN_FIBER_STACK_KIB");
            const long kib = value && *value ? std::strtol(value, nullptr, 10) : 256;
            if (kib <= 0) return std::size_t{0};
            const std::size_t bytes = (static_cast<std::size_t>(kib) * 1024 + Step - 1) / Step * Step;
            return bytes < Size / 2 ? bytes : Size / 2;
        }();
        return first;
    }
    static unsigned char* Take() noexcept {
        const std::size_t first = First();
        if (first == 0) return nullptr;
        std::lock_guard lock{mutex};
        if (base.load(std::memory_order_relaxed) == 0) {
            if (failed) return nullptr;
            void* at = reinterpret_cast<void*>(0x1000000000ull); // (memory_pages.cpp: cpu_mapping_hint)
            if (sceKernelReserveVirtualRange(&at, Slots * Stride, 0, Step) != 0) {
                failed = true;
                return nullptr;
            }
            for (auto& low : lows) low.store(Size, std::memory_order_relaxed);
            base.store(reinterpret_cast<std::uintptr_t>(at), std::memory_order_release);
        }
        if (free_count == 0 && next == Slots) return nullptr;
        const unsigned slot = free_count != 0 ? free_slots[free_count - 1] : next;
        if (lows[slot].load(std::memory_order_relaxed) == Size) { // (else the memory of the stack that was here before)
            if (!eden_flex_room(first + eden_flex_keep()) || !Flexible(At(slot) + Size - first, first)) return nullptr;
            lows[slot].store(Size - first, std::memory_order_release);
            held.fetch_add(first, std::memory_order_relaxed);
        }
        if (free_count != 0) --free_count;
        else ++next;
        live.fetch_add(1, std::memory_order_relaxed);
        return reinterpret_cast<unsigned char*>(At(slot));
    }
    static void Give(const unsigned char* stack) noexcept {
        std::lock_guard lock{mutex};
        const unsigned slot = static_cast<unsigned>((reinterpret_cast<std::uintptr_t>(stack) - base.load(std::memory_order_relaxed)) / Stride);
        const std::size_t low = lows[slot].load(std::memory_order_relaxed), top = Size - First();
        if (low < top && !direct[slot]) { // it grew: back to what a stack starts with
            void* at = reinterpret_cast<void*>(At(slot) + low);
            if (sceKernelReserveVirtualRange(&at, top - low, MAP_FIXED, 16384) == 0) {
                lows[slot].store(top, std::memory_order_release);
                held.fetch_sub(top - low, std::memory_order_relaxed);
            }
        }
        free_slots[free_count++] = static_cast<std::uint16_t>(slot);
        live.fetch_sub(1, std::memory_order_relaxed);
    }
    // A fault at `address`: true when it was a stack without memory there, which has it now (the access repeats).
    static bool Fault(const void* address) noexcept {
        const std::uintptr_t start = base.load(std::memory_order_acquire), at = reinterpret_cast<std::uintptr_t>(address);
        if (start == 0 || at < start || at - start >= Slots * Stride) return false;
        const unsigned slot = static_cast<unsigned>((at - start) / Stride);
        if (at < At(slot)) return false; // the gap below the stack: it overflowed
        const std::size_t offset = at - At(slot);
        while (busy[slot].exchange(true, std::memory_order_acquire)) __builtin_ia32_pause(); // (another thread that reads this stack)
        const std::size_t low = lows[slot].load(std::memory_order_relaxed);
        bool ok = false;
        if (low == Size) {
            // (no stack here)
        } else if (offset >= low) {
            ok = ++repeats[slot] < 16; // (it got memory between the fault and here; not again and again)
        } else {
            repeats[slot] = 0;
            std::size_t to = offset / Step * Step;
            if (to >= Step) to -= Step;
            ok = Flexible(At(slot) + to, low - to);
            if (!ok && (ok = Direct(At(slot) + to, low - to))) {
                direct[slot] = true;
                directs.fetch_add(1, std::memory_order_relaxed);
            }
            if (ok) {
                lows[slot].store(to, std::memory_order_release);
                held.fetch_add(low - to, std::memory_order_relaxed);
                grown.fetch_add(1, std::memory_order_relaxed);
                std::size_t most = deepest.load(std::memory_order_relaxed);
                while (Size - to > most && !deepest.compare_exchange_weak(most, Size - to, std::memory_order_relaxed)) {}
            } else {
                refused.fetch_add(1, std::memory_order_relaxed);
            }
        }
        busy[slot].store(false, std::memory_order_release);
        return ok;
    }
    // For the EDEN_THREADS line: stacks in use, bytes of memory they (and those kept for the next) have, times one
    // grew, the most one had, growths in direct memory, growths refused.
    inline static std::atomic<unsigned long long> live{}, held{}, grown{}, directs{}, refused{};
    inline static std::atomic<std::size_t> deepest{};
private:
    static std::uintptr_t At(unsigned slot) noexcept { return base.load(std::memory_order_relaxed) + slot * Stride + Gap; }
    static bool Flexible(std::uintptr_t at, std::size_t bytes) noexcept {
        const int saved = errno;
        void* const got = mmap(reinterpret_cast<void*>(at), bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        errno = saved;
        return got == reinterpret_cast<void*>(at);
    }
    static bool Direct(std::uintptr_t at, std::size_t bytes) noexcept {
        std::int64_t physical = -1;
        if (eden_direct_raw(bytes, &physical) != 0) return false;
        void* where = reinterpret_cast<void*>(at);
        return sceKernelMapDirectMemory(&where, bytes, PROT_READ | PROT_WRITE, MAP_FIXED, physical, 16384) == 0 &&
               where == reinterpret_cast<void*>(at);
    }
    inline static std::mutex mutex;
    inline static std::atomic<std::uintptr_t> base{};
    inline static bool failed{};
    inline static std::array<std::atomic<std::size_t>, Slots> lows{}; // offset of the lowest byte with memory (Size: none)
    inline static std::array<std::atomic<bool>, Slots> busy{};
    inline static std::array<unsigned char, Slots> repeats{};
    inline static std::array<bool, Slots> direct{};
    inline static std::array<std::uint16_t, Slots> free_slots{};
    inline static unsigned free_count{}, next{};
};
#endif
// Keep the full guest-callback stack size. Anonymous CPU mappings use the console's
// flexible pool, leaving direct memory for guest RAM and GPU resources. Guard pages
// surround the usable stack. Exhaustion falls back to the existing heap domain.
class FiberStack {
public:
    FiberStack() = default;
    FiberStack(const FiberStack&) = delete;
    FiberStack& operator=(const FiberStack&) = delete;
    ~FiberStack() {
#if defined(__PROSPERO__) || defined(PS5_NATIVE)
        if (arena) {
            StackArena::Give(base);
            return;
        }
#endif
        if (mapping) {
            if (munmap(mapping, bytes + 2 * GuardBytes)) std::abort();
            flexible_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        } else if (fallback) {
            if (std::memcmp(fallback.get(), Canary.data(), CanaryBytes) ||
                std::memcmp(base + bytes, Canary.data(), CanaryBytes)) std::abort();
            fallback_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        }
    }
    void Allocate(std::size_t size) {
        if (!size || size % GuardBytes || bytes) std::abort();
        bytes = size;
#if defined(__PROSPERO__) || defined(PS5_NATIVE)
        if (size == StackArena::Size && (base = StackArena::Take()) != nullptr) {
            arena = true;
            allocations.fetch_add(1, std::memory_order_relaxed);
            return;
        }
#endif
        // (EglantinePS5) EDEN_FIBER_FLEX_KEEP_MIB (default 32; 0: none): a fiber stack takes the
        // flexible pool only while that much of it can still be mapped after it. A game's ~128 guest
        // threads took it all at boot, and what else needs it (a new thread's stack when the pool has
        // none, the system's libraries) has no recovery there, while the direct memory the heap takes
        // can be won back (packing, the swap file). The room is asked for by mapping it: the free size
        // the system tells counts pages in use only (204 MiB with ~200 MiB of these stacks mapped), so
        // the check that read it never held a stack back (src/thread_start.c).
        const std::size_t keep = eden_flex_keep();
        const bool flex_room = keep == 0 || eden_flex_room(bytes + 2 * GuardBytes + keep);
        void* reserved = !flex_room ? MAP_FAILED : mmap(nullptr, bytes + 2 * GuardBytes, PROT_NONE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (reserved != MAP_FAILED) {
            auto* usable = static_cast<unsigned char*>(reserved) + GuardBytes;
            if (mprotect(usable, bytes, PROT_READ | PROT_WRITE) == 0) {
                mapping = reserved;
                base = usable;
                flexible_bytes.fetch_add(bytes, std::memory_order_relaxed);
            } else if (munmap(reserved, bytes + 2 * GuardBytes)) {
                std::abort();
            }
        }
        if (!base) {
            fallback.reset(new unsigned char[bytes + 2 * CanaryBytes]);
            base = fallback.get() + CanaryBytes;
            std::memcpy(fallback.get(), Canary.data(), CanaryBytes);
            std::memcpy(base + bytes, Canary.data(), CanaryBytes);
            fallback_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
        const auto count = allocations.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((count & (count - 1)) == 0) {
            std::fprintf(stderr, "EDEN_FIBER_STACK allocations=%llu flexible=%llu fallback=%llu stack_bytes=%zu\n",
                         count, flexible_bytes.load(), fallback_bytes.load(), bytes);
        }
    }
    unsigned char* data() noexcept { return base; }
    std::size_t size() const noexcept { return bytes; }
    inline static std::atomic<unsigned long long> flexible_bytes{}, fallback_bytes{}, allocations{};
    static constexpr std::size_t GuardBytes = 16384;
private:
    inline static constexpr std::array<unsigned long long, 2> Canary{
        0x8d569a12e3c047bfULL, 0x729db60f24e1ac83ULL};
    static constexpr std::size_t CanaryBytes = sizeof(Canary);
    bool arena{};
    void* mapping{};
    unsigned char* base{};
    std::size_t bytes{};
    std::unique_ptr<unsigned char[]> fallback;
};
} // namespace Eden
