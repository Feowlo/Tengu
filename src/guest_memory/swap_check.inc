// SPDX-License-Identifier: GPL-3.0-or-later
// swap_check.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The swap store checked on the PC: eden_swap_check. Not in the console's build.
// Owns: nothing that a session uses. Lock: none, it runs alone. Called by: headless/memory_check.cpp.
// (It closes the unnamed namespace for its function and opens it again.)

#ifndef PS5_NATIVE
extern std::mutex pack_mutex;
// The host's check (below): the store as a session that has not started finds it.
void SwapCheckReset() noexcept {
    if (swap_job.left) (void)SwapJobWait(false), (void)SwapJobSettle();
    swap_gather_kept = 0;
    if (swap_store_fd >= 0) close(swap_store_fd);
    if (swap_index_fd >= 0) close(swap_index_fd);
    swap_store_fd = swap_index_fd = -1;
    for (unsigned part = 0, parts = swap_parts.exchange(0); part < parts; ++part) close(swap_part_fd[part]);
    swap_parts_opened.store(0);
    swap_count = swap_limit = swap_cap = swap_carried = 0;
    if (asset_store_fd >= 0) close(asset_store_fd);
    if (asset_index_fd >= 0) close(asset_index_fd);
    asset_store_fd = asset_index_fd = -1;
    asset_count = asset_carried = asset_limit = 0;
    swap_state.store(0, std::memory_order_release);
    swap_off_why.store("not needed yet", std::memory_order_release);
    for (auto* counter : {&swap_written, &swap_appended, &swap_found, &swap_zero_units}) counter->store(0, std::memory_order_relaxed);
    for (auto* counter : {&swap_looks, &swap_look_max_ns, &swap_live_seen, &swap_rewritten_units, &swap_found_free, &swap_no_run})
        counter->store(0, std::memory_order_relaxed); // (EDEN_SWAP_REUSE; what is free starts anew with SwapStart)
}
} // namespace

// The host's check of the swap store's own parts (headless/memory_check.cpp): a slot there and back,
// its units found again without a write (in the same session and in the next), units of zeroes and
// twins, a changed byte in the store, the budget and its refill, the store's limit and the
// storage's, an index ahead of its store, and when the store starts over. `folder`: where the store
// may be made. Returns 0, or the number of the step that failed.
// (EglantinePS5) And a full store written again over the slots nothing refers to (EDEN_SWAP_REUSE; off in the sessions
// before those steps, which expect a store that only appends).
extern "C" int eden_swap_check(const char* folder) noexcept {
    char path[400], store[420], index[420];
    if (std::snprintf(path, sizeof(path), "%s/swap", folder) >= static_cast<int>(sizeof(path))) return 1;
    std::snprintf(store, sizeof(store), "%s/store.bin", path);
    std::snprintf(index, sizeof(index), "%s/index.bin", path);
    const auto session = [&](const char* limit_mib, const char* burst_mib, const char* start_over_hours = "0",
                             const char* rate_mib_hour = "0", const char* keep_free_mib = "0", const char* reuse = "0") noexcept {
        SwapCheckReset();
        setenv("EDEN_SWAP_REUSE", reuse, 1);
        setenv("EDEN_SWAP_REUSE_EVERY_MS", "0", 1); // (a look whenever one is due)
        setenv("EDEN_SWAP_START_OVER_HOURS", start_over_hours, 1);
        setenv("EDEN_SWAP_START_OVER_EACH_LAUNCH", "0", 1);   // (the check's sessions carry the store as it expects)
        setenv("EDEN_SWAP_DIR", path, 1);
        setenv("EDEN_SWAP_MIB", limit_mib, 1);
        setenv("EDEN_SWAP_KEEP_FREE_MIB", keep_free_mib, 1);
        setenv("EDEN_SWAP_RATE_MIB_HOUR", rate_mib_hour, 1);
        setenv("EDEN_SWAP_BURST_MIB", burst_mib, 1);
        setenv("EDEN_SWAP_READS_FIRST", "0", 1); // (else a background write just after a read is left for later: step 12)
        return SwapStart();
    };
    const std::lock_guard lock{pack_mutex};
    int failed = 0;
    auto expect = [&failed, step = 1](bool value) mutable noexcept {
        ++step;
        if (!value && failed == 0) failed = step;
        return value;
    };
    const auto file_size = [](const char* name) noexcept -> long long {
        struct stat status {};
        return stat(name, &status) == 0 ? static_cast<long long>(status.st_size) : -1;
    };
    // A slot of the guest's memory: unit 0 of zeroes, unit 5 the same bytes as unit 4, the rest random.
    std::vector<std::uint8_t> slot(SparseSlot), back(SparseSlot);
    std::uint64_t seed = 0x9e3779b97f4a7c15ull;
    for (std::uint8_t& byte : slot) byte = static_cast<std::uint8_t>((seed = seed * 6364136223846793005ull + 1442695040888963407ull) >> 56);
    std::memset(slot.data(), 0, SwapUnit);
    std::memcpy(slot.data() + 5 * SwapUnit, slot.data() + 4 * SwapUnit, SwapUnit);
    const auto at = reinterpret_cast<std::uintptr_t>(slot.data());
    const std::uint64_t whole = FullHash(at, SparseSlot);
    std::uint32_t units[SwapUnits], again[SwapUnits];

    // Session 1: an empty store, 8 MiB at once and no refill.
    if (!expect(session("64", "8"))) return failed;                                               // 2
    expect(swap_count == 0 && file_size(store) == 0 && file_size(index) == 0);                    // 3
    // Nothing of it is there yet: it does not go without a write, and goes with 30 of them.
    expect(!SwapOutSlot(at, units, SwapWrites::None) && swap_count == 0);                         // 4
    expect(SwapOutSlot(at, units, SwapWrites::Urgent) && swap_count == 30 && units[0] == SwapZeroUnit &&
           units[5] == units[4] && swap_written.load() == 30 * SwapUnit);                         // 5
    expect(file_size(store) == static_cast<long long>(30 * SwapUnit) && file_size(index) == 30 * 8);  // 6
    expect(SwapReadSlot(back.data(), units, whole) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0); // 7
    // The same bytes again: found, nothing written, the same slots (the twin's too).
    expect(SwapOutSlot(at, again, SwapWrites::None) && swap_count == 30 && std::memcmp(units, again, sizeof(units)) == 0 &&
           swap_found.load() == 31);                                                              // 8
    // One unit changed: one slot more; the old unit's slot stays as it was.
    slot[7 * SwapUnit + 100] ^= 0xff;
    expect(SwapOutSlot(at, again, SwapWrites::Urgent) && swap_count == 31 && again[7] == 31 && again[8] == units[8]); // 9
    expect(SwapReadSlot(back.data(), again, FullHash(at, SparseSlot)) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0); // 10
    slot[7 * SwapUnit + 100] ^= 0xff;
    expect(SwapReadSlot(back.data(), units, whole) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0); // 11
    // The budget: 128 units, of which 31 are gone and a quarter (32) is kept for failed allocations.
    std::vector<std::uint8_t> other(SparseSlot);
    for (std::uint8_t& byte : other) byte = static_cast<std::uint8_t>((seed = seed * 6364136223846793005ull + 1442695040888963407ull) >> 56);
    const auto other_at = reinterpret_cast<std::uintptr_t>(other.data());
    const auto change = [&other]() noexcept {
        for (std::uint8_t& byte : other) byte = static_cast<std::uint8_t>(byte + 1);
    };
    expect(SwapOutSlot(other_at, again, SwapWrites::Budget) && swap_count == 63);                 // 12
    change();
    expect(SwapOutSlot(other_at, again, SwapWrites::Budget) && swap_count == 95);                 // 13
    change();
    expect(!SwapOutSlot(other_at, again, SwapWrites::Budget) && swap_count == 95 && swap_denied_rate.load() != 0); // 14
    expect(SwapOutSlot(other_at, again, SwapWrites::Urgent) && swap_count == 127);                // 15
    change();
    expect(!SwapOutSlot(other_at, again, SwapWrites::Urgent) && swap_count == 127);               // 16

    // Session 2 finds session 1's slots: the first slot goes again without a write.
    if (!expect(session("64", "8"))) return failed;                                               // 17
    expect(swap_count == 127 && swap_carried == 127);                                             // 18
    expect(SwapOutSlot(at, again, SwapWrites::None) && swap_count == 127 && std::memcmp(units, again, sizeof(units)) == 0 &&
           swap_written.load() == 0);                                                             // 19
    // A byte of the store changed behind its back: a slot read back with it is refused, and the
    // unit no longer passes for the slot's (it is appended anew).
    const std::uint8_t wrong = static_cast<std::uint8_t>(~slot[9 * SwapUnit + 10]);
    expect(pwrite(swap_store_fd, &wrong, 1, static_cast<off_t>(std::uint64_t{units[9] - 1} * SwapUnit + 10)) == 1); // 20
    swap_check_slots = 0; // (what was read to compare is from before the change)
    expect(!SwapReadSlot(back.data(), units, whole));                                             // 21
    expect(SwapOutSlot(at, again, SwapWrites::Urgent) && swap_count == 128 && again[9] == 128 && again[10] == units[10]); // 22
    expect(SwapReadSlot(back.data(), again, whole) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0); // 23

    // Session 3: the store may hold 8 MiB and holds as much. What is there is found, nothing new goes.
    if (!expect(session("8", "64"))) return failed;                                               // 24
    expect(swap_count == 128 && swap_limit == 128 && swap_cap == 128);                            // 25
    expect(SwapOutSlot(at, again, SwapWrites::None));                                             // 26
    change();
    expect(!SwapOutSlot(other_at, again, SwapWrites::Urgent) && swap_count == 128 && swap_full.load() != 0); // 27

    // An index a power cut left ahead of its store (a hash more than the store has slots): the slot
    // does not count.
    SwapCheckReset();
    const std::uint64_t stray = 0x1234;
    const int fd = open(index, O_WRONLY);
    expect(fd >= 0 && pwrite(fd, &stray, sizeof(stray), 128 * 8) == sizeof(stray));                // 28
    if (fd >= 0) close(fd);
    if (!expect(session("64", "64"))) return failed;                                              // 29
    expect(swap_count == 128);                                                                    // 30
    // A store that has reached its size starts over, once a day at most; one with room left does not.
    char mark[420];
    std::snprintf(mark, sizeof(mark), "%s/started", path);
    // (`started`: set to so many seconds from now, and how far from now it is.)
    const auto set_started = [&](long long from_now) noexcept {
        const std::uint64_t then = static_cast<std::uint64_t>(static_cast<long long>(time(nullptr)) + from_now);
        const int file = open(mark, O_WRONLY);
        const bool done = file >= 0 && pwrite(file, &then, sizeof(then), 0) == sizeof(then);
        if (file >= 0) close(file);
        return done;
    };
    const auto started_from_now = [&]() noexcept -> long long {
        std::uint64_t then = 0;
        const int file = open(mark, O_RDONLY);
        const bool got = file >= 0 && pread(file, &then, sizeof(then), 0) == sizeof(then);
        if (file >= 0) close(file);
        return got ? static_cast<long long>(then) - static_cast<long long>(time(nullptr)) : 1ll << 40;
    };
    if (!expect(session("64", "64", "24"))) return failed;                                        // 31
    expect(swap_count == 128 && started_from_now() <= 0 && started_from_now() >= -5);             // 32 (its day starts with it)
    if (!expect(session("8", "64", "24"))) return failed;                                         // 33
    expect(swap_count == 128 && file_size(mark) == 8);                                            // 34 (its day is not over)
    expect(set_started(-25 * 3600));                                                              // 35
    if (!expect(session("8", "64", "24"))) return failed;                                         // 36
    expect(swap_count == 0 && file_size(store) == 0 && file_size(index) == 0);                    // 37
    expect(started_from_now() <= 0 && started_from_now() >= -5);                                  // 38 (and when is on the storage)
    expect(SwapOutSlot(at, again, SwapWrites::Urgent) && swap_count == 30 &&
           SwapReadSlot(back.data(), again, whole) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0); // 39
    // Less than a quarter of its size left is what starts over: 30 slots of 64 stay, 30 of 32 do not.
    expect(set_started(-25 * 3600));                                                              // 40
    if (!expect(session("4", "64", "24"))) return failed;                                         // 41
    expect(swap_count == 30 && SwapOutSlot(at, again, SwapWrites::None));                         // 42
    if (!expect(session("2", "64", "24"))) return failed;                                         // 43
    expect(swap_count == 0 && file_size(store) == 0 && file_size(index) == 0);                    // 44
    // Never, with EDEN_SWAP_START_OVER_HOURS=0 (the store then takes only what it holds, as Lichii's does).
    expect(SwapOutSlot(at, again, SwapWrites::Urgent) && swap_count == 30 && set_started(-25 * 3600)); // 45
    if (!expect(session("2", "64", "0"))) return failed;                                          // 46
    expect(swap_count == 30 && SwapOutSlot(at, again, SwapWrites::None));                         // 47
    // Nor with a time from after now (a clock that was ahead, or is behind): the store waits, and the time stays.
    expect(set_started(3600));                                                                    // 48
    if (!expect(session("2", "64", "24"))) return failed;                                         // 49
    expect(swap_count == 30 && started_from_now() > 3500);                                        // 50
    // Nor without a time that can be written: `started` is a folder here.
    expect(unlink(mark) == 0 && mkdir(mark, 0777) == 0);                                          // 51
    if (!expect(session("2", "64", "24"))) return failed;                                         // 52
    expect(swap_count == 30 && rmdir(mark) == 0);                                                 // 53
    // A storage with nothing free beyond what is kept free: the store does not grow, and what it holds is found.
    if (!expect(session("64", "64", "0", "0", "1000000000"))) return failed;                      // 54
    const std::uint64_t full_before = swap_full.load();
    change();
    expect(swap_limit == 30 && SwapOutSlot(at, again, SwapWrites::None) &&
           !SwapOutSlot(other_at, again, SwapWrites::Urgent) && swap_count == 30 && swap_full.load() > full_before); // 55
    // The budget fills up again: 2 MiB at once, 10 MiB a second.
    if (!expect(session("64", "2", "0", "36000"))) return failed;                                 // 56
    change();
    const std::uint64_t spent_at = SwapNow();
    expect(SwapOutSlot(other_at, again, SwapWrites::Urgent) && swap_count == 62);                 // 57
    change();
    const bool at_once = SwapOutSlot(other_at, again, SwapWrites::Urgent);
    expect(!at_once || SwapNow() - spent_at >= 150'000'000ull);                                   // 58 (2 MiB more take 200 ms)
    usleep(400'000);
    change();
    expect(SwapOutSlot(other_at, again, SwapWrites::Urgent));                                     // 59
    // New units that do not lie side by side go in one write all the same, in the slot's order.
    if (!expect(session("64", "64"))) return failed;                                              // 60
    expect(SwapOutSlot(at, units, SwapWrites::None));                                             // 61
    for (const std::size_t unit : {std::size_t{3}, std::size_t{12}, std::size_t{25}}) slot[unit * SwapUnit + 7] ^= 0x55;
    const std::uint32_t count_before = swap_count;
    const std::uint64_t appends_before = swap_appends.load();
    expect(SwapOutSlot(at, again, SwapWrites::Urgent) && swap_count == count_before + 3 &&
           swap_appends.load() == appends_before + 1 && again[3] == count_before + 1 && again[12] == count_before + 2 &&
           again[25] == count_before + 3 && again[4] == units[4]);                                // 62
    expect(SwapReadSlot(back.data(), again, FullHash(at, SparseSlot)) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0); // 63
    // A slot in units ("Units", below): zeroes keep nothing, what zstd brings to three quarters stays
    // in memory, what the store holds is found there, and the rest stays unless a write is allowed.
    // Every unit comes back as it went. (Only where zstd is linked in.)
    if (UnitZstdStart()) {
        std::vector<std::uint8_t> mixed(SparseSlot), packed(SparseSlot), unit(SwapUnit);
        for (std::uint8_t& byte : mixed) byte = static_cast<std::uint8_t>((seed = seed * 6364136223846793005ull + 1442695040888963407ull) >> 56);
        std::memset(mixed.data(), 0, SwapUnit);                                   // unit 0: zeroes
        for (std::size_t i = 0; i < SwapUnit; ++i) mixed[2 * SwapUnit + i] = static_cast<std::uint8_t>(i / 64); // unit 2: packs
        std::memcpy(mixed.data() + 3 * SwapUnit, slot.data() + 20 * SwapUnit, SwapUnit); // unit 3: the store has it
        std::uint16_t sizes[SwapUnits];
        bool wrote = false;
        const std::uint32_t held = swap_count;
        std::size_t used = UnitsOut(mixed.data(), 0xFFFFFFFFu, units, sizes, packed.data(), 0, SwapWrites::None, &wrote);
        bool stays = true;
        for (std::size_t i = 4; i < SwapUnits; ++i) stays = stays && units[i] == 0;
        expect(units[0] == UnitZero && units[2] != UnitZero && (units[2] & UnitPacked) && sizes[2] == used && used != 0 &&
               used <= UnitPackMax && units[3] == again[20] && units[1] == 0 && stays && !wrote && swap_count == held); // 64
        used = UnitsOut(mixed.data(), 0xFFFFFFFFu, units, sizes, packed.data(), 0, SwapWrites::Urgent, &wrote);
        bool same = wrote && swap_count == held + 29 && units[1] == held + 1 && units[31] == held + 29;
        for (std::size_t i = 0; i < SwapUnits && same; ++i)
            same = UnitFill(unit.data(), units[i], sizes[i], packed.data()) &&
                   std::memcmp(unit.data(), mixed.data() + i * SwapUnit, SwapUnit) == 0;
        expect(same);                                                                             // 65
        // A unit that is not what its record says is refused: a packed one cut short, one of the store changed.
        expect(!UnitFill(unit.data(), units[2], static_cast<std::uint16_t>(sizes[2] - 1), packed.data()) &&
               !UnitFill(unit.data(), UnitHere | 5, 0, packed.data()));                           // 66
        const std::uint8_t flipped = static_cast<std::uint8_t>(~mixed[SwapUnit + 9]);
        expect(pwrite(swap_store_fd, &flipped, 1, static_cast<off_t>(std::uint64_t{units[1] - 1} * SwapUnit + 9)) == 1 &&
               !UnitFill(unit.data(), units[1], 0, packed.data()));                               // 67
    } else {
        for (int skipped = 0; skipped < 4; ++skipped) expect(true);                               // 64-67
    }
    // (EglantinePS5) EDEN_SWAP_REUSE: a store of 4 MiB (64 slots), empty. `slot` takes 30 of them and `other` 32; the
    // records that refer to the store are given as a slot of the guest's memory would hold them (swap_check_roots).
    SwapCheckReset();
    unlink(store);
    unlink(index);
    if (!expect(session("4", "64", "0", "0", "0", "1"))) return failed;                           // 68
    slot[7 * SwapUnit + 100] ^= 0x33; // (as no session before had it)
    const std::uint64_t whole_now = FullHash(at, SparseSlot);
    std::uint32_t roots[2 * SwapUnits], others[SwapUnits], third[SwapUnits];
    expect(SwapOutSlot(at, units, SwapWrites::Urgent) && swap_count == 30 &&
           SwapOutSlot(other_at, others, SwapWrites::Urgent) && swap_count == 62);                // 69
    std::memcpy(roots, units, sizeof(units));
    std::memcpy(roots + SwapUnits, others, sizeof(others));
    swap_check_roots = roots;
    swap_check_root_count = 2 * SwapUnits;
    // Full, and every slot referred to: nothing new goes, and what is there stays as it is.
    std::vector<std::uint8_t> before(other);
    change();
    const std::uint64_t full_then = swap_full.load();
    expect(!SwapOutSlot(other_at, third, SwapWrites::Urgent) && swap_count == 62 && swap_full.load() > full_then &&
           swap_free_count.load() == 0 && swap_looks.load() != 0);                                // 70
    expect(SwapReadSlot(back.data(), units, whole_now) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0 &&
           SwapReadSlot(back.data(), others, FullHash(reinterpret_cast<std::uintptr_t>(before.data()), SparseSlot)) &&
           std::memcmp(before.data(), back.data(), SparseSlot) == 0);                             // 71
    // `other` as it was is referred to no more: its 32 slots take `other` as it is now, in one write, and the store
    // is as large as it was. `slot` comes back as it went.
    swap_check_root_count = SwapUnits;
    const std::uint64_t appends_then = swap_appends.load();
    expect(SwapOutSlot(other_at, third, SwapWrites::Urgent) && swap_count == 62 && third[0] == 31 && third[31] == 62 &&
           swap_appends.load() == appends_then + 1 && swap_rewritten_units.load() == 32 && swap_free_count.load() == 0 &&
           file_size(store) == static_cast<long long>(62 * SwapUnit) && file_size(index) == 62 * 8); // 72
    expect(SwapReadSlot(back.data(), third, FullHash(other_at, SparseSlot)) && std::memcmp(other.data(), back.data(), SparseSlot) == 0 &&
           SwapReadSlot(back.data(), units, whole_now) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0); // 73
    // What was written over is found no more (its old place in the table names a slot with another hash now).
    expect(!SwapOutSlot(reinterpret_cast<std::uintptr_t>(before.data()), again, SwapWrites::None));  // 74
    // Nothing refers to anything: a look frees all 62. `slot` goes again and is found by its bytes, in the slots it
    // had, which are free no more; `other`, changed, then goes over the 32 that are, not over those.
    swap_check_root_count = 0;
    expect(SwapOutSlot(at, again, SwapWrites::Urgent) && std::memcmp(units, again, sizeof(units)) == 0 && swap_count == 62 &&
           swap_free_count.load() == 32 && swap_found_free.load() == 30);                         // 75
    std::memcpy(roots, again, sizeof(again));
    swap_check_root_count = SwapUnits;
    change();
    expect(SwapOutSlot(other_at, third, SwapWrites::Urgent) && swap_count == 62 && third[0] == 31 && swap_free_count.load() == 0 &&
           file_size(store) == static_cast<long long>(62 * SwapUnit));                            // 76
    expect(SwapReadSlot(back.data(), third, FullHash(other_at, SparseSlot)) && std::memcmp(other.data(), back.data(), SparseSlot) == 0 &&
           SwapReadSlot(back.data(), again, whole_now) && std::memcmp(slot.data(), back.data(), SparseSlot) == 0); // 77
    // A run that long is needed: with 32 of the 62 free and no more than three of them side by side, nothing goes.
    std::uint32_t every_other[30];
    for (std::uint32_t i = 0; i < 30; ++i) every_other[i] = 2 * i + 1; // (records: slot + 1, so slots 0, 2, ... 58)
    swap_check_roots = every_other;
    swap_check_root_count = 30;
    change();
    const std::uint64_t no_run_then = swap_no_run.load();
    expect(!SwapOutSlot(other_at, third, SwapWrites::Urgent) && swap_count == 62 && swap_free_count.load() == 32 &&
           swap_no_run.load() > no_run_then);                                                     // 78
    swap_check_roots = nullptr;
    swap_check_root_count = 0;
    // The next session finds the store as it was left: 62 slots, `slot` in them (the index was written with the bytes).
    if (!expect(session("4", "64"))) return failed;                                               // 79
    expect(swap_count == 62 && swap_free_count.load() == 0 && SwapOutSlot(at, again, SwapWrites::None) &&
           std::memcmp(roots, again, sizeof(again)) == 0);                                        // 80
    // Switched off (EDEN_SWAP_REUSE=0), a full store takes nothing new, whatever refers to it.
    change();
    expect(!SwapOutSlot(other_at, third, SwapWrites::Urgent) && swap_count == 62);                // 81
    // (EglantinePS5) EDEN_SWAP_WRITER: a background write a request does not let its sender wait out stays with the writer, its
    // slot stays in memory, and once it is done the slot goes without a write.
    if (!expect(session("64", "64"))) return failed;                                              // 82
    pack_waiters.store(1);
    swap_refused = false;
    const bool went = SwapOutSlot(other_at, third, SwapWrites::Budget);
    pack_waiters.store(0);
    const std::uint32_t held_now = swap_count;
    expect(went ? !swap_job.left : swap_refused && swap_job.left);                                // 83
    while (swap_job.left && swap_job.state.load() != SwapJobDone) sched_yield();
    expect(held_now > 62 && SwapOutSlot(other_at, third, SwapWrites::None) && !swap_job.left && swap_count == held_now &&
           SwapReadSlot(back.data(), third, FullHash(other_at, SparseSlot)) &&
           std::memcmp(reinterpret_cast<const void*>(other_at), back.data(), SparseSlot) == 0);   // 84
    // A request whose time is up writes nothing; the next one does.
    change();
    swap_refused = false;
    recover_end_ns = 1;
    expect(!SwapOutSlot(other_at, third, SwapWrites::Urgent) && swap_refused && swap_count == held_now); // 85
    recover_end_ns = 0;
    expect(SwapOutSlot(other_at, third, SwapWrites::Urgent) && swap_count > held_now);            // 86
    // The store in four files of 2 MiB (EDEN_SWAP_PARTS), written over each cut and past the last file's size: every slot comes back,
    // store.bin stays empty; a launch without the switch deletes them and finds nothing in the store.
    SwapCheckReset();
    unlink(store);
    unlink(index);
    setenv("EDEN_SWAP_PARTS", "4", 1);
    expect(session("8", "64") && swap_parts.load() == 4 && swap_part_bytes == SparseSlot);        // 87
    std::uint32_t kept[4][SwapUnits];
    std::uint64_t kept_hash[4];
    std::vector<std::uint8_t> kept_bytes[4];
    expect(SwapOutSlot(at, again, SwapWrites::Urgent) && swap_count < SwapUnits);                 // 88 (so that the next ones lie over the cuts)
    bool sent = true;
    for (int i = 0; i < 3; ++i) {
        change();
        sent = sent && SwapOutSlot(other_at, kept[i], SwapWrites::Urgent);
        kept_hash[i] = FullHash(other_at, SparseSlot);
        kept_bytes[i] = other;
    }
    expect(sent);                                                                                 // 89
    for (int i = 0; i < 3; ++i)
        sent = sent && SwapReadSlot(back.data(), kept[i], kept_hash[i]) && back == kept_bytes[i];
    struct stat empty {}, first {}, last {};
    char part_path[440];
    std::snprintf(part_path, sizeof(part_path), "%s/store.00.bin", path);
    expect(sent && ::stat(store, &empty) == 0 && empty.st_size == 0 && ::stat(part_path, &first) == 0 && first.st_size == SparseSlot); // 90
    std::vector<std::uint8_t> over(3 * SwapUnit, 0x5a), over_back(3 * SwapUnit);
    const std::uint64_t past = 4 * SparseSlot - SwapUnit; // (the last file takes what lies beyond)
    std::snprintf(part_path, sizeof(part_path), "%s/store.03.bin", path);
    expect(SwapWriteAt(swap_store_fd, over.data(), over.size(), past) && SwapReadAt(swap_store_fd, over_back.data(), over.size(), past) &&
           over == over_back && ::stat(part_path, &last) == 0 && last.st_size == SparseSlot + 2 * SwapUnit); // 91
    unsetenv("EDEN_SWAP_PARTS");
    expect(session("8", "64") && swap_parts.load() == 0 && swap_count == 0 && ::stat(part_path, &last) != 0); // 92
    unlink(mark);
    SwapCheckReset();
    unlink(store);
    unlink(index);
    rmdir(path);
    for (const char* name : {"EDEN_SWAP_DIR", "EDEN_SWAP_MIB", "EDEN_SWAP_KEEP_FREE_MIB", "EDEN_SWAP_RATE_MIB_HOUR", "EDEN_SWAP_BURST_MIB", "EDEN_SWAP_START_OVER_EACH_LAUNCH",
                             "EDEN_SWAP_START_OVER_HOURS", "EDEN_SWAP_REUSE", "EDEN_SWAP_REUSE_EVERY_MS", "EDEN_SWAP_READS_FIRST"})
        unsetenv(name);
    return failed;
}
namespace {
#endif

