// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// (EglantinePS5) Host code (not the JIT's: the NVN direct renderer's front end and replay, and what
// they call) reads and writes the game's memory through the 64-bit window, at arena + address. The
// window shows a guest page only in 16 KiB pieces that lie in line with the backing; a piece that
// cannot be shown (out of step with the backing, scattered, no mapping or page table left) used to
// end the process when host code touched it: the JIT's accesses have the page-table path, host code
// had none (soak probe 1: nvnMemoryPoolBuilderSetDefaults zeroing a builder on a game thread's stack
// that MapMemory had left out of step).
//
// Such an access is now made through the backing, where every guest page can be reached: the
// faulting thread's register that holds the access's address is moved by the page's offset between
// the window and the backing for exactly one instruction (the trap flag: one single step), and moved
// back at the step's trap. The app's code is execute-only on the console, so the instruction cannot
// be read: the register is found by its value (the nearest pointer into the window at or below the
// address, then the next if the instruction faults again in the window), which needs nothing of the
// instruction's encoding (AVX stores, string copies, locked instructions, x87 all work alike) and
// keeps the access a single one on the real memory (atomics stay atomic, other threads see it).
// After the step, a register the instruction loaded is kept, one it moved on (a string copy) keeps
// the distance it moved; a moved value the instruction stored into the memory beside the access (an
// object storing its own address) is put back as the window address. Left: the flags of an
// instruction that compared the moved register itself (cmp %rdi, (%rdi)).
//
// Whether single steps work is tried once, the first time one is needed, by the thread that needs it
// (two traps in a row: the second proves that a handler's return keeps the flag); where they do not,
// the access ends the process as before. EDEN_FASTMEM64_STEP=0 turns this off.
#include <pthread.h>
#include <unistd.h>
#include <atomic>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include "../src/fastmem.h"

namespace Eden::WindowStep {

inline constexpr std::uint64_t TrapFlag = 0x100;
inline constexpr unsigned MaxMoves = 2;   // registers moved at once (a string copy's two sides)
inline constexpr unsigned MaxTries = 16;  // registers tried for one access
// How far a register may lie from the faulting address to be taken for its base: below it (a field
// of an object, an element of an array) or above it (a negative displacement).
inline constexpr std::uint64_t ReachBelow = std::uint64_t{256} << 20, ReachAbove = std::uint64_t{1} << 20;
// A moved register that the instruction changed by at most this much moved on with the access.
inline constexpr std::int64_t Drift = std::int64_t{1} << 20;
// The memory beside the access searched for a stored moved value (Redirect's reach).
inline constexpr std::uintptr_t Beside = 64;

struct Move {
    unsigned reg;            // fastmem.h ContextGpr index
    std::uint64_t value;     // the register's value before the step
    std::int64_t delta;      // backing - window, for the page
    std::uintptr_t lo, hi;   // the window range the delta holds for
    std::uintptr_t address;  // the faulting window address
    std::uint32_t tried;     // the registers tried for it (bits)
    bool write;              // the fault was a write
    bool tracked;            // a write-tracked page in [lo, hi)
};
struct Step {
    std::atomic<std::uintptr_t> owner{0};  // the stepping thread
    std::uint64_t rip;                     // the instruction
    std::uint64_t trap_flag;               // the flag as it was (a debugger's)
    unsigned moves, tries;
    Move move[MaxMoves];
};
inline Step steps[64];
// Counters (eden_window64_steps): accesses made, refused, registers tried again; single steps here.
inline std::atomic<std::uint64_t> done{0}, refused{0}, retries{0};
inline std::atomic<int> works{0};  // 0 not tried, 1 they work, 2 they do not
inline std::atomic<bool> enabled{false};  // set once the trap handler is in place (fastmem_handler.cpp)
inline std::atomic<std::uintptr_t> test_owner{0};
inline std::atomic<unsigned> test_traps{0};
inline std::atomic<int> testing{0};
inline std::atomic<unsigned> told{0};
// (EglantinePS5) Why the last step was refused (a literal), for the line of the fault that then ends the process
// (fastmem_handler.cpp): Tell's own lines stop after 32, and went to descriptor 2, which is not the log's.
inline std::atomic<const char*> last_refusal{"none refused"};

inline std::uintptr_t Self() noexcept { return (std::uintptr_t)pthread_self(); }

inline Step* Find(std::uintptr_t self) noexcept {
    for (Step& step : steps)
        if (step.owner.load(std::memory_order_acquire) == self) return &step;
    return nullptr;
}
inline Step* Claim(std::uintptr_t self) noexcept {
    for (Step& step : steps) {
        std::uintptr_t free = 0;
        if (step.owner.compare_exchange_strong(free, self, std::memory_order_acq_rel)) return &step;
    }
    return nullptr;
}

// One line on stderr for the first events (write(2): from a signal handler).
inline void Tell(const char* what, std::uintptr_t address, bool write, std::uint64_t rip, const char* detail) noexcept {
    if (what[0] == 'r') last_refusal.store(detail, std::memory_order_relaxed);
    if (told.fetch_add(1, std::memory_order_relaxed) >= 32) return;
    char line[320];
    const std::uintptr_t window = Fastmem::Window64Base();
    const int n = std::snprintf(line, sizeof(line), "EDEN_FASTMEM64_STEP %s guest=%#llx %s pc=%#llx: %s\n", what,
                                static_cast<unsigned long long>(address - window), write ? "write" : "read",
                                static_cast<unsigned long long>(rip), detail);
    // (stderr's own descriptor: the log file. Build 366's an adventure game run has no EDEN_FASTMEM64_STEP line at all, not
    //  the "done" of a step that worked nor the "refused" of the one that ended it, with host_steps=1.)
    if (n > 0) (void)!::write(fileno(stderr), line, static_cast<std::size_t>(n) < sizeof(line) ? static_cast<std::size_t>(n) : sizeof(line) - 1);
}

// The register most likely to hold the access's base: nearest to the address, at or below it first.
inline int Candidate(void* context, std::uintptr_t address, std::uint32_t tried, const Step& step, unsigned self_move) noexcept {
    const std::uintptr_t window = Fastmem::Window64Base();
    const std::uintptr_t window_end = window + (std::uintptr_t{1} << Fastmem::Window64Bits);
    int best = -1;
    std::uint64_t best_cost = ~std::uint64_t{0};
    for (unsigned reg = 0; reg < Fastmem::ContextGprs; ++reg) {
        if (tried & (1u << reg)) continue;
        bool held = false;  // moved for the other side of a string instruction
        for (unsigned i = 0; i < step.moves; ++i) held |= i != self_move && step.move[i].reg == reg;
        if (held) continue;
        const std::uint64_t value = Fastmem::ContextGpr(context, reg);
        if (value < window || value >= window_end) continue;
        std::uint64_t cost;
        if (value <= address) {
            if (address - value > ReachBelow) continue;
            cost = (address - value) * 2;
        } else {
            if (value - address > ReachAbove) continue;
            cost = (value - address) * 2 + 1;
        }
        if (cost < best_cost) best_cost = cost, best = static_cast<int>(reg);
    }
    return best;
}

// Puts every moved register back and the trap flag as it was; the step is over.
inline void Abort(Step& step, void* context) noexcept {
    for (unsigned i = step.moves; i-- > 0;) Fastmem::ContextGpr(context, step.move[i].reg) = step.move[i].value;
    auto& flags = Fastmem::ContextFlags(context);
    flags = (flags & ~TrapFlag) | step.trap_flag;
    step.moves = 0;
    step.owner.store(0, std::memory_order_release);
}

// A move for the access at `address`: its page's place in the backing, and the register moved there.
inline bool AddMove(Step& step, std::uintptr_t address, bool write, void* context, std::uint64_t rip) noexcept {
    const auto redirect = Fastmem::window64_redirect.load(std::memory_order_acquire);
    Move move{};
    const char* why = "no window";
    if (!redirect || !redirect(reinterpret_cast<void*>(address), write, &move.delta, &move.lo, &move.hi, &move.tracked, &why)) {
        Tell("refused", address, write, rip, why);
        return false;
    }
    const int reg = Candidate(context, address, 0, step, step.moves);
    if (reg < 0) {
        Tell("refused", address, write, rip, "no register holds an address near it");
        return false;
    }
    move.reg = static_cast<unsigned>(reg);
    move.value = Fastmem::ContextGpr(context, move.reg);
    move.address = address;
    move.write = write;
    move.tried = 1u << move.reg;
    Fastmem::ContextGpr(context, move.reg) = move.value + static_cast<std::uint64_t>(move.delta);
    step.move[step.moves++] = move;
    return true;
}

// Whether single steps work here: two traps in a row from the flag set by popf, the second after
// the first trap's handler returned with the flag still set (as a step's fault handler does).
inline bool SelfTest() noexcept {
    int expected = 0;
    if (testing.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        test_traps.store(0, std::memory_order_relaxed);
        test_owner.store(Self(), std::memory_order_release);
        // (Below the red zone: the code around may keep values there.)
        asm volatile("sub $128, %%rsp\n\t"
                     "pushfq\n\t"
                     "orq $0x100, (%%rsp)\n\t"
                     "popfq\n\t"
                     "nop\n\t"
                     "nop\n\t"
                     "nop\n\t"
                     "add $128, %%rsp"
                     ::: "memory", "cc");
        test_owner.store(0, std::memory_order_release);
        works.store(test_traps.load(std::memory_order_acquire) == 2 ? 1 : 2, std::memory_order_release);
    } else {
        // (another thread's test: a few instructions, and that thread may have lost its CPU to this one: slept for)
        for (unsigned turns = 0; works.load(std::memory_order_acquire) == 0;) {
            const timespec nap{0, 50000};
            if (++turns < 256) __builtin_ia32_pause();
            else nanosleep(&nap, nullptr);
        }
    }
    return works.load(std::memory_order_acquire) == 1;
}

// Whether this thread is in a step (a fault in it belongs to Begin, before anything else is tried).
inline bool Stepping() noexcept {
    return enabled.load(std::memory_order_relaxed) && Find(Self()) != nullptr;
}

// A window fault of host code that the window could not serve: true when the access will be made
// through the backing (return from the handler: the instruction runs once, then traps), false when
// it cannot be (the fault takes its course).
inline bool Begin(void* fault, bool write, void* context) noexcept {
    if (!enabled.load(std::memory_order_relaxed) || !context) return false;
    const auto address = reinterpret_cast<std::uintptr_t>(fault);
    const std::uint64_t rip = Fastmem::ContextRip(context);
    const std::uintptr_t self = Self();
    if (Step* step = Find(self)) {
        // A fault inside a step: the instruction did not complete.
        if (step->rip != rip) {
            Tell("refused", address, write, rip, "a fault in a step at another instruction");
            Abort(*step, context);
            refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        for (unsigned i = 0; i < step->moves; ++i) {
            Move& move = step->move[i];
            // The same address again: the register moved was not the access's base (the instruction
            // would have reached the backing). The next one. (Another address, even in the same page,
            // is the instruction's other side: a string copy within one page.)
            if (address != move.address) continue;
            Fastmem::ContextGpr(context, move.reg) = move.value;
            const int reg = ++step->tries < MaxTries ? Candidate(context, address, move.tried, *step, i) : -1;
            if (reg < 0) {
                Tell("refused", address, write, rip, "no register held the address");
                Abort(*step, context);
                refused.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            move.reg = static_cast<unsigned>(reg);
            move.value = Fastmem::ContextGpr(context, move.reg);
            move.tried |= 1u << move.reg;
            Fastmem::ContextGpr(context, move.reg) = move.value + static_cast<std::uint64_t>(move.delta);
            retries.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        // Another address: the instruction's other side (a string copy's source or destination).
        if (step->moves == MaxMoves || !AddMove(*step, address, write, context, rip)) {
            if (step->moves == MaxMoves) Tell("refused", address, write, rip, "a third page in one instruction");
            Abort(*step, context);
            refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }
    if (!SelfTest()) {
        Tell("refused", address, write, rip, "single steps do not work here");
        refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Step* step = Claim(self);
    if (!step) {
        Tell("refused", address, write, rip, "64 threads in a step");
        refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    step->rip = rip;
    step->moves = 0;
    step->tries = 0;
    auto& flags = Fastmem::ContextFlags(context);
    step->trap_flag = flags & TrapFlag;
    if (!AddMove(*step, address, write, context, rip)) {
        step->owner.store(0, std::memory_order_release);
        refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    flags |= TrapFlag;
    return true;
}

// A trace trap: the end of this thread's step (or of its self-test). False: not one of ours.
inline bool Trap(void* context) noexcept {
    const std::uintptr_t self = Self();
    if (test_owner.load(std::memory_order_acquire) == self) {
        // The first trap returns with the flag still set; the second clears it.
        if (test_traps.fetch_add(1, std::memory_order_acq_rel) + 1 >= 2) Fastmem::ContextFlags(context) &= ~TrapFlag;
        return true;
    }
    Step* step = Find(self);
    if (!step) return false;
    const std::uint64_t rip = step->rip;
    for (unsigned i = 0; i < step->moves; ++i) {
        const Move& move = step->move[i];
        const std::uint64_t moved = move.value + static_cast<std::uint64_t>(move.delta);
        std::uint64_t& reg = Fastmem::ContextGpr(context, move.reg);
        const auto drift = static_cast<std::int64_t>(reg - moved);
        // Moved on with the access (a string instruction), or untouched: back by the same offset. Else the
        // instruction loaded it: kept.
        if (drift >= -Drift && drift <= Drift) reg = move.value + static_cast<std::uint64_t>(drift);
        // A moved value stored beside the access (an object given its own address): the window's.
        const std::uintptr_t from = move.address - move.lo > Beside ? move.address - Beside : move.lo;
        const std::uintptr_t to = move.hi - move.address > Beside ? move.address + Beside : move.hi;
        for (std::uintptr_t at = from; at + 8 <= to; ++at) {
            auto* word = reinterpret_cast<std::uint64_t*>(at + static_cast<std::uintptr_t>(move.delta));
            std::uint64_t value;
            __builtin_memcpy(&value, word, 8);
            for (unsigned k = 0; k < step->moves; ++k) {
                const Move& other = step->move[k];
                if (value != other.value + static_cast<std::uint64_t>(other.delta)) continue;
                __builtin_memcpy(word, &other.value, 8);
                break;
            }
        }
        // Write-tracked pages the instruction may have written: their tracker takes them as written.
        if (move.tracked)
            if (const auto note = Fastmem::window64_note_written.load(std::memory_order_acquire))
                for (std::uintptr_t page = move.lo; page < move.hi; page += 0x1000) note(reinterpret_cast<void*>(page));
    }
    auto& flags = Fastmem::ContextFlags(context);
    flags = (flags & ~TrapFlag) | step->trap_flag;
    if (done.fetch_add(1, std::memory_order_relaxed) < 16)
        Tell("done", step->move[0].address, step->move[0].write, rip, "made through the backing");
    step->moves = 0;
    step->owner.store(0, std::memory_order_release);
    return true;
}

} // namespace Eden::WindowStep
