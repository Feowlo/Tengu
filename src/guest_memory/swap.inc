// SPDX-License-Identifier: GPL-3.0-or-later
// swap.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The swap store, its upper half: the writer thread, the start of a session's store, the budget of writes, a slot out (SwapOutSlot) and in (SwapReadSlot).
// Owns: the writer thread (SwapWriterMain) and its hand-over, the table of stored units (hash to place), the packed slots' table's swap side.
// Lock: pack_mutex (scan.inc) for everything that changes the store; the writer thread writes without it (EDEN_PACK_APART).
// Called by: pack.inc and recover.inc to send slots, changes.inc and units.inc to read them back.

// ---- (EglantinePS5, EDEN_PACK_APART, default 1; 0: as before) No request for memory waits for a write of the store with pack_mutex held ----
// In run 397 a request of the heap's (eden_memory_recover_try, which writes to the store: its failure ends the game) wrote 76 MiB with
// pack_mutex held for 1.25 s, and the replay thread's own request waited 1.1 s for the lock while the pool had 58 MiB free by then: a
// frame of 1.12 s. Such a request now leaves each write under way at once, as the keeper leaves one for a waiting request, lets pack_mutex
// go, waits for the write without it, takes the lock back and looks at the slots anew (RecoverMemory, `away`).
// What a slot being sent is meanwhile: Idle, unlocked, its bytes in its own memory. Nothing refers to the write: its bytes are a copy
// (swap_gather), its slots of the store are named by no record and not in the table. So a touch, a free, a remap or the game's end
// meanwhile do to the slot what they do to any Idle slot, and need no word of the write. Only once the write is done and settled (pack_mutex)
// may the slot go, and only if its bytes, compared one by one while they cannot be written, are still those of the write (SwapFind);
// else the units written are slots of the store nothing refers to (EDEN_SWAP_REUSE). A write that failed: SwapOff, and every slot stays in memory.
// The write's own states: Idle -> Posted (the sender, pack_mutex) -> Done (the writer) -> Idle (SwapJobSettle, pack_mutex). swap_gather and the
// job's hashes are the writer's from Posted to Done, else pack_mutex's. One write at a time.
// Lock order: pack_mutex, then a slot's lock (only ever tried: TryLockSlot), then the spin locks of slabs, reserve and packed store;
// swap_job.lock is a leaf. A fault handler has its slot's lock and only tries pack_mutex, for a limited time. While a request is `away`
// it holds none of these but, in a fault handler, its own slot's.
bool PackApartOn() noexcept {
    static const bool on = EnvOr("EDEN_PACK_APART", 1) != 0;
    return on;
}
bool swap_send_apart = false;              // (pack_mutex) the request that holds the lock leaves its writes and waits for them without the lock
bool pack_gives_way = false;               // (pack_mutex) that request lets the lock go for a renderer's request, between two slots
bool swap_only_unread = false;             // (pack_mutex) a renderer's request: no read of the store while a write is under way (it would queue behind it)
std::uint64_t swap_unread = 0;             // (pack_mutex) lookups given up for that: what they would have found is not known
std::size_t swap_gather_kept = 0;          // (pack_mutex) units of swap_gather that are in the store since the last settled write, at swap_job.first
bool swap_sent = false;                    // (pack_mutex) the last lookup of a slot's units began a write that goes on
std::atomic<int> pack_draw_waiters{0};     // renderer's and driver's requests waiting for pack_mutex (of pack_waiters)
std::atomic<std::uint64_t> apart_waits{0}, apart_wait_ns{0}, apart_yields{0}, apart_pool_had{0}, apart_pool_later{0}, apart_draw_wait_max_ns{0};
// (pack_mutex) A request's time (RecoverMemory): when it is up nothing more is packed or written for it. 0: no limit.
std::uint64_t recover_end_ns = 0;
bool RecoverTimeUp() noexcept { return recover_end_ns != 0 && SwapNow() >= recover_end_ns; }
// The bytes, then their hashes: a slot counts when both are there.
bool SwapJobWrite(const SwapJob& job) noexcept {
    const std::uint64_t start = SwapNow(), rested = swap_rest_ns.load(std::memory_order_relaxed);
    const bool ok = SwapWriteStore(job.store_fd, job.bytes, job.count * SwapUnit, job.at * SwapUnit, job.background) &&
                    SwapWriteAt(job.index_fd, job.hashes, job.count * sizeof(std::uint64_t), job.at * sizeof(std::uint64_t));
    const std::uint64_t took = SwapNow() - start - (swap_rest_ns.load(std::memory_order_relaxed) - rested); // (without its rests)
    swap_write_ns.fetch_add(took, std::memory_order_relaxed);
    for (std::uint64_t most = swap_write_max_ns.load(std::memory_order_relaxed);
         took > most && !swap_write_max_ns.compare_exchange_weak(most, took, std::memory_order_relaxed);) {
    }
    return ok;
}
// (EglantinePS5, EDEN_SWAP_PARTS) The part files, empty, made before the store is needed: on the writer's thread as it starts (ServiceStart).
// Without the switch those an earlier launch left are deleted, so that the storage never holds two stores. opened: 0 none asked for or
// not done yet, -1 refused, else how many.
std::atomic<int> swap_parts_opened{0};
void SwapPartsOpen() noexcept {
    const char* const folder = std::getenv("EDEN_SWAP_DIR");
    if (folder == nullptr || folder[0] == 0 || std::strlen(folder) >= 400) return;
    const auto want = static_cast<unsigned>(std::min<std::size_t>(EnvOr("EDEN_SWAP_PARTS", 0), SwapPartsMost));
    char path[440];
    const auto name = [&](unsigned part) noexcept { std::snprintf(path, sizeof(path), "%s/store.%02u.bin", folder, part); };
    unsigned opened = 0;
    if (want >= 2) {
        (void)mkdir(folder, 0777);
        while (opened < want) {
            name(opened);
            const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
            if (fd < 0) break;
            swap_part_fd[opened++] = fd;
        }
        if (opened < want)
            while (opened > 0) close(swap_part_fd[--opened]);
    }
    for (unsigned part = opened; part < SwapPartsMost; ++part) {
        name(part);
        (void)unlink(path);
    }
    swap_parts_opened.store(want < 2 ? 0 : opened != 0 ? static_cast<int>(opened) : -1, std::memory_order_release);
}
void* SwapWriterMain(void*) noexcept {
#ifdef PS5_NATIVE
    SwapPartsOpen();
#endif
    for (;;) {
        pthread_mutex_lock(&swap_job.lock);
        while (swap_job.state.load(std::memory_order_acquire) != SwapJobPosted) pthread_cond_wait(&swap_job.wake, &swap_job.lock);
        pthread_mutex_unlock(&swap_job.lock);
        swap_job.ok = SwapJobWrite(swap_job);
        swap_job.state.store(SwapJobDone, std::memory_order_release);
    }
    return nullptr;
}
// Once, and for the app's life (ServiceStart; else where the store is opened).
void SwapWriterStart() noexcept {
    static std::atomic<bool> tried{false};
    if (EnvOr("EDEN_SWAP_WRITER", 1) == 0 || tried.exchange(true, std::memory_order_acq_rel)) return;
    pthread_t thread{};
    if (pthread_create(&thread, nullptr, SwapWriterMain, nullptr) != 0) return; // (the senders write, as before)
    (void)pthread_detach(thread);
    swap_writer_up.store(true, std::memory_order_release);
}
// (pack_mutex held) Waits for the write under way as long as the sender may. True: it is done.
bool SwapJobWait(bool background) noexcept {
    if (swap_send_apart && !background) return swap_job.state.load(std::memory_order_acquire) == SwapJobDone; // (EDEN_PACK_APART)
    static const std::uint64_t background_most = EnvOr("EDEN_SWAP_WRITE_WAIT_MS", 1000) * 1'000'000ull;
    const std::uint64_t start = SwapNow();
    const bool limited = background || recover_end_ns != 0; // (EDEN_SWAP_SLOW_MS: may leave a write the storage is slow with)
    if (!limited) swap_hurry.store(true, std::memory_order_release);
    while (swap_job.state.load(std::memory_order_acquire) != SwapJobDone) {
        if (background ? pack_waiters.load(std::memory_order_acquire) != 0 || SwapNow() - start >= background_most : RecoverTimeUp())
            return false;
        if (limited && SwapStorageSlow()) return false;
        const timespec pause{0, 100'000};
        nanosleep(&pause, nullptr);
    }
    if (!limited) swap_hurry.store(false, std::memory_order_release);
    return true;
}
void SwapTableInsert(std::uint64_t hash, std::uint32_t slot) noexcept;
// (pack_mutex held) A write that was left, if it is done: its units are found from now on. False: it is still under way.
bool SwapJobSettle() noexcept {
    if (!swap_job.left) return true;
    if (swap_job.state.load(std::memory_order_acquire) != SwapJobDone) return false;
    swap_job.left = false;
    swap_job.state.store(SwapJobIdle, std::memory_order_release);
    swap_check_slots = 0; // (what was read to compare may be from before the write)
    swap_check_last = 0xFFFFFFFFu;
    swap_jobs_settled.fetch_add(1, std::memory_order_relaxed);
    if (!swap_job.ok) {
        SwapOff("a write failed");
        return true;
    }
    for (std::size_t i = 0; i < swap_job.count; ++i) SwapTableInsert(swap_job.hashes[i], swap_job.first + static_cast<std::uint32_t>(i));
    swap_gather_kept = PackApartOn() ? swap_job.count : 0;
    return true;
}

// Per slot of the service's range: what the thread that holds its lock is doing with the store (1 sending it: looking its units
// up and writing them; 2 reading it back), for the faults that wait for it (a hint: read without the lock). And per slot: queued
// for a prefetch (below). Made once for the largest range seen and never freed (a fault or the renderer may still read them).
struct SlotTables {
    std::size_t slots;
    std::atomic<std::uint8_t>* io;
    std::atomic<std::uint8_t>* queued;
};
std::atomic<SlotTables*> slot_tables{nullptr};
void SetSlotIo(std::size_t slot, std::uint8_t io) noexcept {
    if (const SlotTables* const t = slot_tables.load(std::memory_order_acquire); t != nullptr && slot < t->slots)
        t->io[slot].store(io, std::memory_order_relaxed);
}
std::uint8_t SlotIoOf(std::size_t slot) noexcept {
    const SlotTables* const t = slot_tables.load(std::memory_order_acquire);
    return t != nullptr && slot < t->slots ? t->io[slot].load(std::memory_order_relaxed) : 0;
}
std::atomic<std::size_t> slot_sent_now{~std::size_t{0}}; // (EglantinePS5, the watchdog's report) the slot being sent to the store, or last sent
struct SlotIoScope {
    std::size_t slot;
    bool set;
    SlotIoScope(std::size_t at, std::uint8_t io, bool when = true) noexcept : slot(at), set(when) { if (set) SetSlotIo(slot, io); if (set && io == 1) slot_sent_now.store(at, std::memory_order_relaxed); }
    ~SlotIoScope() { if (set) SetSlotIo(slot, 0); }
};
void MakeSlotTables(std::size_t slots) noexcept { // (pack_mutex held; not in a fault handler)
    if (const SlotTables* const t = slot_tables.load(std::memory_order_acquire); t != nullptr && t->slots >= slots) return;
    auto* made = new (std::nothrow) SlotTables{slots, new (std::nothrow) std::atomic<std::uint8_t>[slots](),
                                               new (std::nothrow) std::atomic<std::uint8_t>[slots]()};
    if (made == nullptr) return;
    if (made->io == nullptr || made->queued == nullptr) {
        delete[] made->io;
        delete[] made->queued;
        delete made;
        return;
    }
    slot_tables.store(made, std::memory_order_release); // (the one before stays: a reader may hold it)
}
#if defined(PS5_NATIVE) && !defined(__linux__)
extern "C" int pthread_getname_np(pthread_t, char*, std::size_t);
#endif
thread_local signed char swap_thread_class = -1;
unsigned SwapThreadClass() noexcept {
    if (swap_thread_class >= 0) return static_cast<unsigned>(swap_thread_class);
    char name[64] = ""; // the console writes the whole name, up to 32 characters, whatever the size passed
#ifdef PS5_NATIVE
    (void)pthread_getname_np(pthread_self(), name, sizeof(name));
#endif
    name[sizeof(name) - 1] = 0;
    if (name[0] == 0) return WaitOther; // (not named yet: asked again at its next fault)
    const unsigned kind = std::strncmp(name, "vk-", 3) == 0 || std::strcmp(name, "GPU") == 0 || std::strcmp(name, "GPUBack") == 0
                              ? WaitRenderer
                              : std::strncmp(name, "CPUCore", 7) == 0 ? WaitGuest : WaitOther;
    swap_thread_class = static_cast<signed char>(kind);
    return kind;
}
// A fault ends (HandleGuestWriteFault): `units` read from the store in it, and whether it waited for its slot.
void NoteSwapInFault(std::uint64_t ns, std::uint64_t units, bool waited, std::uint64_t wait_ns, std::uint8_t holder) noexcept {
    if (units == 0 && !waited) return;
    const unsigned kind = SwapThreadClass();
    if (units != 0) {
        swap_in.faults[kind].fetch_add(1, std::memory_order_relaxed);
        swap_in.fault_ns[kind].fetch_add(ns, std::memory_order_relaxed);
        swap_in.units[kind].fetch_add(units, std::memory_order_relaxed);
    }
    if (waited) {
        swap_in.waits[kind].fetch_add(1, std::memory_order_relaxed);
        swap_in.wait_ns[kind].fetch_add(wait_ns, std::memory_order_relaxed);
        if (holder == 1) swap_in.behind_write[kind].fetch_add(1, std::memory_order_relaxed);
        else if (holder == 2) swap_in.behind_read[kind].fetch_add(1, std::memory_order_relaxed);
    }
}

// A unit's content hash: Lichii's Ps5Hash, so that a store reads the same there and here.
std::uint64_t SwapUnitHash(const std::uint8_t* bytes) noexcept {
    std::uint64_t hash = 0x9E3779B97F4A7C15ull;
    for (std::size_t at = 0; at < SwapUnit; at += 8) {
        std::uint64_t word;
        std::memcpy(&word, bytes + at, 8);
        hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
        hash ^= hash >> 29;
    }
    return hash;
}
bool SwapUnitZero(const std::uint8_t* bytes) noexcept {
    for (std::size_t at = 0; at < SwapUnit; at += 64) {
        std::uint64_t words[8];
        std::memcpy(words, bytes + at, 64);
        if (words[0] | words[1] | words[2] | words[3] | words[4] | words[5] | words[6] | words[7]) return false;
    }
    return true;
}
// (The table is half empty at most, so a place is a few steps away. An index gone wrong, with one
// hash thousands of times over, would make it thousands for each: such a slot is left out, and is
// then one the store holds and no longer finds.)
void SwapTableInsert(std::uint64_t hash, std::uint32_t slot) noexcept {
    std::size_t at = hash & (SwapTableSize - 1);
    for (unsigned steps = 0; swap_table[at] != 0; at = (at + 1) & (SwapTableSize - 1))
        if (++steps == 4096) return;
    swap_table[at] = slot + 1;
}

// How many slots the store may hold now: its limit, and what the storage has free beyond
// EDEN_SWAP_KEEP_FREE_MIB (looked at when it opens and once a pass).
void SwapRoom() noexcept {
    swap_cap = static_cast<std::uint32_t>(
        std::min<std::size_t>(EnvOr("EDEN_SWAP_MIB", 512), SwapMaxSlots * SwapUnit >> 20) * ((std::size_t{1} << 20) / SwapUnit));
    // What the storage has free: not known (the folder is gone, say) is none, and the store does
    // not grow. (A file system inside its reserve has less than none, which FreeBSD hands through
    // as a huge count.)
    struct statvfs space {};
    std::uint64_t room = 0;
    if (statvfs(swap_folder, &space) == 0 && space.f_frsize != 0 && space.f_bavail <= space.f_bfree) {
        const std::uint64_t free_bytes = static_cast<std::uint64_t>(space.f_bavail) * static_cast<std::uint64_t>(space.f_frsize);
        room = free_bytes > swap_keep_free ? (free_bytes - swap_keep_free) / SwapUnit : 0;
    }
    swap_limit = static_cast<std::uint32_t>(std::min<std::uint64_t>(swap_cap, swap_count + std::min<std::uint64_t>(room, swap_cap)));
    const std::uint64_t asset_cap =
        std::min<std::size_t>(EnvOr("EDEN_ASSET_STORE_MIB", 4096), AssetMaxSlots * SwapUnit >> 20) * ((std::size_t{1} << 20) / SwapUnit);
    asset_limit = asset_store_fd < 0 ? asset_count
                                     : static_cast<std::uint32_t>(std::min<std::uint64_t>(asset_cap, asset_count + std::min<std::uint64_t>(room, asset_cap)));
}

// (EglantinePS5, EDEN_SWAP_PARTS; SwapStart, the store just opened) The store goes to its part files (SwapPartsOpen has made them) if it
// starts empty and they are there; else it stays one file. No file is made or deleted here: this may be a request for memory with
// pack_mutex held, and the storage may take a second for each.
void SwapPartsStart(int store, int index) noexcept {
    if (swap_parts.load(std::memory_order_acquire) != 0) return;
#ifndef PS5_NATIVE
    SwapPartsOpen(); // (the host's check: each of its sessions is a launch)
#endif
    const int opened = swap_parts_opened.load(std::memory_order_acquire);
    if (opened > 0 && swap_count == 0) {
        // (Hashes of slots whose bytes are not in store.bin must not be there for a launch without parts.)
        (void)ftruncate(store, 0);
        (void)ftruncate(index, 0);
        constexpr std::uint64_t Whole = SparseSlot;
        swap_part_bytes = std::max<std::uint64_t>((std::uint64_t{swap_cap} * SwapUnit / opened + Whole - 1) / Whole * Whole, Whole);
        swap_parts.store(static_cast<unsigned>(opened), std::memory_order_release);
    }
    if (EnvOr("EDEN_SWAP_PARTS", 0) < 2) return;
    char line[160];
    const int n = swap_parts.load(std::memory_order_relaxed) != 0
                      ? std::snprintf(line, sizeof(line), "EDEN_SWAP_PARTS %d files of %llu MiB\n", opened, (unsigned long long)(swap_part_bytes >> 20))
                      : std::snprintf(line, sizeof(line), "EDEN_SWAP_PARTS not used: %s\n",
                                      swap_count != 0 ? "the store holds an earlier session's slots" : opened < 0 ? "a file could not be opened" : "its files are not made yet");
    if (n > 0) Report(line);
}

// The store's files, and the slots earlier sessions left in them: opened when the pool is first
// short (the scanner), or when memory is first asked back by the driver (pack_mutex held; never in
// a fault handler or under the heap's lock: it allocates).
bool SwapStart() noexcept {
    if (const int state = swap_state.load(std::memory_order_acquire); state != 0) return state == 1;
    errno = 0;
    const char* const off = std::getenv("EDEN_SWAP");
    const char* const folder = std::getenv("EDEN_SWAP_DIR");
    if (off != nullptr && off[0] == '0') return SwapOff("switched off"), false;
    if (folder == nullptr || folder[0] == 0 || std::strlen(folder) >= sizeof(swap_folder)) return SwapOff("no folder (no storage access)"), false;
    if (PackKeep()) return SwapOff("EDEN_CRAM_PACK_KEEP"), false;
    // (6 MiB of the heap. A request for memory may be the first to come here, with the pool empty
    // and the heap unable to grow: not for good then, the next pass or request tries again.)
    if (swap_table == nullptr) swap_table = new (std::nothrow) std::uint32_t[SwapTableSize];
    if (swap_hashes == nullptr) swap_hashes = new (std::nothrow) std::uint64_t[SwapMaxSlots];
    if (swap_check == nullptr) swap_check = new (std::nothrow) std::uint8_t[SparseSlot];
    if (swap_gather == nullptr) swap_gather = new (std::nothrow) std::uint8_t[SparseSlot];
    if (swap_table == nullptr || swap_hashes == nullptr || swap_check == nullptr || swap_gather == nullptr) return false;
    std::memset(swap_table, 0, SwapTableSize * sizeof(std::uint32_t));
    std::snprintf(swap_folder, sizeof(swap_folder), "%s", folder);
    (void)mkdir(swap_folder, 0777);
    char path[sizeof(swap_folder) + 16];
    std::snprintf(path, sizeof(path), "%s/store.bin", swap_folder);
    const int store = open(path, O_RDWR | O_CREAT, 0666);
    std::snprintf(path, sizeof(path), "%s/index.bin", swap_folder);
    const int index = open(path, O_RDWR | O_CREAT, 0666);
    struct stat status {};
    if (store < 0 || index < 0 || fstat(store, &status) != 0) {
        const int error = errno;
        if (store >= 0) close(store);
        if (index >= 0) close(index);
        // (Off for good at the fifth time only: the first may be a moment's lack of something.)
        static unsigned refused = 0;
        if (++refused < 5) return false;
        errno = error;
        return SwapOff("its files could not be opened"), false;
    }
    // A slot counts when both its hash and all of its bytes are there (a session may have ended
    // between the two).
    const std::size_t whole = std::min<std::size_t>(static_cast<std::size_t>(status.st_size) / SwapUnit, SwapMaxSlots);
    std::size_t hashes = 0;
    while (hashes < whole * sizeof(std::uint64_t)) {
        const ssize_t got = pread(index, reinterpret_cast<char*>(swap_hashes) + hashes, whole * sizeof(std::uint64_t) - hashes,
                                  static_cast<off_t>(hashes));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        hashes += static_cast<std::size_t>(got);
    }
    swap_count = swap_carried = static_cast<std::uint32_t>(hashes / sizeof(std::uint64_t));
    // (EglantinePS5, EDEN_SWAP_REUSE: no slot is known to be free until SwapReclaim has looked)
    std::memset(swap_free, 0, sizeof(swap_free));
    swap_free_count.store(0, std::memory_order_relaxed);
    swap_free_cursor = swap_stale = 0;
    swap_look_ns = 0;
    swap_check_slots = 0;
    swap_check_last = 0xFFFFFFFFu;
    swap_store_fd = store;
    swap_index_fd = index;
    swap_keep_free = std::uint64_t{EnvOr("EDEN_SWAP_KEEP_FREE_MIB", 1024)} << 20;
    SwapRoom();
    // A store with less than a quarter of its size left (its size: not what the storage's free
    // space keeps it to) starts over, here, where no slot of the guest's memory is in it yet, and
    // not more often than every EDEN_SWAP_START_OVER_HOURS (24; `started` in its folder holds when
    // it last did). Lichii's stays as it is once it is full and takes only what it holds already
    // (EDEN_SWAP_START_OVER_HOURS=0 here). A game whose memory differs from one session to the next
    // (a racing game: a third of what a session sends is found again in the next, a 30-minute
    // session adds about 2 GiB and an hour 7) fills 8 GiB in little more than an hour of play, and
    // would have no store left to send anything new to. A quarter, because a session that starts
    // with less room than that is one that ends at its next large need. So the storage takes at
    // most the store's size for each time it starts, and it starts once a day at most.
    //
    // That bound is only as good as `started`, so the time goes to the storage first, and for
    // good, and a store whose time cannot be written does not start over. A time from after now
    // (the clock was ahead then, or is behind now: a console that has lost its clock) is left as
    // it is, and the store waits for it to come: taken for a clock that was wrong then, a console
    // whose clock is wrong at every other launch would start over at every other launch. (Deleting
    // the folder is the way out of a time far ahead.)
    bool started_over = false;
    {
        std::snprintf(path, sizeof(path), "%s/started", swap_folder);
        const std::uint64_t now = static_cast<std::uint64_t>(time(nullptr));
        const std::uint64_t every = std::uint64_t{EnvOr("EDEN_SWAP_START_OVER_HOURS", 24)} * 3600;
        std::uint64_t started = 0;
        const int mark = open(path, O_RDWR | O_CREAT, 0666);
        if (mark >= 0 && pread(mark, &started, sizeof(started), 0) != static_cast<ssize_t>(sizeof(started))) started = 0;
        const auto note = [&]() noexcept {
            return mark >= 0 && pwrite(mark, &now, sizeof(now), 0) == static_cast<ssize_t>(sizeof(now)) && fsync(mark) == 0;
        };
        const bool full = swap_count != 0 && swap_cap - std::min(swap_cap, swap_count) < std::max<std::uint32_t>(swap_cap / 4, 1);
        // (A store without a time, a new one or one from before there was one: its day starts now.)
        const bool due = every != 0 && started <= now && (started == 0 || now - started >= every);
        // (EglantinePS5) By default the store starts over at every launch (EDEN_SWAP_START_OVER_EACH_LAUNCH=0:
        // once it is full, at most every EDEN_SWAP_START_OVER_HOURS): with EDEN_SWAP_MIB's 512 MiB, the
        // file never holds more than that, and one session's writes never carry into the next.
        const bool each_launch = EnvOr("EDEN_SWAP_START_OVER_EACH_LAUNCH", 1) != 0;
        if (swap_count != 0 && (each_launch || (full && due))) {
            // The index first: without it the store is empty, whatever store.bin still holds (its
            // slots are then written over as the store grows).
            if (note() && ftruncate(index, 0) == 0) {
                (void)ftruncate(store, 0);
                swap_count = swap_carried = 0;
                started_over = true;
                SwapRoom();
            }
        } else if (started == 0) {
            (void)note();
        }
        if (mark >= 0) close(mark);
    }
    SwapPartsStart(store, index);
    // The asset store: its slots as earlier sessions left them (it never starts over).
    if (AssetStoreOn() && asset_store_fd < 0) {
        if (asset_hashes == nullptr) asset_hashes = new (std::nothrow) std::uint64_t[AssetMaxSlots];
        char asset_path[sizeof(swap_folder) + 32];
        std::snprintf(asset_path, sizeof(asset_path), "%s/assets.bin", swap_folder);
        const int assets = asset_hashes != nullptr ? open(asset_path, O_RDWR | O_CREAT, 0666) : -1;
        std::snprintf(asset_path, sizeof(asset_path), "%s/assets_index.bin", swap_folder);
        const int assets_index = assets >= 0 ? open(asset_path, O_RDWR | O_CREAT, 0666) : -1;
        struct stat asset_status {};
        if (assets >= 0 && assets_index >= 0 && fstat(assets, &asset_status) == 0) {
            const std::size_t asset_whole =
                std::min<std::size_t>(static_cast<std::size_t>(asset_status.st_size) / SwapUnit, AssetMaxSlots);
            std::size_t got_bytes = 0;
            while (got_bytes < asset_whole * sizeof(std::uint64_t)) {
                const ssize_t got = pread(assets_index, reinterpret_cast<char*>(asset_hashes) + got_bytes,
                                          asset_whole * sizeof(std::uint64_t) - got_bytes, static_cast<off_t>(got_bytes));
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) break;
                got_bytes += static_cast<std::size_t>(got);
            }
            asset_count = asset_carried = static_cast<std::uint32_t>(got_bytes / sizeof(std::uint64_t));
            asset_store_fd = assets;
            asset_index_fd = assets_index;
        } else {
            if (assets >= 0) close(assets);
            if (assets_index >= 0) close(assets_index);
        }
        SwapRoom();
    }
    for (std::uint32_t slot = 0; slot < swap_count; ++slot) SwapTableInsert(swap_hashes[slot], slot);
    for (std::uint32_t slot = 0; slot < asset_count; ++slot) SwapTableInsert(asset_hashes[slot], AssetBase + slot);
    // 1 GiB at once and 8 GiB an hour, where Lichii has 512 MiB and 4 GiB: with those a racing game
    // session written to on request only ran out of budget at its second large load (a track's
    // textures took the 512 MiB at 22 minutes, and the next load, five minutes later, wanted more
    // than had been refilled) and ended after 29 minutes.
    swap_burst = static_cast<std::int64_t>(EnvOr("EDEN_SWAP_BURST_MIB", 1024)) << 20;
    swap_rate = (static_cast<std::int64_t>(EnvOr("EDEN_SWAP_RATE_MIB_HOUR", 8192)) << 20) / 3600;
    swap_tokens = swap_burst;
    swap_token_ns = SwapNow();
    SwapWriterStart(); // (EglantinePS5)
    swap_state.store(1, std::memory_order_release);
    char line[400];
    const int n = std::snprintf(line, sizeof(line),
        "EDEN_SWAP on: %s holds %lluMiB from earlier sessions%s, may hold %lluMiB; burst=%lldMiB rate=%lldMiB/h\n", swap_folder,
        (unsigned long long)(std::uint64_t{swap_carried} * SwapUnit >> 20), started_over ? " (it was full and starts over)" : "",
        (unsigned long long)(std::uint64_t{swap_limit} * SwapUnit >> 20), (long long)(swap_burst >> 20),
        (long long)((swap_rate * 3600 + (1 << 19)) >> 20));
    if (n > 0) Report(line);
    if (asset_store_fd >= 0) {
        const int m = std::snprintf(line, sizeof(line), "EDEN_ASSET_STORE on: holds %lluMiB from earlier sessions, may hold %lluMiB\n",
                                    (unsigned long long)(std::uint64_t{asset_carried} * SwapUnit >> 20),
                                    (unsigned long long)(std::uint64_t{asset_limit} * SwapUnit >> 20));
        if (m > 0) Report(line);
    }
    return true;
}

// May `bytes` more be written now (pack_mutex held)? `urgent`: memory was refused, not just short;
// a quarter of the burst is kept for that.
bool SwapBudget(std::size_t bytes, bool urgent) noexcept {
    const std::uint64_t elapsed_ms = (SwapNow() - swap_token_ns) / 1000000ull;
    swap_tokens = std::min<std::int64_t>(swap_burst, swap_tokens + static_cast<std::int64_t>(elapsed_ms) * swap_rate / 1000);
    swap_token_ns += elapsed_ms * 1000000ull;
    if (swap_tokens < static_cast<std::int64_t>(bytes) + (urgent ? 0 : swap_burst / 4)) {
        swap_denied_rate.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

// A slot of the store as it is on the storage, to be compared: null when it cannot be read. One
// slot is read, or the run that follows once the slot after the last one is asked for (the units of
// a slot of the guest's memory that went together lie in a row: the store only appends).
const std::uint8_t* SwapHeld(std::uint32_t slot) noexcept {
    if (slot < swap_check_first || slot - swap_check_first >= swap_check_slots) {
        const std::uint32_t slots =
            slot == swap_check_last + 1 ? std::min<std::uint32_t>(static_cast<std::uint32_t>(SwapUnits), StoreEndOf(slot) - slot) : 1;
        if (swap_only_unread && swap_job.state.load(std::memory_order_acquire) == SwapJobPosted) { // (EDEN_PACK_APART)
            ++swap_unread;
            return nullptr;
        }
        swap_check_slots = 0;
        if (!SwapReadAt(StoreFdOf(slot), swap_check, std::size_t{slots} * SwapUnit, StoreOffsetOf(slot))) return nullptr;
        swap_check_first = slot;
        swap_check_slots = slots;
    }
    swap_check_last = slot;
    return swap_check + std::size_t{slot - swap_check_first} * SwapUnit;
}
// The slot of the store that holds these 64 KiB, + 1; 0 when none does (pack_mutex held).
std::uint32_t SwapFind(const std::uint8_t* bytes, std::uint64_t hash) noexcept {
    // (EDEN_PACK_APART) What was written last, its sender away: compared with what was written, no read of the storage.
    for (std::size_t i = 0; i < swap_gather_kept; ++i) {
        const std::uint32_t slot = swap_job.first + static_cast<std::uint32_t>(i);
        if (swap_job.hashes[i] != hash || StoreHashOf(slot) != hash || std::memcmp(swap_gather + i * SwapUnit, bytes, SwapUnit) != 0) continue;
        if (!IsAssetId(slot) && slot < swap_count && SwapSlotFree(slot)) {
            SwapSlotTaken(slot);
            swap_found_free.fetch_add(1, std::memory_order_relaxed);
        }
        return slot + 1;
    }
    unsigned others = 0;
    for (std::size_t at = hash & (SwapTableSize - 1); swap_table[at] != 0; at = (at + 1) & (SwapTableSize - 1)) {
        const std::uint32_t slot = swap_table[at] - 1;
        if (StoreHashOf(slot) != hash) continue;
        const std::uint8_t* const held = SwapHeld(slot);
        if (held != nullptr && std::memcmp(held, bytes, SwapUnit) == 0) {
            // (EglantinePS5, EDEN_SWAP_REUSE) One nothing referred to: it is referred to again, and not written over.
            if (!IsAssetId(slot) && slot < swap_count && SwapSlotFree(slot)) {
                SwapSlotTaken(slot);
                swap_found_free.fetch_add(1, std::memory_order_relaxed);
            }
            return slot + 1;
        }
        // (Each of those is a read of the storage. A hash that many slots have and none matches
        // says nothing: an index gone wrong, see SwapTableInsert.)
        if (++others == 8) break;
    }
    return 0;
}
// `count` units in a row, appended as as many slots: the first slot + 1, or 0 when the write failed
// (pack_mutex held; the budget and the store's room were asked before).
std::uint32_t SwapAppend(const std::uint8_t* bytes, const std::uint64_t* hashes, std::size_t count) noexcept {
    const bool asset = swap_append_asset && asset_store_fd >= 0;
    // (EglantinePS5, EDEN_SWAP_REUSE) With no room to append, over a run of slots nothing refers to (StoreRoomFor found
    // one at least as long): the store's size stays what it is.
    const bool over = !asset && swap_count + count > swap_limit;
    const std::uint32_t run = over ? SwapFreeRun(count) : 0;
    if (over && run == SwapNoRun) return 0;
    const std::uint32_t at = asset ? asset_count : over ? run : swap_count; // in its own files
    const std::uint32_t first = asset ? AssetBase + at : at;                // its id
    // The bytes, then their hashes: a slot counts when both are there (SwapJobWrite).
    // (EglantinePS5, EDEN_SWAP_READS_FIRST: the keeper's write in pieces, reads first: SwapWriteStore)
    // (EglantinePS5, EDEN_SWAP_WRITER: on the writer's thread, waited for as long as this caller may. No write is under way
    // here: SwapOutSlot and UnitsOut ask for none while one is, SwapWriteMayGo.)
    swap_job.store_fd = asset ? asset_store_fd : swap_store_fd;
    swap_job.index_fd = asset ? asset_index_fd : swap_index_fd;
    swap_job.bytes = bytes;
    std::memcpy(swap_job.hashes, hashes, count * sizeof(std::uint64_t));
    swap_job.count = count;
    swap_job.at = at;
    swap_job.first = first;
    swap_job.background = swap_append_background;
    bool later = false;
    if (swap_writer_up.load(std::memory_order_acquire)) {
        swap_job.began_ns.store(SwapNow(), std::memory_order_relaxed);
        pthread_mutex_lock(&swap_job.lock);
        swap_job.state.store(SwapJobPosted, std::memory_order_release);
        pthread_cond_signal(&swap_job.wake);
        pthread_mutex_unlock(&swap_job.lock);
        later = !SwapJobWait(swap_append_background);
        if (later) {
            swap_job.left = true;
            swap_jobs_left.fetch_add(1, std::memory_order_relaxed);
        } else {
            swap_job.state.store(SwapJobIdle, std::memory_order_release);
            if (!swap_job.ok) return 0;
        }
    } else if (!SwapJobWrite(swap_job)) {
        return 0;
    }
    // (A write left under way: its slots of the store are taken from here, the table names them once it is done: SwapJobSettle.)
    for (std::size_t i = 0; i < count; ++i) {
        (asset ? asset_hashes : swap_hashes)[at + i] = hashes[i];
        if (!later) SwapTableInsert(hashes[i], first + static_cast<std::uint32_t>(i));
    }
    if (asset) {
        asset_count += static_cast<std::uint32_t>(count);
        asset_written.fetch_add(count * SwapUnit, std::memory_order_relaxed);
    } else if (over) {
        // (What was read of these slots to compare is from before; their old places in the table are stale: SwapReclaim.)
        for (std::size_t i = 0; i < count; ++i) SwapSlotTaken(at + static_cast<std::uint32_t>(i));
        swap_free_cursor = at + static_cast<std::uint32_t>(count);
        swap_stale += static_cast<std::uint32_t>(count);
        swap_check_slots = 0;
        swap_check_last = 0xFFFFFFFFu;
        swap_rewritten_units.fetch_add(count, std::memory_order_relaxed);
    } else {
        swap_count += static_cast<std::uint32_t>(count);
    }
    swap_tokens -= static_cast<std::int64_t>(count * SwapUnit);
    swap_written.fetch_add(count * SwapUnit, std::memory_order_relaxed);
    swap_appended.fetch_add(count, std::memory_order_relaxed);
    swap_appends.fetch_add(1, std::memory_order_relaxed);
    return later ? SwapLater : first + 1;
}

// (pack_mutex held) The budget, the store's room or (EglantinePS5) a request's time refused a slot's writes: the caller stops
// asking for more.
bool swap_refused = false;
// How a slot may go to the store: only if that writes nothing (all of it is there already); with
// writes while the budget keeps its part for failed allocations; with writes down to its last byte.
enum class SwapWrites { None, Budget, Urgent };
// (EglantinePS5, EDEN_SWAP_WRITER; pack_mutex held) Before a slot is looked up: a write left under way is waited for, as long as
// this sender may, and settled; then its units are found. And before a write: is there none under way, and time for one?
void SwapWriteCatchUp(SwapWrites writes) noexcept {
    if (!swap_job.left) return;
    if (writes != SwapWrites::None) (void)SwapJobWait(writes == SwapWrites::Budget);
    (void)SwapJobSettle();
}
// (EDEN_SWAP_SLOW_MS: nor does a write begin that its sender would not wait for, the storage being behind.)
bool SwapWriteMayGo(SwapWrites writes) noexcept {
    return !swap_job.left && !(writes == SwapWrites::Urgent && RecoverTimeUp()) &&
           !((writes == SwapWrites::Budget || recover_end_ns != 0) && SwapStorageSlow());
}
// Slots in 64 KiB units ("Units", further down; the host's check below uses these): what a unit's
// record in swap_units says besides a slot of the store + 1.
constexpr std::uint32_t UnitZero = SwapZeroUnit, UnitHere = 0x40000000u, UnitPacked = 0x80000000u, UnitIndex = 0x3FFFFFFFu;
constexpr std::size_t UnitPackMax = SwapUnit * 3 / 4; // (Lichii's: 48 of 64 KiB)
bool UnitZstdStart() noexcept;
std::size_t UnitsOut(const std::uint8_t* bytes, std::uint32_t mask, std::uint32_t* units, std::uint16_t* sizes,
                     std::uint8_t* packed, std::size_t used, SwapWrites writes, bool* wrote) noexcept;
bool UnitFill(std::uint8_t* to, std::uint32_t record, std::uint16_t size, const std::uint8_t* piece) noexcept;
// The 2 MiB at `at` (readable, and written by no one meanwhile) into the store: `units` gets the
// slot + 1 of each of its 64 KiB, SwapZeroUnit for those of zeroes. False when the slot stays as
// it is: it needs writes that `writes`, the budget or the store's room do not allow, or one failed
// (swapping then ends). pack_mutex held.
bool SwapOutSlot(std::uintptr_t at, std::uint32_t* units, SwapWrites writes) noexcept {
    const auto* const bytes = reinterpret_cast<const std::uint8_t*>(at);
    std::uint64_t hashes[SwapUnits];
    std::size_t fresh = 0, found = 0, zeroes = 0;
    SwapWriteCatchUp(writes);
    if (!SwapOn()) return false; // (the write that was left failed)
    if (writes != SwapWrites::None) SwapMakeRoom(); // (EglantinePS5, EDEN_SWAP_REUSE: before anything is looked up)
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        const std::uint8_t* const here = bytes + unit * SwapUnit;
        if (SwapUnitZero(here)) {
            units[unit] = SwapZeroUnit;
            ++zeroes;
            continue;
        }
        hashes[unit] = SwapUnitHash(here);
        units[unit] = SwapFind(here, hashes[unit]);
        if (units[unit] != 0) {
            ++found;
            continue;
        }
        if (writes == SwapWrites::None) {
            swap_missed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        ++fresh;
    }
    if (fresh != 0) {
        // (EglantinePS5, EDEN_SWAP_READS_FIRST: the keeper's write waits while the store is being read)
        if (!SwapWriteMayGo(writes) || (writes == SwapWrites::Budget && !BackgroundWriteMayGo())) {
            swap_refused = true;
            return false;
        }
        if (!StoreRoomFor(fresh)) {
            swap_full.fetch_add(1, std::memory_order_relaxed);
            swap_refused = true;
            return false;
        }
        if (!SwapBudget(fresh * SwapUnit, writes == SwapWrites::Urgent)) {
            swap_refused = true;
            return false;
        }
        // The new units go in one write, side by side in the slot's order. Each run of them used to
        // be a write of its own, and a write costs 5 ms whatever its size: late in an hour of a racing game,
        // when the store has most units of a slot and the new ones lie scattered
        // between them, 971 MiB took 85 s to write (11 MiB a second, where whole slots go at 190),
        // with frames of 10 to 29 s while a load waited for them.
        std::uint64_t gathered[SwapUnits];
        std::uint8_t place[SwapUnits], twin[SwapUnits]; // of a new unit: its place in the write; the unit it repeats
        std::size_t count = 0;
        swap_gather_kept = 0;
        for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
            twin[unit] = 0xFF;
            if (units[unit] != 0) continue;
            // Two units of this slot with the same bytes: the second is the first's slot.
            for (std::size_t earlier = 0; earlier < unit; ++earlier) {
                if (units[earlier] != 0 || twin[earlier] != 0xFF || hashes[earlier] != hashes[unit] ||
                    std::memcmp(bytes + earlier * SwapUnit, bytes + unit * SwapUnit, SwapUnit) != 0)
                    continue;
                twin[unit] = static_cast<std::uint8_t>(earlier);
                break;
            }
            if (twin[unit] != 0xFF) continue;
            place[unit] = static_cast<std::uint8_t>(count);
            gathered[count] = hashes[unit];
            std::memcpy(swap_gather + count * SwapUnit, bytes + unit * SwapUnit, SwapUnit);
            ++count;
        }
        swap_append_background = writes == SwapWrites::Budget;
        const std::uint32_t first = SwapAppend(swap_gather, gathered, count);
        swap_append_background = false;
        if (first == SwapLater) { // (EglantinePS5: the slot stays; it goes once the store has it)
            swap_refused = true;
            return false;
        }
        if (first == 0) {
            SwapOff("a write failed");
            return false;
        }
        for (std::size_t unit = 0; unit < SwapUnits; ++unit)
            if (units[unit] == 0 && twin[unit] == 0xFF) units[unit] = first + place[unit];
        for (std::size_t unit = 0; unit < SwapUnits; ++unit)
            if (twin[unit] != 0xFF) units[unit] = units[twin[unit]];
    }
    swap_found.fetch_add(found, std::memory_order_relaxed);
    swap_zero_units.fetch_add(zeroes, std::memory_order_relaxed);
    return true;
}

// A slot's 2 MiB from the store into `view` (a fault handler: no lock, the store's slots never
// change while anything refers to them): false when they did not come back as they went.
bool SwapReadSlot(void* view, const std::uint32_t* units, std::uint64_t hash) noexcept {
    const std::uint64_t start = SwapNow();
    auto* const to = static_cast<std::uint8_t*>(view);
    bool ok = true;
    for (std::size_t unit = 0; unit < SwapUnits && ok;) {
        if (units[unit] == SwapZeroUnit) {
            std::memset(to + unit * SwapUnit, 0, SwapUnit);
            ++unit;
            continue;
        }
        // Units that went together lie in a row in the store: read in one call.
        std::size_t end = unit + 1;
        while (end < SwapUnits && units[end] != SwapZeroUnit && units[end] == units[end - 1] + 1 &&
               IsAssetId(units[end] - 1) == IsAssetId(units[unit] - 1))
            ++end;
        ok = units[unit] != 0 &&
             SwapInRead(StoreFdOf(units[unit] - 1), to + unit * SwapUnit, (end - unit) * SwapUnit, StoreOffsetOf(units[unit] - 1));
        unit = end;
    }
    ok = ok && FullHash(reinterpret_cast<std::uintptr_t>(view), SparseSlot) == hash;
    const std::uint64_t took = SwapNow() - start;
    swap_reads.fetch_add(1, std::memory_order_relaxed);
    swap_read_ns.fetch_add(took, std::memory_order_relaxed);
    std::uint64_t most = swap_read_max_ns.load(std::memory_order_relaxed);
    while (took > most && !swap_read_max_ns.compare_exchange_weak(most, took, std::memory_order_relaxed)) {}
    return ok;
}

// Per slot of the guest's range, the store's slot + 1 of each of its units while the store has its
// bytes (PackedSlot::swap; made with the packed table, under the slot's lock afterwards).
std::uint32_t* swap_units = nullptr;

// (EglantinePS5, EDEN_SWAP_REUSE; "The store's slots are written again", above) Which slots of the store no slot of the
// guest's memory refers to, as of now (pack_mutex held; a fault handler too: nothing allocated, nothing printed). A slot
// another thread has locked is read as it is: its records are only dropped there, never made, and a record still seen
// keeps its slot of the store.
void SwapReclaim() noexcept {
    if (swap_count == 0 || swap_table == nullptr || swap_hashes == nullptr) return;
    const std::uint64_t start = SwapNow();
    const std::size_t words = (std::size_t{swap_count} + 63) / 64;
    for (std::size_t word = 0; word < words; ++word) swap_free[word] = ~std::uint64_t{0};
    if (swap_count % 64 != 0) swap_free[words - 1] = (std::uint64_t{1} << (swap_count % 64)) - 1;
    const auto keep = [](std::uint32_t record) noexcept {
        // (Not: no unit, a unit of zeroes, a unit with memory of its own or in the slot's packed piece, the asset store's.)
        if (record == 0 || record == SwapZeroUnit || (record & (UnitHere | UnitPacked)) != 0 || record - 1 >= swap_count) return;
        swap_free[(record - 1) >> 6] &= ~(std::uint64_t{1} << ((record - 1) & 63));
    };
    const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    if (table != nullptr && swap_units != nullptr)
        for (std::size_t slot = 0; slot < swap_ref_slots; ++slot) {
            if (table[slot].swap == 0 && !table[slot].units) continue;
            for (std::size_t unit = 0; unit < SwapUnits; ++unit) keep(swap_units[slot * SwapUnits + unit]);
        }
    for (std::size_t i = 0; i < swap_check_root_count; ++i) keep(swap_check_roots[i]);
    std::uint32_t free_slots = 0;
    for (std::size_t word = 0; word < words; ++word) free_slots += static_cast<std::uint32_t>(__builtin_popcountll(swap_free[word]));
    swap_free_count.store(free_slots, std::memory_order_relaxed);
    swap_live_seen.store(swap_count - free_slots, std::memory_order_relaxed);
    // The lookup table anew when slots were written over since it was made: their old places go. Every slot is in it,
    // the free ones too (found by their bytes until they are written over: SwapFind).
    if (swap_stale != 0) {
        std::memset(swap_table, 0, SwapTableSize * sizeof(std::uint32_t));
        for (std::uint32_t slot = 0; slot < swap_count; ++slot) SwapTableInsert(swap_hashes[slot], slot);
        for (std::uint32_t slot = 0; slot < asset_count; ++slot) SwapTableInsert(asset_hashes[slot], AssetBase + slot);
        swap_stale = 0;
    }
    swap_looks.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t took = SwapNow() - start;
    if (took > swap_look_max_ns.load(std::memory_order_relaxed)) swap_look_max_ns.store(took, std::memory_order_relaxed);
}
// A slot of the guest's memory is about to go to the store with writes (SwapOutSlot, UnitsOut; pack_mutex held), before
// any of its units is looked up there: with no room to append a whole slot and no free run for one, the store is looked
// over for slots nothing refers to, EDEN_SWAP_REUSE_EVERY_MS (200) after the last look at the earliest.
void SwapMakeRoom() noexcept {
    if (swap_job.left) return; // (EglantinePS5, EDEN_SWAP_WRITER: no append comes now, and the slots being written are nobody's yet)
    if (!SwapOn() || !SwapReuseOn() || swap_count + SwapUnits <= swap_limit || SwapFreeRun(SwapUnits) != SwapNoRun) return;
    static const std::uint64_t every = EnvOr("EDEN_SWAP_REUSE_EVERY_MS", 200) * 1'000'000ull;
    const std::uint64_t now = SwapNow();
    if (swap_look_ns != 0 && now - swap_look_ns < every) return;
    swap_look_ns = now;
    SwapReclaim();
}

// Forgets a slot's packed data, in the packed store or in the swap store (the slot is locked).
void UnitForget(std::size_t slot) noexcept;
void ForgetPacked(std::size_t slot) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    if (table == nullptr) return;
    if (table[slot].units) {
        UnitForget(slot);
        return;
    }
    if (table[slot].swap != 0) { // (its units stay where they are: the store is found by contents)
        swap_slots.fetch_sub(1, std::memory_order_relaxed);
    } else if (table[slot].data != nullptr) {
        packed_count.fetch_sub(1, std::memory_order_relaxed);
        packed_bytes.fetch_sub(table[slot].size, std::memory_order_relaxed);
        StoreRelease(table[slot].data, table[slot].size);
    }
    table[slot] = {};
}
// The swap store holds the slot's bytes (a Packed slot's only copy, or a Clean or Idle slot's second).
bool InSwap(std::size_t slot) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    return table != nullptr && table[slot].swap != 0;
}

