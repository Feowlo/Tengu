// SPDX-License-Identifier: GPL-3.0-or-later
// gang.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// A packed slot's units unpacked by several threads at once: the thread that faulted and helpers (EDEN_CRAM_GANG).
// Owns: the places a slot under way is offered at (gang_jobs), the helpers and their buffers.
// Lock: none of its own; whoever offers a slot holds the slot's lock and keeps its piece until GangUnpack is back.
// Called by: borrow.inc (UnitsGather, in a fault handler or a thread that unpacks ahead); the helpers start and stop with the prefetch threads.

// ---- (EglantinePS5) A slot's units unpacked by several threads ----
// (EDEN_CRAM_GANG, default 3: how many helpers, at most 3; 0: none, as before; read once.) With the 64-bit window a touch of a packed slot brings all
// of it back: 32 units of zstd, about 1.1 ms on the guest core that touched it, and the cores beside it wait where they want the
// same memory. An adventure game's scene change at 195 s takes 240 to 250 such faults within 0.6 s (279 ms in the handler and 103 ms of waits
// behind them in run 481) while the renderer has nothing to do. Which slots come next is not to be told: of those 240 only 8 were
// followed by a packed slot EDEN_CRAM_NEXT_AHEAD could ask for (run 481next, with 1.9 GiB free).
// So the work itself is shared: nothing is unpacked that was not asked for.
//
// A helper is on CPUs others use too and can lose its own at any moment, and a guest core must not wait for that. So a helper copies a unit's
// packed bytes out, unpacks into a buffer of its own while it holds nothing, and only then asks for the unit again and puts it in place. The
// offering thread takes units from the front, the helpers from the back; when none is left it gives the helpers GangPatienceNs and
// then unpacks what they still have itself. It waits without a limit only for a copy under way (at most 64 KiB).
//
// Between bursts a helper looks every 10 ms, for 50 ms after a slot was offered every 50 us: the first slots of a burst go as before.
// Memory: 128 KiB a helper. Line: EDEN_CRAM_GANG.
constexpr std::size_t GangMost = 3, GangJobs = 8;
constexpr std::uint64_t GangPatienceNs = 60'000, GangBurstNs = 50'000'000;
constexpr int GangLeastUnits = 4; // (fewer packed units are done before a helper has looked)
struct GangJob {
    std::atomic<bool> taken{false};      // a thread offers a slot here
    std::atomic<std::uint32_t> turn{0};  // odd: helpers may look at what follows
    std::atomic<unsigned> inside{0};     // helpers that read the packed bytes or write into the view now
    std::atomic<std::uint64_t> units{0}; // low half: units nobody has; high half: units helpers have
    const std::uint32_t* records = nullptr;
    const std::uint16_t* sizes = nullptr;
    const std::uint8_t* piece = nullptr;
    std::uint8_t* view = nullptr;
};
GangJob gang_jobs[GangJobs];
std::size_t gang_helpers = 0; // (set before gang_ready)
std::atomic<bool> gang_ready{false}, gang_stop{false};
std::atomic<std::uint64_t> gang_offered_ns{0}, gang_slots{0}, gang_units{0}, gang_helped{0}, gang_taken_back{0}, gang_ns{0};
std::thread gang_threads[GangMost];

// One unit of a slot on offer (a helper): false when there is none.
bool GangHelp(std::uint8_t* packed, std::uint8_t* unpacked) noexcept {
    for (GangJob& job : gang_jobs) {
        if ((job.turn.load(std::memory_order_relaxed) & 1) == 0 || static_cast<std::uint32_t>(job.units.load(std::memory_order_relaxed)) == 0) continue;
        job.inside.fetch_add(1, std::memory_order_seq_cst);
        const std::uint32_t turn = job.turn.load(std::memory_order_seq_cst);
        std::uint64_t bit = 0, now = (turn & 1) != 0 ? job.units.load(std::memory_order_acquire) : 0;
        while (static_cast<std::uint32_t>(now) != 0) {
            bit = std::uint64_t{0x80000000u} >> __builtin_clz(static_cast<std::uint32_t>(now)); // (the last one)
            if (job.units.compare_exchange_weak(now, (now & ~bit) | bit << 32, std::memory_order_acq_rel)) break;
            bit = 0;
        }
        if (bit == 0) {
            job.inside.fetch_sub(1, std::memory_order_release);
            continue;
        }
        const auto unit = static_cast<std::size_t>(__builtin_ctzll(bit));
        const std::size_t size = job.sizes[unit];
        std::memcpy(packed, job.piece + (job.records[unit] & UnitIndex), size);
        job.inside.fetch_sub(1, std::memory_order_release);
        const bool good = UnitUnzstd(unpacked, packed, size);
        // The unit again: the same slot is still on offer, and the unit was not taken back meanwhile. (One that did not unpack goes
        // back to the offering thread, which finds the same and says so.)
        job.inside.fetch_add(1, std::memory_order_seq_cst);
        if (job.turn.load(std::memory_order_seq_cst) == turn) {
            now = job.units.load(std::memory_order_acquire);
            while ((now & bit << 32) != 0) {
                if (!job.units.compare_exchange_weak(now, (now & ~(bit << 32)) | (good ? 0 : bit), std::memory_order_acq_rel)) continue;
                if (good) {
                    std::memcpy(job.view + unit * SwapUnit, unpacked, SwapUnit);
                    gang_helped.fetch_add(1, std::memory_order_relaxed);
                }
                break;
            }
        }
        job.inside.fetch_sub(1, std::memory_order_release);
        return true;
    }
    return false;
}

// The units in `mask` (packed ones all) of a slot into `view`, with the helpers' hands. False when one did not come back as it went.
bool GangUnpack(const std::uint32_t* records, const std::uint16_t* sizes, const std::uint8_t* piece, std::uint8_t* view, std::uint32_t mask) noexcept {
    const auto alone = [&](std::uint32_t units) noexcept {
        bool good = true;
        for (; units != 0 && good; units &= units - 1) {
            const auto unit = static_cast<std::size_t>(__builtin_ctz(units));
            good = UnitUnzstd(view + unit * SwapUnit, piece + (records[unit] & UnitIndex), sizes[unit]);
        }
        return good;
    };
    GangJob* job = nullptr;
    if (gang_ready.load(std::memory_order_acquire) && __builtin_popcount(mask) >= GangLeastUnits)
        for (std::size_t i = 0; i < GangJobs && job == nullptr; ++i)
            if (!gang_jobs[i].taken.exchange(true, std::memory_order_acquire)) job = &gang_jobs[i];
    if (job == nullptr) return alone(mask);
    const std::uint64_t start = SwapNow();
    job->records = records;
    job->sizes = sizes;
    job->piece = piece;
    job->view = view;
    job->units.store(mask, std::memory_order_relaxed);
    job->turn.fetch_add(1, std::memory_order_seq_cst);
    gang_offered_ns.store(start, std::memory_order_relaxed);
    bool good = true;
    std::uint64_t now = job->units.load(std::memory_order_acquire), idle_since = 0;
    while (now != 0 && good) {
        const auto left = static_cast<std::uint32_t>(now);
        if (left != 0) {
            if (!job->units.compare_exchange_weak(now, now & (now - 1), std::memory_order_acq_rel)) continue; // (the first one)
            good = alone(left & (0u - left));
            idle_since = 0;
        } else if (const std::uint64_t time = SwapNow(); idle_since == 0) {
            idle_since = time;
        } else if (time - idle_since < GangPatienceNs) {
            __builtin_ia32_pause();
        } else if (job->units.compare_exchange_strong(now, 0, std::memory_order_acq_rel)) {
            gang_taken_back.fetch_add(static_cast<std::uint64_t>(__builtin_popcountll(now)), std::memory_order_relaxed);
            good = alone(static_cast<std::uint32_t>(now >> 32));
        }
        now = job->units.load(std::memory_order_acquire);
    }
    job->turn.fetch_add(1, std::memory_order_seq_cst);
    for (unsigned turns = 0; job->inside.load(std::memory_order_seq_cst) != 0;) {
        if (turns < 256) __builtin_ia32_pause(), ++turns;
        else WaitTurn(turns);
    }
    job->taken.store(false, std::memory_order_release);
    gang_slots.fetch_add(1, std::memory_order_relaxed);
    gang_units.fetch_add(static_cast<std::uint64_t>(__builtin_popcount(mask)), std::memory_order_relaxed);
    gang_ns.fetch_add(SwapNow() - start, std::memory_order_relaxed);
    return good;
}

void GangLoop() {
    if (eden_cpu_seconds_label) eden_cpu_seconds_label("cram-gang"); // (headless/cpu_seconds.cpp)
    const std::unique_ptr<std::uint8_t[]> buffer{new (std::nothrow) std::uint8_t[2 * SwapUnit]};
    while (buffer && !gang_stop.load(std::memory_order_acquire)) {
        if (GangHelp(buffer.get(), buffer.get() + SwapUnit)) continue;
        const std::uint64_t last = gang_offered_ns.load(std::memory_order_relaxed);
        const timespec pause{0, last != 0 && last + GangBurstNs > SwapNow() ? 50'000 : 10'000'000};
        nanosleep(&pause, nullptr);
    }
}
[[maybe_unused]] void GangStart(std::size_t helpers) {
    gang_helpers = std::min(helpers, GangMost);
    if (gang_helpers == 0) return;
    gang_stop.store(false, std::memory_order_release);
    for (std::size_t i = 0; i < gang_helpers; ++i) gang_threads[i] = std::thread(GangLoop);
    gang_ready.store(true, std::memory_order_release);
}
[[maybe_unused]] void GangStop() noexcept {
    gang_ready.store(false, std::memory_order_release); // (a slot on offer now is finished by the thread that offers it)
    gang_stop.store(true, std::memory_order_release);
    for (auto& thread : gang_threads)
        if (thread.joinable()) thread.join();
}
// The EDEN_CRAM_GANG line: so far, every 10 s or so and only when a slot was shared since (the keeper's thread).
[[maybe_unused]] void GangReport() noexcept {
    static std::uint64_t last_ns = 0, told = 0;
    const std::uint64_t now = SwapNow(), slots = gang_slots.load(std::memory_order_relaxed);
    if (slots == told || now - last_ns < 10'000'000'000ull) return;
    last_ns = now;
    told = slots;
    char line[256];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_CRAM_GANG so far: slots=%llu units=%llu by_helpers=%llu taken_back=%llu unpack_us_a_slot=%llu helpers=%zu\n", (unsigned long long)slots,
        (unsigned long long)gang_units.load(std::memory_order_relaxed), (unsigned long long)gang_helped.load(std::memory_order_relaxed),
        (unsigned long long)gang_taken_back.load(std::memory_order_relaxed),
        (unsigned long long)(gang_ns.load(std::memory_order_relaxed) / slots / 1000), gang_helpers);
    if (length > 0) Report(line);
}
