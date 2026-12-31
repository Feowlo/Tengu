// SPDX-License-Identifier: GPL-3.0-or-later
// handler.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The fault handler: HandleGuestWriteFault makes the slot under a fault accessible, whatever its state; the service's signal; a range's tables (AddStates).
// Owns: the counts of each thread's faults (eden_guest_thread_faults, the renderer's hitch report).
// Lock: takes the slot's lock. It runs in a signal handler: no malloc, no mutex that a thread may hold while it touches the guest's memory.
// Called by: the signal handler (ServiceSignal).

// [0] faults that found their slot (HandleGuestWriteFault below), [1] their ns in the handler (with
// the wait for a slot another thread was changing), [2] of them those on a Packed or Idle slot (an
// unpack: zstd units, LZ4, the swap store; or a wake), [3] their ns. The NVN direct renderer's hitch
// report reads the replay thread's around its new-texture path (vka_tex.c): a texture's storage read
// there through the backing faults here when the service packed it (the backing is the slot itself).
namespace {
thread_local std::uint64_t thread_faults[4];
thread_local std::uint64_t thread_fault_kinds[4]; // of [2] and [3]: one unit of a slot in units: faults, ns; a lent block (EDEN_CRAM_BORROW_MIB): faults, ns
}
extern "C" void eden_guest_thread_fault_kinds(unsigned long long out[4]) noexcept {
    for (int i = 0; i < 4; ++i) out[i] = thread_fault_kinds[i];
}
extern "C" void eden_guest_thread_faults(unsigned long long out[4]) noexcept {
    for (int i = 0; i < 4; ++i) out[i] = thread_faults[i];
}

// A fault at `address`: true when it was an access to a slot of the guest's memory that can now
// succeed (the faulting instruction repeats), false for anything else. `write`: 1 a write, 0 a
// read, -1 not known (taken as a write).
bool HandleGuestWriteFault(void* fault, int write) noexcept {
    auto address = reinterpret_cast<std::uintptr_t>(fault);
    if (const auto expected = probe_expected.load(std::memory_order_acquire); expected != 0 && address != expected) {
        probe_mismatch.store(true, std::memory_order_relaxed);
        address = expected;
    }
    SparseRange* const range = WriteRangeOf(address);
    if (range == nullptr) return false;
    const std::size_t slot = (address - range->begin.load(std::memory_order_relaxed)) / SparseSlot;
    // The same address faulting again and again with nothing to change is not a slot to promote
    // but a real fault. A promotion starts the count again (below).
    static thread_local std::uintptr_t last = 0;
    static thread_local unsigned repeats = 0;
    repeats = address == last ? repeats + 1 : 1;
    last = address;
    if (repeats > 16) {
        repeats = 0;
        Note("EDEN_CRAM refused a write: 17 faults in a row at one address, its slot unchanged\n");
        return false;
    }
    counters.faults.fetch_add(1, std::memory_order_relaxed);
    struct FaultTime { // (EglantinePS5: eden_guest_thread_faults, above; every return from here on)
        std::uint64_t t0 = SwapNow();
        std::uint64_t units0 = thread_swap_units; // (EglantinePS5: EDEN_SWAP_IN, the store's units this fault read)
        std::uint64_t wait_ns = 0;                // (and the wait for another thread's work on the slot)
        std::uint8_t holder = 0;
        bool cold = false, waited = false;
        signed char kind = -1; // (thread_fault_kinds: 0 a unit, 1 a lent block)
        ~FaultTime() {
            const std::uint64_t ns = SwapNow() - t0;
            thread_faults[0]++;
            thread_faults[1] += ns;
            if (cold) {
                thread_faults[2]++;
                thread_faults[3] += ns;
                if (kind >= 0) {
                    thread_fault_kinds[kind * 2]++;
                    thread_fault_kinds[kind * 2 + 1] += ns;
                }
            }
            NoteSwapInFault(ns, thread_swap_units - units0, waited, wait_ns, holder);
#ifdef PS5_NATIVE
            if ((cold || waited) && SwapThreadClass() == WaitRenderer) AheadNoteFault(slot, ns, waited, wait_ns);
#endif
        }
        std::size_t slot; // (EglantinePS5: AheadNoteFault)
    } fault_time;
    fault_time.slot = slot;
    const bool waited = LockSlotTimed(*range, slot, &fault_time.wait_ns, &fault_time.holder);
    fault_time.waited = waited;
    const std::uint8_t state = SlotState(*range, slot);
    fault_time.cold = state == SlotPacked || state == SlotIdle;
    bool in_units = state == SlotHoled; // (units of its own to look at, as below)
#ifdef PS5_NATIVE
    if (const PackedSlot* const packed = packed_slots.load(std::memory_order_acquire); state == SlotPacked && packed != nullptr)
        in_units = packed[slot].units;
#endif
    if (waited && !in_units) {
        // Someone changed the slot meanwhile (or is mapping it again): the access may now succeed,
        // and a read must never make a Fine slot whole. It faults again if it was a write.
        // (Not so for a slot in units: who held it brought back a unit, maybe another one. This
        // unit is looked at now, under the lock; returning to fault again could lose the lock to
        // other units' threads 16 times running and be refused.)
        UnlockSlot(*range, slot, state);
        return true;
    }
    std::uint8_t to = SlotOwn;
    bool kept_clean = false;
    const auto promote = [&]() noexcept {
        bool done = true;
        if (state == SlotFine) {
            done = PromoteFine(*range, slot);
        } else if (state == SlotZero) {
            done = PromoteZero(*range, slot);
            if (done) {
                counters.promotions.fetch_add(1, std::memory_order_relaxed);
                NoteWriter();
            }
        } else if (state == SlotShared) {
            done = PromoteShared(*range, slot);
        } else if (state == SlotPacked) {
#ifdef PS5_NATIVE
            // In units: the unit touched comes back, the slot stays Packed (a read that faults
            // again at once is taken for a write, as for a Clean slot below).
            // (EglantinePS5, EDEN_CRAM_BORROW_MIB: a renderer's read borrows a block, the slot stays as it is; so does
            // any thread's read that finds it borrowed by now.)
            if (in_units && write == 0 && repeats <= 1 &&
                (IsBorrowed(slot) || (SwapThreadClass() == WaitRenderer && BorrowSlot(*range, slot)))) {
                to = SlotPacked;
                kept_clean = true;
                fault_time.kind = 1;
                return true;
            }
            if (in_units) fault_time.kind = 0;
            if (in_units) {
                done = UnitBack(*range, slot, address, write != 0 || repeats > 1, &to, &kept_clean);
                if (done && to == SlotPacked) UnitsBackNext(*range, slot, (address - SlotAddress(*range, slot)) / SwapUnit);
                if (done && to == SlotPacked && !kept_clean && SlotPinned(slot)) PinnedUnitCameBack(*range, slot); // (EDEN_CRAM_BURST_AHEAD)
            } else
#endif
            done = UnpackSlot(*range, slot, &to);
            if (done) CountUnpacker(slot);
        } else if (state == SlotHoled) {
            // (EDEN_CRAM_PIN_CHECK) The unit touched, no other.
            const std::uint32_t unit = PinUnitMask(address - SlotAddress(*range, slot), 1);
            if (PinUnmark(*range, slot, unit, write == 0 ? PinRead : PinWrite) != 0) to = SlotHoled;
        } else if (state == SlotIdle) {
            to = WakeIdle(*range, slot); // any access: Own again, or Clean (a write there faults once more)
        } else if (state == SlotClean) {
            // Only a write faults on a Clean slot. A read that got here faulted while the slot was
            // Idle, and another thread woke it first: it can be read as it is, and keeps its copy
            // in the swap store (dropped for a read, the slot would also count as written again).
            // Should the fault's write bit ever be wrong, the access faults here again at once,
            // and is then taken for the write it is.
            if (write == 0 && repeats > 1) clean_refaults.fetch_add(1, std::memory_order_relaxed);
            if (write != 0 || repeats > 1) done = MakeDirty(*range, slot);
            else to = SlotClean, kept_clean = true, clean_late_reads.fetch_add(1, std::memory_order_relaxed);
        }
        return done;
    };
    bool ok = promote();
    if (!ok) ok = WaitForBlock(promote);
    UnlockSlot(*range, slot, ok ? to : state);
    // (EglantinePS5, EDEN_SWAP_PREFETCH: a slot read back from the store: the next ones too, on the prefetch threads)
    if (ok && thread_swap_units != fault_time.units0) PrefetchAfterFault(*range, slot);
    if (ok && state == SlotPacked && to != SlotPacked) ColdSlotCameBack(*range, slot); // (EDEN_CRAM_NEXT_AHEAD)
    if (!ok) {
        counters.failures.fetch_add(1, std::memory_order_relaxed);
        if (&eden_alive_note != nullptr) eden_alive_note(3, "cram_out_of_memory state address", state, address);
        Note("EDEN_CRAM out of memory: a written slot of the guest's memory found no block\n");
    } else if (state != SlotOwn && !kept_clean) {
        // The slot was made writable. A game that writes one place each time its slot was given
        // back (cleared, freed or scanned) faults there again and again over a session, each time
        // with something to do: counted as repeats, the 17th such write ended the game after
        // 15 to 60 minutes (Swordpdf/ProsperoEden#246).
        repeats = 0;
    }
    return ok;
}

namespace {
struct sigaction service_previous_segv{}, service_previous_bus{};

void ServiceSignal(int signal, siginfo_t* info, void* context) {
    // (A guest thread's stack that grows: headless/fiber_stack.h. Before the look at the stack below.)
    if (&eden_fiber_stack_fault != nullptr && info && eden_fiber_stack_fault(info->si_addr)) return;
#ifdef PS5_NATIVE
    fault_in_app_code = false;
    for (std::uintptr_t& pc : fault_pcs) pc = 0;
    // The writer's calls are looked for on its stack only for a write to the guest's memory, the
    // service's to answer: any other fault may be one of that stack itself (run out, or given back
    // under the thread), and reading it here faulted again inside the handler, where the signal is
    // blocked: the system ended the process with no crash report (an older racing game with CTGP-DX,
    // a 32-bit game with Skyline plugins, on CPUCore_0 as it started).
    const auto fault_at = reinterpret_cast<std::uintptr_t>(info ? info->si_addr : nullptr);
    if (context != nullptr && (WriteRangeOf(fault_at) != nullptr || probe_expected.load(std::memory_order_relaxed) != 0)) {
        const auto low = reinterpret_cast<std::uintptr_t>(__eden_text_start) + 8;
        const auto high = reinterpret_cast<std::uintptr_t>(__eden_text_end);
        const std::uintptr_t rip = Eden::Fastmem::ContextRip(context);
        fault_in_app_code = rip >= low && rip < high;
        const auto* stack = reinterpret_cast<const std::uintptr_t*>(Eden::Fastmem::ContextRsp(context));
        std::size_t found = 0;
        // Never past the page (16 KiB) that holds the stack pointer: a thread's stack can end a few
        // hundred bytes above it, and what lies after it is not mapped.
        const auto page_end = ((reinterpret_cast<std::uintptr_t>(stack) | 0x3FFFu) + 1);
        const auto room = static_cast<unsigned>((page_end - reinterpret_cast<std::uintptr_t>(stack)) / sizeof(std::uintptr_t));
        for (unsigned i = 0; i < 160 && i < room && found < WriterPcs; ++i) {
            if (stack[i] >= low && stack[i] < high && (found == 0 || fault_pcs[found - 1] != stack[i])) {
                fault_pcs[found++] = stack[i];
            }
        }
    }
#endif
    if (HandleGuestWriteFault(info ? info->si_addr : nullptr, context ? Eden::Fastmem::ContextFaultWrite(context) : -1)) return;
    const struct sigaction& previous = signal == SIGSEGV ? service_previous_segv : service_previous_bus;
    if (previous.sa_flags & SA_SIGINFO) {
        previous.sa_sigaction(signal, info, context);
    } else if (previous.sa_handler == SIG_DFL) {
        std::signal(signal, SIG_DFL); // the faulting instruction repeats and ends the process
    } else if (previous.sa_handler != SIG_IGN) {
        previous.sa_handler(signal);
    }
}

bool InstallServiceSignal() noexcept {
    static std::once_flag once;
    static bool installed = false;
    std::call_once(once, [] {
        struct sigaction action{};
        action.sa_sigaction = ServiceSignal;
        // SA_ONSTACK: on a guest core's own signal stack (crash_report.h UseSignalStack), as the
        // fastmem handler, should this be the handler the signal reaches first. SA_NODEFER: a fault
        // inside a handler comes back and reaches the fastmem handler's report of it (fastmem_handler.cpp).
        action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&action.sa_mask);
        installed = sigaction(SIGSEGV, &action, &service_previous_segv) == 0 &&
                    sigaction(SIGBUS, &action, &service_previous_bus) == 0;
    });
    return installed;
}

// Gives a range slot states (a guest range, or the self-test's).
bool AddStates(SparseRange& range) noexcept {
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    auto* state = new (std::nothrow) std::atomic<std::uint8_t>[slots];
    auto* fine = state ? new (std::nothrow) std::uint16_t[slots]() : nullptr;
    auto* fine_after = fine ? new (std::nothrow) std::uint32_t[slots]() : nullptr;
    auto* aliases = fine_after && range.guest ? new (std::nothrow) std::uintptr_t[slots * AliasesPerSlot]() : nullptr;
    if (fine_after == nullptr || (range.guest && aliases == nullptr)) {
        delete[] state;
        delete[] fine;
        delete[] fine_after;
        return false;
    }
    range.fine = fine;
    range.fine_after = fine_after;
    range.fine_zero = range.guest ? new (std::nothrow) std::uint64_t[slots * 2]() : nullptr;  // (none: no Fine pieces in the window)
    range.aliases = aliases;
    for (std::size_t slot = 0; slot < slots; ++slot)
        state[slot].store(range.owned[slot].load(std::memory_order_relaxed) ? SlotOwn : SlotZero, std::memory_order_relaxed);
    range.state = state;
    return true;
}

