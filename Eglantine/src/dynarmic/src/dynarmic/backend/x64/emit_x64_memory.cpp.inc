// The fastmem fault callback without code writes (headless/dynarmic/fastmem-callback.cmake),
// in the A64 unit (EDEN_FASTMEM_A64_UNIT): the A32 unit keeps upstream's code.
#ifdef EDEN_FASTMEM_A64_UNIT
extern "C" bool eden_jit_invalidate_running(unsigned long long pc, unsigned long long location) __attribute__((weak));  // jit_impl.inc
inline std::atomic<unsigned long long> eden_fastmem_demotions{0};
inline std::atomic<unsigned long long> eden_fastmem_repeats{0};  // faults at sites already demoted
extern "C" unsigned long long eden_fastmem_repeat_count() { return eden_fastmem_repeats.load(std::memory_order_relaxed); }
// Read by the fastmem window report (src/host_memory.cpp).
extern "C" unsigned long long eden_fastmem_demotion_count() { return eden_fastmem_demotions.load(std::memory_order_relaxed); }
namespace {
// (EglantinePS5) EDEN_JIT_SITE_LOCKS (default 1; 0: one process-wide mutex as before). Every memory access of every
// block a core compiled took one mutex of the whole process three times: to ask whether the site is demoted
// (ShouldFastmem, and the page-reuse pass before it) and to record the site's patch (AddFastmemPatch). Alone a core
// never waits there; when the game's six job threads meet new code together (actors made at a race's start) the six
// compilations queued on it and slept in the kernel between hand-offs: blocks that take 45-60 us each at boot took
// 120-1000 us (bench-fq1-2p: 1.8 s of compiling in the late frames of 60-200 s, 2 s of 4.3 s on a core for the
// BaseProcExecutor threads). Now a compilation waits for nobody but a fault in its own emitter's code:
//  - the demoted sites are asked through a filter of atomic bits first (no lock: nearly every site is not demoted),
//    then under a shared lock; only a demotion (a fault) or a list's load takes it exclusively;
//  - an emitter's patch list and its own do_not_fastmem have the emitter's mutex (A64EmitX64::eden_patch_mutex):
//    one uncontended lock for each site recorded, none to ask.
bool EdenSiteLocksSplit() {
    static const bool split = [] {
        const char* value = std::getenv("EDEN_JIT_SITE_LOCKS");
        return !(value != nullptr && value[0] == '0');
    }();
    return split;
}
// EDEN_JIT_SITE_LOCKS=0: the one mutex, for the demoted sites and every emitter's lists.
std::mutex& EdenFastmemSiteMutex() {
    static std::mutex mutex;
    return mutex;
}
// The demoted sites' own lock otherwise.
std::shared_mutex& EdenFastmemDemotedMutex() {
    static std::shared_mutex mutex;
    return mutex;
}
// The mutex of an emitter's lists.
std::mutex& EdenPatchMutex(std::mutex& own) {
    return EdenSiteLocksSplit() ? own : EdenFastmemSiteMutex();
}
// Sites a fault took off fastmem, on any core: (block location, IR instruction index).
std::set<std::pair<u64, u32>>& EdenFastmemDemoted() {
    static std::set<std::pair<u64, u32>> demoted;
    return demoted;
}
// The filter: two bits a site of 2^22. A site whose bits are not both set is not demoted (bits are only ever set,
// and set before the site is in the set's lock-free readers' view: a reader that misses a site being demoted right
// now compiles it on the window once more, as one that asked just before the fault always could).
std::array<std::atomic<u64>, 1 << 16>& EdenFastmemDemotedBits() {
    static std::array<std::atomic<u64>, 1 << 16> bits{};
    return bits;
}
std::pair<u32, u32> EdenFastmemDemotedHash(u64 location, u32 inst) {
    u64 x = (location ^ (u64{inst} << 40)) * 0x9E3779B97F4A7C15ull;
    x ^= x >> 29;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 32;
    return {static_cast<u32>(x) & ((1u << 22) - 1), static_cast<u32>(x >> 32) & ((1u << 22) - 1)};
}
void EdenFastmemDemotedMark(u64 location, u32 inst) {
    const auto [a, b] = EdenFastmemDemotedHash(location, inst);
    auto& bits = EdenFastmemDemotedBits();
    bits[a >> 6].fetch_or(u64{1} << (a & 63), std::memory_order_relaxed);
    bits[b >> 6].fetch_or(u64{1} << (b & 63), std::memory_order_release);
}
// Whether a site is demoted. `held`: EDEN_JIT_SITE_LOCKS=0 and the caller holds the one mutex.
bool EdenFastmemSiteDemoted(u64 location, u32 inst, bool held = false) {
    if (!EdenSiteLocksSplit()) {
        if (held) {
            return EdenFastmemDemoted().count({location, inst}) > 0;
        }
        std::lock_guard lock{EdenFastmemSiteMutex()};
        return EdenFastmemDemoted().count({location, inst}) > 0;
    }
    const auto [a, b] = EdenFastmemDemotedHash(location, inst);
    const auto& bits = EdenFastmemDemotedBits();
    if ((bits[a >> 6].load(std::memory_order_acquire) >> (a & 63) & 1) == 0 ||
        (bits[b >> 6].load(std::memory_order_acquire) >> (b & 63) & 1) == 0) {
        return false;
    }
    std::shared_lock lock{EdenFastmemDemotedMutex()};
    return EdenFastmemDemoted().count({location, inst}) > 0;
}
// (EglantinePS5) Why each demoted site left the window (src/fastmem.h, Window64Refusal) and how many sessions ago a
// fault last took it off (0: this session): what the kept list is pruned by (eden_fastmem64_save_sites). Under the
// demoted sites' lock, with the set.
struct EdenFastmemSiteInfo {
    u8 reason = 0, age = 0;
};
std::map<std::pair<u64, u32>, EdenFastmemSiteInfo>& EdenFastmemSiteInfos() {
    static std::map<std::pair<u64, u32>, EdenFastmemSiteInfo> infos;
    return infos;
}
// Demotes a site; whether it was not demoted yet. `held`: as above.
bool EdenFastmemDemote(u64 location, u32 inst, bool held, u8 reason = 0, u8 age = 0) {
    const auto demote = [&] {
        const bool first = EdenFastmemDemoted().insert({location, inst}).second;
        if (first) EdenFastmemSiteInfos()[{location, inst}] = {reason, age};
        return first;
    };
    if (!EdenSiteLocksSplit()) {
        if (held) {
            return demote();
        }
        std::lock_guard lock{EdenFastmemSiteMutex()};
        return demote();
    }
    std::unique_lock lock{EdenFastmemDemotedMutex()};
    EdenFastmemDemotedMark(location, inst);
    return demote();
}
[[maybe_unused]] u64 EdenFastmemSitePC(A64::Jit*, IR::LocationDescriptor location) {
    return A64::LocationDescriptor{location}.PC();
}
[[maybe_unused]] u64 EdenFastmemSitePC(A32::Jit*, IR::LocationDescriptor location) {
    return A32::LocationDescriptor{location}.PC();
}

// ---- (EglantinePS5, measurement) EDEN_FASTMEM64_PATH_STATS=1 ----
// How many of the guest's loads and stores run on the window (fastmem) and how many on the page-table path, which
// a site takes for the rest of the session once the window refused it a fault (FastmemCallback below). A profile of
// the JIT's code cannot tell the two apart. With the switch on, every plain load and store compiled from then on
// counts itself: the ones on the window in a block of counters of their emitter (a core's JIT: no line shared
// between cores), the ones on the page-table path in their site's own entry (EdenPathSite: its executions, and the
// times the table had no page for it and the access went to the C++ fallback), kept with why the window refused the
// site (the window's reason for the fault that took it off: src/fastmem.h, Window64Refusal). The count is a load,
// an add without flags and a store around two pushes: no register and no flag changes (and nothing atomic: a site
// run by two cores at once may lose counts). Off (the default): nothing is emitted and nothing allocated.
// Exclusive accesses are not counted. eden_fastmem_path_report writes the totals a second since its last call
// and the sites that ran most.
bool EdenPathStats() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_FASTMEM64_PATH_STATS");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}
enum : unsigned { EdenPathFastRead, EdenPathFastWrite, EdenPathTableRead, EdenPathTableWrite, EdenPathCallRead, EdenPathCallWrite, EdenPathKinds = 8 };
struct alignas(64) EdenPathBlock {
    u64 n[EdenPathKinds];
};
constexpr std::size_t EdenPathBlocks = 64;
EdenPathBlock eden_path_blocks[EdenPathBlocks];
std::atomic<const void*> eden_path_owners[EdenPathBlocks];
// The emitter's block of counters (the last one is shared by the emitters past the 63rd).
u64* EdenPathBlockOf(const void* emitter) {
    for (std::size_t i = 0; i < EdenPathBlocks - 1; ++i) {
        const void* owner = eden_path_owners[i].load(std::memory_order_acquire);
        if (owner == emitter || (owner == nullptr && (eden_path_owners[i].compare_exchange_strong(owner, emitter) || owner == emitter)))
            return eden_path_blocks[i].n;
    }
    return eden_path_blocks[EdenPathBlocks - 1].n;
}
struct EdenPathSite {
    u64 key;       // 0: free (claimed by compare-and-swap)
    u64 location;  // the block's location descriptor
    u64 count;     // executions on the page-table path (written by the JIT's code)
    u64 calls;     // of them, accesses the table had no page for: the C++ fallback (a write-tracked page, mostly)
    u64 seen;      // `count` at the last report
    u32 inst;      // the IR instruction's index in its block
    u8 reason;     // Window64Refusal
    u8 write;
};
constexpr std::size_t EdenPathSites = std::size_t{1} << 16;  // (3 MiB, with the switch on only)
constexpr u8 EdenPathReasonLoaded = 11;  // (src/fastmem.h, RefusedLoaded)
constexpr unsigned EdenPathReasons = 12;
const char* const eden_path_reason_names[EdenPathReasons] = {"other", "no_region", "unmapped", "read_blocked", "write_tracked", "write_beside",
                                                             "scattered", "misaligned", "piece_cap", "slot_fine", "slot", "loaded"};
EdenPathSite* EdenPathSiteTable() {
    static EdenPathSite* const table = static_cast<EdenPathSite*>(std::calloc(EdenPathSites, sizeof(EdenPathSite)));
    return table;
}
EdenPathSite eden_path_site_lost{};  // the sites past the table's room, together
EdenPathSite* EdenPathSiteOf(u64 location, u32 inst) {
    EdenPathSite* const table = EdenPathSiteTable();
    if (table == nullptr) return &eden_path_site_lost;
    u64 key = (location ^ (u64{inst} << 44)) * 0x9E3779B97F4A7C15ull;
    key ^= key >> 31;
    key |= 1;
    for (std::size_t i = 0, at = static_cast<std::size_t>(key >> 20); i < 64; ++i, ++at) {
        EdenPathSite& site = table[at & (EdenPathSites - 1)];
        u64 have = __atomic_load_n(&site.key, __ATOMIC_ACQUIRE);
        if (have == 0 && __atomic_compare_exchange_n(&site.key, &have, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            site.location = location;
            site.inst = inst;
            return &site;
        }
        if (have == key) return &site;
    }
    return &eden_path_site_lost;
}
void EdenPathEmitCount(BlockOfCode& code, const u64* cell) {
    code.push(rax);
    code.push(rcx);
    code.mov(rax, std::bit_cast<u64>(cell));
    code.mov(rcx, code.qword[rax]);
    code.lea(rcx, code.ptr[rcx + 1]);
    code.mov(code.qword[rax], rcx);
    code.pop(rcx);
    code.pop(rax);
}
using EdenPathSiteRef = EdenPathSite*;
// A load or store compiled onto the window.
void EdenPathCountFast(BlockOfCode& code, const void* emitter, bool write) {
    if (!EdenPathStats()) return;
    EdenPathEmitCount(code, &EdenPathBlockOf(emitter)[write ? EdenPathFastWrite : EdenPathFastRead]);
}
// One compiled onto the page-table path; its site, for EdenPathCountCall.
EdenPathSiteRef EdenPathCountTable(BlockOfCode& code, const void* emitter, IR::LocationDescriptor location, unsigned inst, bool write) {
    if (!EdenPathStats()) return nullptr;
    EdenPathEmitCount(code, &EdenPathBlockOf(emitter)[write ? EdenPathTableWrite : EdenPathTableRead]);
    EdenPathSite* const site = EdenPathSiteOf(location.Value(), static_cast<u32>(inst));
    if (site->reason == 0) site->reason = EdenPathReasonLoaded;  // (no fault of this session took it off the window)
    site->write = write ? 1 : 0;
    EdenPathEmitCount(code, &site->count);
    return site;
}
// Its fallback call (emitted where the page-table lookup found no page).
void EdenPathCountCall(BlockOfCode& code, const void* emitter, EdenPathSiteRef site, bool write) {
    if (site == nullptr) return;
    EdenPathEmitCount(code, &EdenPathBlockOf(emitter)[write ? EdenPathCallWrite : EdenPathCallRead]);
    EdenPathEmitCount(code, &site->calls);
}
}  // namespace

extern "C" unsigned eden_window64_last_refusal() __attribute__((weak));  // src/host_memory.cpp
extern "C" int eden_fastmem_path_stats() { return EdenPathStats() ? 1 : 0; }
// The counters as text, a second since the last call (one caller: the 5 s report): the accesses on the window and
// on the page-table path (and of those the fallback calls), the page-table accesses by why their sites left the
// window (with the sites that ran), then the `most` sites that ran most: pc#inst:r|w:reason=runs/s(calls/s).
extern "C" void eden_fastmem_path_report(char* out, std::size_t size, int most) {
    if (size) out[0] = 0;
    if (!EdenPathStats() || size == 0) return;
    static u64 last_ns = 0, last[EdenPathKinds] = {};
    timespec now_ts{};
    clock_gettime(CLOCK_MONOTONIC, &now_ts);
    const u64 now = static_cast<u64>(now_ts.tv_sec) * 1000000000ull + static_cast<u64>(now_ts.tv_nsec);
    const double seconds = last_ns != 0 && now > last_ns ? static_cast<double>(now - last_ns) / 1e9 : 0.0;
    last_ns = now;
    u64 total[EdenPathKinds] = {};
    for (std::size_t i = 0; i < EdenPathBlocks; ++i)
        for (unsigned k = 0; k < EdenPathKinds; ++k) total[k] += __atomic_load_n(&eden_path_blocks[i].n[k], __ATOMIC_RELAXED);
    std::size_t used = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-security"
    const auto add = [&](const char* format, auto... values) {
        if (used < size) used += static_cast<std::size_t>(std::snprintf(out + used, size - used, format, values...));
    };
#pragma clang diagnostic pop
    const auto rate = [&](u64 n) { return static_cast<unsigned long long>(seconds > 0 ? static_cast<double>(n) / seconds : 0.0); };
    u64 d[EdenPathKinds];
    for (unsigned k = 0; k < EdenPathKinds; ++k) d[k] = total[k] - last[k], last[k] = total[k];
    const u64 all = d[EdenPathFastRead] + d[EdenPathFastWrite] + d[EdenPathTableRead] + d[EdenPathTableWrite];
    add("dt=%.2fs fast/s: read=%llu write=%llu table/s: read=%llu write=%llu (%.2f%% of all) calls/s: read=%llu write=%llu", seconds,
        rate(d[EdenPathFastRead]), rate(d[EdenPathFastWrite]), rate(d[EdenPathTableRead]), rate(d[EdenPathTableWrite]),
        all ? 100.0 * static_cast<double>(d[EdenPathTableRead] + d[EdenPathTableWrite]) / static_cast<double>(all) : 0.0,
        rate(d[EdenPathCallRead]), rate(d[EdenPathCallWrite]));
    EdenPathSite* const table = EdenPathSiteTable();
    if (table == nullptr) return;
    struct Top {
        u64 runs;
        const EdenPathSite* site;
    };
    constexpr int TopMost = 32;
    Top top[TopMost];
    int tops = 0;
    most = std::clamp(most, 0, TopMost);
    u64 by_reason[EdenPathReasons] = {}, sites_by_reason[EdenPathReasons] = {}, sites_all[EdenPathReasons] = {};
    std::size_t sites = 0;
    for (std::size_t i = 0; i < EdenPathSites; ++i) {
        EdenPathSite& site = table[i];
        if (__atomic_load_n(&site.key, __ATOMIC_ACQUIRE) == 0) continue;
        ++sites;
        const u64 count = __atomic_load_n(&site.count, __ATOMIC_RELAXED);
        const u64 runs = count - site.seen;
        site.seen = count;
        const unsigned reason = site.reason < EdenPathReasons ? site.reason : 0;
        ++sites_all[reason];
        if (runs == 0) continue;
        by_reason[reason] += runs;
        ++sites_by_reason[reason];
        if (most == 0) continue;
        int at = tops;
        while (at > 0 && top[at - 1].runs < runs) --at;
        if (at >= most) continue;
        if (tops < most) ++tops;
        for (int j = tops - 1; j > at; --j) top[j] = top[j - 1];
        top[at] = {runs, &site};
    }
    add(" sites=%zu lost_runs=%llu by_reason (runs/s, sites that ran/known):", sites,
        static_cast<unsigned long long>(__atomic_load_n(&eden_path_site_lost.count, __ATOMIC_RELAXED)));
    for (unsigned reason = 0; reason < EdenPathReasons; ++reason)
        if (sites_all[reason])
            add(" %s=%llu(%llu/%llu)", eden_path_reason_names[reason], rate(by_reason[reason]),
                static_cast<unsigned long long>(sites_by_reason[reason]), static_cast<unsigned long long>(sites_all[reason]));
    add(" top:");
    for (int i = 0; i < tops; ++i) {
        const EdenPathSite& site = *top[i].site;
        add(" %llx#%u:%c:%s=%llu(%llu)",
            static_cast<unsigned long long>(A64::LocationDescriptor{IR::LocationDescriptor{site.location}}.PC()), site.inst,
            site.write ? 'w' : 'r', eden_path_reason_names[site.reason < EdenPathReasons ? site.reason : 0], rate(top[i].runs),
            static_cast<unsigned long long>(__atomic_load_n(&site.calls, __ATOMIC_RELAXED)));
    }
}

// For the page-reuse pass (headless/dynarmic/page_reuse_pass.inc): whether a site is off the window.
extern "C" bool eden_fastmem64_site_demoted(unsigned long long location, unsigned inst) {
    return EdenFastmemSiteDemoted(location, static_cast<u32>(inst));
}

// The demoted sites of a title, kept across sessions (headless/main.cpp): a later session compiles
// them off the window from the start instead of learning them again through faults. Saved relative
// to the game's code, which loads elsewhere each session, with the game's build ID; another build's
// list is ignored, and so is an older format's list learned under other window rules (EF64: before
// stacks were given pages that agree with the window; EF65: before pieces with an unmapped page were
// shown; EF66/EF67: before and after reads of Fine slots were shown their pieces, without reasons).
// Bump the format whenever the window's rules change.
// (EglantinePS5) "EF68": the list no longer only grows. It was the union of every session's sites (a site
// kept is off the window from the start, so nothing ever showed that it need not be): 57-65k sites in a warm
// 2P run of a racing game against the ~13-23k a cold run learns, and 36-43% of the guest's loads and
// stores on the page-table path against 6-20% cold (bench-fsw-2p, bench-fs-2p, bench-fsf-2p). Now:
//  - a site is kept with why the window refused it and its age, the sessions since a fault last took it off;
//  - only sites refused for what lasts are kept: a write to a write-protected page or beside one in its
//    16 KiB, and backing out of step with the window (misaligned, scattered). A read of a Fine slot, a region
//    with nothing mapped, a page table short and the like are learned again if they come again;
//  - a kept site whose age reaches EDEN_FASTMEM64_SITES_TRIAL (default 3 sessions; 0: never, as before) is
//    on trial: not taken off the window this session. If the window refuses it again it is kept afresh;
//    if not it is gone from the list. A new site starts at an age spread over the trial's sessions (by
//    its address), so that a third of the list is on trial each session, not all of it every third;
//  - at most EDEN_FASTMEM64_SITES_MAX sites (default 32768), the youngest first.
// File: "EF68", the build ID (32 bytes), then per site its location less the code start (8 bytes), its IR
// instruction index (4 bytes), its reason and its age (1 byte each).
static unsigned EdenFastmemSitesTrial() {
    static const unsigned trial = [] {
        const char* value = std::getenv("EDEN_FASTMEM64_SITES_TRIAL");
        return value != nullptr && value[0] != 0 ? static_cast<unsigned>(std::clamp<long>(std::strtol(value, nullptr, 10), 0, 200)) : 3u;
    }();
    return trial;
}
static std::size_t EdenFastmemSitesMax() {
    static const std::size_t most = [] {
        const char* value = std::getenv("EDEN_FASTMEM64_SITES_MAX");
        return static_cast<std::size_t>(value != nullptr && value[0] != 0 ? std::clamp<long>(std::strtol(value, nullptr, 10), 0, 1 << 22) : 32768);
    }();
    return most;
}
// Whether a refusal's reason lasts (Window64Refusal: 4 a write to a protected page, 5 a write beside one, 6 the
// 16 KiB scattered in the backing, 7 the backing off 16 KiB).
static bool EdenFastmemReasonKept(u8 reason) {
    return reason >= 4 && reason <= 7;
}
static std::atomic<std::size_t> eden_fastmem_sites_on_trial{0};
// (EglantinePS5) The sites file is written on a thread of its own (a close waited ~0.7 s for the
// drive): held while it writes, so a load (the next game) waits for a write still under way. A
// process that ends meanwhile leaves the ".new" file unfinished and the old one in place.
// EDEN_FASTMEM64_SAVE_ASYNC=0: written by the caller, as before.
inline std::mutex& EdenFastmemSitesFileMutex() {
    static std::mutex mutex;
    return mutex;
}

extern "C" std::size_t eden_fastmem64_load_sites(const char* path, unsigned long long code_start,
                                                 const unsigned char* build) {
    std::lock_guard file_lock{EdenFastmemSitesFileMutex()};
    std::FILE* file = std::fopen(path, "rb");
    if (!file) return 0;
    char magic[4];
    unsigned char saved[32];
    std::size_t loaded = 0, on_trial = 0;
    const unsigned trial = EdenFastmemSitesTrial();
    if (std::fread(magic, 1, 4, file) == 4 && std::memcmp(magic, "EF68", 4) == 0 &&
        std::fread(saved, 1, 32, file) == 32 && std::memcmp(saved, build, 32) == 0) {
        u64 offset;
        u32 inst;
        u8 reason, age;
        while (std::fread(&offset, sizeof(offset), 1, file) == 1 && std::fread(&inst, sizeof(inst), 1, file) == 1 &&
               std::fread(&reason, 1, 1, file) == 1 && std::fread(&age, 1, 1, file) == 1) {
            const u8 now = static_cast<u8>(std::min<unsigned>(age + 1u, 255u));
            if (trial != 0 && now >= trial) {
                ++on_trial;  // on the window this session: kept again only if it is refused again
                continue;
            }
            loaded += EdenFastmemDemote(offset + code_start, inst, false, reason, now);
        }
    }
    std::fclose(file);
    eden_fastmem_sites_on_trial.store(on_trial, std::memory_order_relaxed);
    std::fprintf(stderr, "EDEN_FASTMEM64 sites: loaded=%zu on_trial=%zu (trial after %u sessions, at most %zu kept)\n", loaded, on_trial,
                 trial, EdenFastmemSitesMax());
    return loaded;
}
extern "C" std::size_t eden_fastmem64_save_sites(const char* path, unsigned long long code_start,
                                                 unsigned long long code_size, const unsigned char* build) {
    // Copied under the lock and written after it: fault handlers take the same lock.
    struct Kept {
        u64 offset;
        u32 inst;
        u8 reason, age;
    };
    std::vector<Kept> sites;
    std::size_t transient = 0;
    const unsigned trial = EdenFastmemSitesTrial();
    const auto copy = [&] {
        for (const auto& [site, info] : EdenFastmemSiteInfos()) {
            const u64 pc = A64::LocationDescriptor{IR::LocationDescriptor{site.first}}.PC();
            if (pc < code_start || pc - code_start >= code_size) continue;
            if (!EdenFastmemReasonKept(info.reason)) {
                ++transient;
                continue;
            }
            u8 age = info.age;
            // (a site a fault of this session took off: its age spread over the trial's sessions)
            if (age == 0 && trial > 1) age = static_cast<u8>((((site.first ^ (u64{site.second} << 40)) * 0x9E3779B97F4A7C15ull) >> 40) % trial);
            sites.push_back({site.first - code_start, site.second, info.reason, age});
        }
    };
    if (EdenSiteLocksSplit()) {
        std::shared_lock lock{EdenFastmemDemotedMutex()};
        copy();
    } else {
        std::lock_guard lock{EdenFastmemSiteMutex()};
        copy();
    }
    std::size_t capped = 0;
    if (const std::size_t most = EdenFastmemSitesMax(); sites.size() > most) {
        std::stable_sort(sites.begin(), sites.end(), [](const Kept& a, const Kept& b) { return a.age < b.age; });
        capped = sites.size() - most;
        sites.resize(most);
    }
    const std::size_t on_trial = eden_fastmem_sites_on_trial.load(std::memory_order_relaxed);
    const std::size_t count = sites.size();
    auto write = [path = std::string{path}, build = std::array<unsigned char, 32>{}, sites = std::move(sites),
                        transient, capped, on_trial](const unsigned char* build_bytes) mutable {
        if (build_bytes != nullptr) std::memcpy(build.data(), build_bytes, build.size());
        std::lock_guard file_lock{EdenFastmemSitesFileMutex()};
        const std::string fresh = path + ".new";
        std::FILE* file = std::fopen(fresh.c_str(), "wb");
        if (!file) return std::size_t{0};
        std::size_t written = 0;
        bool ok = std::fwrite("EF68", 1, 4, file) == 4 && std::fwrite(build.data(), 1, 32, file) == 32;
        for (const Kept& site : sites) {
            if (!ok) break;
            ok = std::fwrite(&site.offset, sizeof(site.offset), 1, file) == 1 && std::fwrite(&site.inst, sizeof(site.inst), 1, file) == 1 &&
                 std::fwrite(&site.reason, 1, 1, file) == 1 && std::fwrite(&site.age, 1, 1, file) == 1;
            written += ok;
        }
        ok = std::fclose(file) == 0 && ok && std::rename(fresh.c_str(), path.c_str()) == 0;
        std::fprintf(stderr, "EDEN_FASTMEM64 sites: saved=%zu not_kept=%zu (their reason does not last) over_cap=%zu were_on_trial=%zu%s\n",
                     ok ? written : std::size_t{0}, transient, capped, on_trial, ok ? "" : " (write failed)");
        return ok ? written : std::size_t{0};
    };
    const char* async = std::getenv("EDEN_FASTMEM64_SAVE_ASYNC");
    if (async != nullptr && async[0] == '0') return write(build);
    std::array<unsigned char, 32> build_copy{};
    std::memcpy(build_copy.data(), build, build_copy.size());
    try {
        std::thread([write = std::move(write), build_copy]() mutable { (void)write(build_copy.data()); }).detach();
    } catch (...) {
        return 0;  // (no thread: the file stays as it was; the next save writes it)
    }
    return count;
}
#else
namespace {
// (EDEN_FASTMEM64_PATH_STATS counts the A64 unit's accesses only.)
using EdenPathSiteRef = void*;
[[maybe_unused]] inline void EdenPathCountFast(Dynarmic::Backend::X64::BlockOfCode&, const void*, bool) {}
[[maybe_unused]] inline EdenPathSiteRef EdenPathCountTable(Dynarmic::Backend::X64::BlockOfCode&, const void*, Dynarmic::IR::LocationDescriptor, unsigned, bool) {
    return nullptr;
}
[[maybe_unused]] inline void EdenPathCountCall(Dynarmic::Backend::X64::BlockOfCode&, const void*, EdenPathSiteRef, bool) {}
}  // namespace
#endif
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#define CONCATENATE_TOKENS(x, y) CONCATENATE_TOKENS_IMPL(x, y)
#define CONCATENATE_TOKENS_IMPL(x, y) x##y

#define AxxEmitX64 CONCATENATE_TOKENS(Axx, EmitX64)
#define AxxEmitContext CONCATENATE_TOKENS(Axx, EmitContext)
#define AxxJitState CONCATENATE_TOKENS(Axx, JitState)
#define AxxUserConfig Axx::UserConfig

namespace {
using Vector = std::array<u64, 2>;
}
#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
#else // PS5

constexpr bool checked_fastmem = std::is_same_v<AxxEmitContext, A32EmitContext>;
#endif // PS5

std::optional<AxxEmitX64::DoNotFastmemMarker> AxxEmitX64::ShouldFastmem(AxxEmitContext& ctx, IR::Inst* inst) const {
    EdenCompileStats::Scope eden_stage{EdenCompileStats::Fastmem};
    if (!conf.fastmem_pointer || !exception_handler.SupportsFastmem()) {
        return std::nullopt;
    }

    const auto marker = std::make_tuple(ctx.Location(), inst->GetName());
#ifdef EDEN_FASTMEM_A64_UNIT
    std::unique_lock eden_lock{EdenFastmemSiteMutex(), std::defer_lock};
    if (!EdenSiteLocksSplit()) {
        eden_lock.lock();
    }
    if (EdenFastmemSiteDemoted(IR::LocationDescriptor{std::get<0>(marker)}.Value(), static_cast<u32>(std::get<1>(marker)), true)) {
        return std::nullopt;
    }
    if (EdenSiteLocksSplit()) {
        // This emitter's own do_not_fastmem is not asked: the fault callback puts every site it adds there into
        // the process's set as well, which was just asked (and reading it would need the emitter's mutex).
        return marker;
    }
#endif
    if (do_not_fastmem.count(marker) > 0) {
        return std::nullopt;
    }
    return marker;
}

void AxxEmitX64::AddFastmemPatch(CodePtr location, CodePtr resume_location, void (*callback)(), const DoNotFastmemMarker& marker, bool recompile) {
    EdenCompileStats::Scope eden_stage{EdenCompileStats::Fastmem};
#ifdef EDEN_FASTMEM_A64_UNIT
    std::lock_guard eden_lock{EdenPatchMutex(eden_patch_mutex)};
#endif
    const u64 base = std::bit_cast<u64>(code.getCode());
    const auto offset = [base](u64 address) {
        ASSERT(address >= base && address - base <= UINT32_MAX);
        return u32(address - base);
    };
    FastmemPatchInfo info{
        .rip = offset(std::bit_cast<u64>(location)),
        .resume_rip = offset(std::bit_cast<u64>(resume_location)),
        .callback = offset(std::bit_cast<u64>(callback)),
        .inst_name = 0,
        .recompile = 0,
        .location = std::get<0>(marker),
    };
    info.inst_name = std::get<1>(marker);
    info.recompile = recompile ? 1 : 0;
    auto it = fastmem_patch_info.end();
    if (!fastmem_patch_info.empty() && fastmem_patch_info.back().rip >= info.rip) {
        it = std::lower_bound(fastmem_patch_info.begin(), fastmem_patch_info.end(), info.rip,
                              [](const FastmemPatchInfo& entry, u32 value) { return entry.rip < value; });
        if (it != fastmem_patch_info.end() && it->rip == info.rip) {
            return;
        }
    }
    fastmem_patch_info.insert(it, info);
}

FakeCall AxxEmitX64::FastmemCallback(u64 rip_) {
#ifdef EDEN_FASTMEM_A64_UNIT
    std::unique_lock eden_lock{EdenPatchMutex(eden_patch_mutex)};
#endif
    const u64 base = std::bit_cast<u64>(code.getCode());
    const auto iter = rip_ >= base && rip_ - base <= UINT32_MAX
                        ? std::lower_bound(fastmem_patch_info.begin(), fastmem_patch_info.end(), u32(rip_ - base),
                                           [](const FastmemPatchInfo& entry, u32 value) { return entry.rip < value; })
                        : fastmem_patch_info.end();
    if (iter != fastmem_patch_info.end() && iter->rip == u32(rip_ - base)) {
        FakeCall result{
            .call_rip = base + iter->callback,
            .ret_rip = base + iter->resume_rip,
        };
        if (iter->recompile) {
#ifndef EDEN_FASTMEM_A64_UNIT
            // A32 (its checked fastmem window, which faults only on races): upstream's handling.
            const DoNotFastmemMarker marker{iter->location, static_cast<unsigned>(iter->inst_name)};
            do_not_fastmem.insert(marker);
            InvalidateBasicBlocks({std::get<0>(marker)});
#else
            // No code is written here (headless/dynarmic/fastmem-callback.cmake).
            const DoNotFastmemMarker marker{iter->location, static_cast<unsigned>(iter->inst_name)};
            do_not_fastmem.insert(marker);
            // (the window's reason for this fault: kept with the site, for the list of later sessions)
            const unsigned eden_why = eden_window64_last_refusal ? eden_window64_last_refusal() : 0;
            const bool first = EdenFastmemDemote(IR::LocationDescriptor{std::get<0>(marker)}.Value(), static_cast<u32>(std::get<1>(marker)), true,
                                                 static_cast<u8>(eden_why < 256 ? eden_why : 0));
            eden_lock.unlock();
            if (EdenPathStats()) {
                // (EDEN_FASTMEM64_PATH_STATS) Why the window refused the fault, kept with the site.
                EdenPathSite* const site = EdenPathSiteOf(IR::LocationDescriptor{std::get<0>(marker)}.Value(), static_cast<u32>(std::get<1>(marker)));
                const unsigned why = eden_window64_last_refusal ? eden_window64_last_refusal() : 0;
                // (0xff: none given, shown as "other"; 0 stays "not set", which a site compiled off the window takes as "loaded")
                if (site->reason == 0 || site->reason == EdenPathReasonLoaded) site->reason = static_cast<u8>(why != 0 && why < EdenPathReasons ? why : 0xff);
            }
            eden_fastmem_demotions.fetch_add(1, std::memory_order_relaxed);
            if (!first) {
                const auto n = eden_fastmem_repeats.fetch_add(1, std::memory_order_relaxed);
                // EDEN_FASTMEM_REPEAT_LOG=1: the first repeats, to find what still runs a demoted block.
                static const bool log_repeats = std::getenv("EDEN_FASTMEM_REPEAT_LOG") != nullptr;
                if (log_repeats && (n < 40 || n % 200000 == 0))
                    std::fprintf(stderr, "EDEN_FASTMEM_REPEAT n=%llu rip=%llx base=%llx off=%llx location=%llx pc=%llx inst=%u\n",
                                 static_cast<unsigned long long>(n), static_cast<unsigned long long>(rip_),
                                 static_cast<unsigned long long>(base), static_cast<unsigned long long>(rip_ - base),
                                 static_cast<unsigned long long>(IR::LocationDescriptor{std::get<0>(marker)}.Value()),
                                 static_cast<unsigned long long>(EdenFastmemSitePC(jit_interface, std::get<0>(marker))),
                                 static_cast<unsigned>(std::get<1>(marker)));
            }
            const u64 pc = EdenFastmemSitePC(jit_interface, std::get<0>(marker));
            if (!eden_jit_invalidate_running || !eden_jit_invalidate_running(pc, IR::LocationDescriptor{std::get<0>(marker)}.Value()))
                jit_interface->InvalidateCacheRange(pc, 4);
#endif
        }
        return result;
    }
#if !defined(__PROSPERO__) // not PS5
    fmt::print("dynarmic: Segfault happened within JITted code at rip = {:016x}\n"
        "Segfault wasn't at a fastmem patch location!\n", rip_);
    UNREACHABLE(); //("iter != fastmem_patch_info.end()");
#else // PS5
    // Not one of this JIT's fastmem sites: no call is given, and the fault handler passes the fault on
    // to the crash report (formatting here, inside the signal handler, ended the app with no report).
    return FakeCall{0, 0};
#endif // PS5
}

// the full page-table lookup of a grouped access whose group lookup gave 0
// (headless/dynarmic/page-reuse.cmake), for code inside a deferred block: the direct table, its
// address space range-checked, misalignment detected only on page boundaries.
template<typename Config>
size_t EdenReuseAddressBits(const Config& config) {
    if constexpr (requires { config.page_table_address_space_bits; }) {
        return config.page_table_address_space_bits;
    } else {
        return 32;  // A32: never grouped
    }
}

inline void EdenReuseSlowLookup(BlockOfCode& code, size_t bitsize, bool detect, size_t valid_page_index_bits,
        Xbyak::Label& abort, Xbyak::Reg64 vaddr, Xbyak::Reg64 page) {
    if (bitsize != 8 && detect) {
        const u32 align_mask = static_cast<u32>(bitsize / 8 - 1);
        const u32 page_align_mask = static_cast<u32>(page_table_const_size - 1) & ~align_mask;
        Xbyak::Label aligned;
        code.test(vaddr, align_mask);
        code.jz(aligned);
        code.mov(page, vaddr);
        code.and_(page, page_align_mask);
        code.cmp(page, page_align_mask);
        code.je(abort, code.T_NEAR);
        code.L(aligned);
    }
    code.mov(page, vaddr);
    code.shr(page, int(page_table_const_bits));
    code.test(page, u32(-(1 << valid_page_index_bits)));
    code.jnz(abort, code.T_NEAR);
    EmitPageTableLoad(code, page, page, 3);
    code.test(page, page);
    code.jz(abort, code.T_NEAR);
}

// Where the state keeps the base of a window group that is past the window (A64 share_window_checks).
inline size_t EdenWindowSlotOffset([[maybe_unused]] int slot) {
#ifdef EDEN_FASTMEM_A64_UNIT
    return offsetof(A64JitState, eden_window_bases) + static_cast<size_t>(slot) * sizeof(u64);
#else
    UNREACHABLE();
#endif
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryRead(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());
    // a grouped access (headless/dynarmic/page-reuse.cmake), its group's page in args[0].
    if (!args[0].IsImmediate()) {
        const bool vector = (bitsize == 32 || bitsize == 64) && args[2].GetImmediateAccType() == IR::AccType::VEC;
        const Xbyak::Reg64 host = ctx.reg_alloc.UseGpr(code, args[0]);
        const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
        const Xbyak::Reg64 page = ctx.reg_alloc.ScratchGpr(code);
        const int value_idx = bitsize == 128 || vector ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
        const auto wrapped_fn = read_fallbacks[std::make_tuple(false, bitsize, vaddr.getIdx(), vector ? page.getIdx() : value_idx)];
        const bool detect = (conf.detect_misaligned_access_via_page_table & bitsize) != 0;
        const size_t valid_page_index_bits = EdenReuseAddressBits(conf) - page_table_const_bits;
        SharedLabel slow = ctx.GenSharedLabel(), abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
        const auto read = [this, vector, value_idx](const Xbyak::RegExp& address) {
            if constexpr (bitsize == 32 || bitsize == 64) {
                if (vector) {
                    if constexpr (bitsize == 32) code.movd(Xbyak::Xmm{value_idx}, code.dword[address]);
                    else code.movq(Xbyak::Xmm{value_idx}, code.qword[address]);
                    return;
                }
            }
            EmitReadMemoryMov<bitsize>(code, value_idx, address, false);
        };
        const EdenPathSiteRef path_site = EdenPathCountTable(code, this, ctx.Location(), inst->GetName(), false);
        code.test(host, host);
        code.jz(*slow, code.T_NEAR);
        read(host + vaddr);
        ctx.deferred_emits.emplace_back([=, this] {
            code.L(*slow);
            EdenReuseSlowLookup(code, bitsize, detect, valid_page_index_bits, *abort, vaddr, page);
            read(page + vaddr);
            code.jmp(*end, code.T_NEAR);
            code.L(*abort);
            EdenPathCountCall(code, this, path_site, false);
            code.call(wrapped_fn);
            if constexpr (bitsize == 32 || bitsize == 64) {
                if (vector) {
                    if constexpr (bitsize == 32) code.movd(Xbyak::Xmm{value_idx}, page.cvt32());
                    else code.movq(Xbyak::Xmm{value_idx}, page);
                }
            }
            code.jmp(*end, code.T_NEAR);
        });
        code.L(*end);
        if (bitsize == 128 || vector) {
            ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
        } else {
            ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
        }
        return;
    }
    // (EglantinePS5) An access planned with its block: args[1] is the base (A64 fold_window_offsets, share_window_checks).
    int window_slot = -1;
    std::optional<s32> window_disp;
#ifdef EDEN_FASTMEM_A64_UNIT
    if (const auto window = TakeWindowAccess(inst)) {
        window_disp = window->disp;
        window_slot = window->slot;
    }
#endif
    const auto fastmem_marker = window_disp ? std::optional<DoNotFastmemMarker>{std::make_tuple(ctx.Location(), inst->GetName())} : ShouldFastmem(ctx, inst);
    // The address is base + disp with the Add folded in here (A64 fold_address_offsets).
    std::optional<s32> disp = window_disp ? window_disp : args[1].IsImmediate() ? std::nullopt : code.FoldedAddressDisp(args[1].GetInst());

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.HostCall(code, nullptr, {}, args[1]);
            if (ordered) code.mfence();
            code.CallFunction(memory_read_128);
            ctx.reg_alloc.DefineValue(code, inst, xmm1);
        } else {
            ctx.reg_alloc.HostCall(code, inst, {}, args[1]);
            if (disp) {
                code.lea(code.ABI_PARAM2, code.ptr[code.ABI_PARAM2 + FoldedDisp(*disp)]);
            }
            code.mov(code.ABI_PARAM3.cvt32(), bitsize / CHAR_BIT);
            if (ordered) code.mfence();
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
            code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
#else // PS5
    if constexpr (checked_fastmem && (bitsize == 32 || bitsize == 64)) {
        if (fastmem_marker && args[2].GetImmediateAccType() == IR::AccType::VEC) {
            const auto vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
            const auto temporary = ctx.reg_alloc.ScratchGpr(code);
            const auto vector = ctx.reg_alloc.ScratchXmm(code);
            const auto wrapped_fn = read_fallbacks[std::make_tuple(false, bitsize, vaddr.getIdx(), temporary.getIdx())];
            SharedLabel blocked = ctx.GenSharedLabel(), abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
            EmitCheckedFastmemTest(code, vaddr, temporary, checked_read_blocked, *blocked);
            const auto location = code.getCurr();
            if constexpr (bitsize == 32) code.movd(vector, code.dword[r13 + vaddr]);
            else code.movq(vector, code.qword[r13 + vaddr]);
            ctx.deferred_emits.emplace_back([=, this, &ctx] {
                code.L(*blocked);
                const auto pointer = EmitCheckedFallbackLookup(code, ctx, bitsize, *abort, vaddr, temporary);
                if constexpr (bitsize == 32) code.movd(vector, code.dword[pointer]);
                else code.movq(vector, code.qword[pointer]);
                code.jmp(*end, code.T_NEAR);
                code.L(*abort);
                code.call(wrapped_fn);
                // A faulting direct load also returns here, with the value in temporary.
                AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_fastmem_failure);
                if constexpr (bitsize == 32) code.movd(vector, temporary.cvt32());
                else code.movq(vector, temporary);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
            });
            code.L(*end);
            ctx.reg_alloc.DefineValue(code, inst, vector);
            return;
        }
    }
#endif // PS5
    if constexpr (bitsize == 32 || bitsize == 64) {
        if (!fastmem_marker && args[2].GetImmediateAccType() == IR::AccType::VEC) {
            const auto vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
            const auto temporary = ctx.reg_alloc.ScratchGpr(code);
            const auto vector = ctx.reg_alloc.ScratchXmm(code);
            const auto wrapped_fn = read_fallbacks[std::make_tuple(false, bitsize, vaddr.getIdx(), temporary.getIdx())];
            SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
            const EdenPathSiteRef path_site = EdenPathCountTable(code, this, ctx.Location(), inst->GetName(), false);
            const auto pointer = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
            if constexpr (bitsize == 32) code.movd(vector, code.dword[pointer]);
            else code.movq(vector, code.qword[pointer]);
            ColdEmits(code, ctx).emplace_back([=, this, &ctx] {
                code.L(*abort);
                EdenPathCountCall(code, this, path_site, false);
                code.call(wrapped_fn);
                if constexpr (bitsize == 32) code.movd(vector, temporary.cvt32());
                else code.movq(vector, temporary);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
            });
            code.L(*end);
            ctx.reg_alloc.DefineValue(code, inst, vector);
            return;
        }
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const bool value_in_xmm = bitsize == 128 || (!ordered && LoadsScalarFP<bitsize>(code, ctx, inst));  // (fp_memory_in_xmm)
    const int value_idx = value_in_xmm ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
    if (disp && !fastmem_marker) {
        const Xbyak::Reg64 real_vaddr = ctx.reg_alloc.ScratchGpr(code);
        code.lea(real_vaddr, code.ptr[vaddr + FoldedDisp(*disp)]);
        vaddr = real_vaddr;
        disp.reset();
    }

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize != 128 && value_in_xmm ? FallbackXmmBits(bitsize) : bitsize, vaddr.getIdx(), value_idx)];

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();

    if (fastmem_marker) {
        // Use fastmem
        EdenPathCountFast(code, this, false);
#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
#else // PS5
        if constexpr (checked_fastmem) {
            const Xbyak::Reg64 index = ctx.reg_alloc.ScratchGpr(code);
            SharedLabel blocked = ctx.GenSharedLabel();
            EmitCheckedFastmemTest(code, vaddr, index, checked_read_blocked, *blocked);
            const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, r13 + vaddr, ordered);
            ctx.deferred_emits.emplace_back([=, this, &ctx] {
                code.L(*blocked);
                const auto fallback_ptr = EmitCheckedFallbackLookup(code, ctx, bitsize, *abort, vaddr, index);
                EmitReadMemoryMov<bitsize>(code, value_idx, fallback_ptr, ordered);
                code.jmp(*end, code.T_NEAR);
                code.L(*abort);
                code.call(wrapped_fn);
                AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_fastmem_failure);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
            });
        } else {
#endif // PS5
        if (window_slot >= 0) {
            // Checked with its base (EdenWindowBase): vaddr is the base, or r14 for one past the window.
            const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, r13 + vaddr + FoldedDisp(*disp), ordered, value_in_xmm);
            ColdEmits(code, ctx).emplace_back([=, this, &ctx] {
                const size_t slot = EdenWindowSlotOffset(window_slot);
                Xbyak::Label inside, inside_again;
                // The fallback comes back here: vaddr is the base again, or what stands for it.
                const auto resume = code.getCurr();
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(-*disp)]);
                code.cmp(vaddr, r14);
                code.jb(inside_again);
                code.mov(vaddr, r14);
                code.L(inside_again);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
                // A fault enters here, with the return to `resume` on the stack.
                const auto stub = code.getCurr<void (*)()>();
                code.cmp(vaddr, r14);
                code.jb(inside);
                code.mov(vaddr, code.qword[code.ABI_JIT_PTR + slot]);
                code.L(inside);
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(*disp)]);
                code.jmp(reinterpret_cast<const void*>(wrapped_fn), code.T_NEAR);
                AddFastmemPatch(location, resume, stub, *fastmem_marker, conf.recompile_on_fastmem_failure);
            });
        } else {
        bool require_abort_handling = false;
        auto src_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);
        if (disp) {
            src_ptr = src_ptr + FoldedDisp(*disp);
        }

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered, value_in_xmm);

        ColdEmits(code, ctx).emplace_back([=, this, &ctx] {
            if (disp) {
                // A fault enters `stub`, which adds disp to vaddr and tail-calls the fallback; the
                // fallback returns to `resume`, which takes disp off again.
                code.L(*abort);
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(*disp)]);
                code.call(wrapped_fn);
                const auto resume = code.getCurr();
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(-*disp)]);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
                const auto stub = code.getCurr<void (*)()>();
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(*disp)]);
                code.jmp(reinterpret_cast<const void*>(wrapped_fn), code.T_NEAR);
                AddFastmemPatch(location, resume, stub, *fastmem_marker, conf.recompile_on_fastmem_failure);
                return;
            }
            code.L(*abort);
            code.call(wrapped_fn);

            AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_fastmem_failure);

            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
        }
#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
#else // PS5
        }
#endif // PS5
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const EdenPathSiteRef path_site = EdenPathCountTable(code, this, ctx.Location(), inst->GetName(), false);
        const auto src_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered, value_in_xmm);

        ColdEmits(code, ctx).emplace_back([=, this, &ctx] {
            code.L(*abort);
            EdenPathCountCall(code, this, path_site, false);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
    }
    code.L(*end);

    if (value_in_xmm) {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
    }
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryWrite(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    // a grouped access (headless/dynarmic/page-reuse.cmake), its group's page in args[0].
    if (!args[0].IsImmediate()) {
        const bool vector = (bitsize == 32 || bitsize == 64) && args[3].GetImmediateAccType() == IR::AccType::VEC;
        const Xbyak::Reg64 host = ctx.reg_alloc.UseGpr(code, args[0]);
        const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
        const int value_idx = bitsize == 128 || vector ? ctx.reg_alloc.UseXmm(code, args[2]).getIdx() : ctx.reg_alloc.UseGpr(code, args[2]).getIdx();
        const Xbyak::Reg64 page = ctx.reg_alloc.ScratchGpr(code);
        const auto wrapped_fn = write_fallbacks[std::make_tuple(false, bitsize, vaddr.getIdx(), vector ? page.getIdx() : value_idx)];
        const bool detect = (conf.detect_misaligned_access_via_page_table & bitsize) != 0;
        const size_t valid_page_index_bits = EdenReuseAddressBits(conf) - page_table_const_bits;
        SharedLabel slow = ctx.GenSharedLabel(), abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
        const auto write = [this, vector, value_idx](const Xbyak::RegExp& address) {
            if constexpr (bitsize == 32 || bitsize == 64) {
                if (vector) {
                    if constexpr (bitsize == 32) code.movd(code.dword[address], Xbyak::Xmm{value_idx});
                    else code.movq(code.qword[address], Xbyak::Xmm{value_idx});
                    return;
                }
            }
            EmitWriteMemoryMov<bitsize>(code, address, value_idx, false);
        };
        const EdenPathSiteRef path_site = EdenPathCountTable(code, this, ctx.Location(), inst->GetName(), true);
        code.test(host, host);
        code.jz(*slow, code.T_NEAR);
        write(host + vaddr);
        ctx.deferred_emits.emplace_back([=, this] {
            code.L(*slow);
            EdenReuseSlowLookup(code, bitsize, detect, valid_page_index_bits, *abort, vaddr, page);
            write(page + vaddr);
            code.jmp(*end, code.T_NEAR);
            code.L(*abort);
            EdenPathCountCall(code, this, path_site, true);
            if constexpr (bitsize == 32 || bitsize == 64) {
                if (vector) {
                    if constexpr (bitsize == 32) code.movd(page.cvt32(), Xbyak::Xmm{value_idx});
                    else code.movq(page, Xbyak::Xmm{value_idx});
                }
            }
            code.call(wrapped_fn);
            code.jmp(*end, code.T_NEAR);
        });
        code.L(*end);
        return;
    }
    // (EglantinePS5) An access planned with its block: args[1] is the base (A64 fold_window_offsets, share_window_checks).
    int window_slot = -1;
    std::optional<s32> window_disp;
#ifdef EDEN_FASTMEM_A64_UNIT
    if (const auto window = TakeWindowAccess(inst)) {
        window_disp = window->disp;
        window_slot = window->slot;
    }
#endif
    const auto fastmem_marker = window_disp ? std::optional<DoNotFastmemMarker>{std::make_tuple(ctx.Location(), inst->GetName())} : ShouldFastmem(ctx, inst);
    std::optional<s32> disp = window_disp ? window_disp : args[1].IsImmediate() ? std::nullopt : code.FoldedAddressDisp(args[1].GetInst());

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
            ctx.reg_alloc.Use(code, args[2], HostLoc::XMM1);
            ctx.reg_alloc.EndOfAllocScope();
            ctx.reg_alloc.HostCall(code, nullptr);
            code.CallFunction(memory_write_128);
        } else {
            // { this, vaddr, value, size }
            ctx.reg_alloc.HostCall(code, nullptr, {}, args[1], args[2]);
            if (disp) {
                code.lea(code.ABI_PARAM2, code.ptr[code.ABI_PARAM2 + FoldedDisp(*disp)]);
            }
            code.mov(code.ABI_PARAM4.cvt32(), bitsize / CHAR_BIT);
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
        }
        if (ordered) code.mfence();
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
#else // PS5
    if constexpr (checked_fastmem && (bitsize == 32 || bitsize == 64)) {
        if (fastmem_marker && args[3].GetImmediateAccType() == IR::AccType::VEC) {
            const auto vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
            const auto temporary = ctx.reg_alloc.ScratchGpr(code);
            const auto vector = ctx.reg_alloc.UseXmm(code, args[2]);
            const auto wrapped_fn = write_fallbacks[std::make_tuple(false, bitsize, vaddr.getIdx(), temporary.getIdx())];
            SharedLabel blocked = ctx.GenSharedLabel(), abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
            EmitCheckedFastmemTest(code, vaddr, temporary, checked_write_blocked, *blocked);
            const auto location = code.getCurr();
            if constexpr (bitsize == 32) code.movd(code.dword[r13 + vaddr], vector);
            else code.movq(code.qword[r13 + vaddr], vector);
            ctx.deferred_emits.emplace_back([=, this, &ctx] {
                code.L(*blocked);
                const auto pointer = EmitCheckedFallbackLookup(code, ctx, bitsize, *abort, vaddr, temporary);
                if constexpr (bitsize == 32) code.movd(code.dword[pointer], vector);
                else code.movq(code.qword[pointer], vector);
                code.jmp(*end, code.T_NEAR);
                // A faulting direct store enters here: the fallback takes its value in temporary.
                const auto fault_entry = code.getCurr();
                if constexpr (bitsize == 32) code.movd(temporary.cvt32(), vector);
                else code.movq(temporary, vector);
                code.jmp(reinterpret_cast<const void*>(wrapped_fn), code.T_NEAR);
                code.L(*abort);
                if constexpr (bitsize == 32) code.movd(temporary.cvt32(), vector);
                else code.movq(temporary, vector);
                code.call(wrapped_fn);
                AddFastmemPatch(location, code.getCurr(), std::bit_cast<void (*)()>(fault_entry), *fastmem_marker, conf.recompile_on_fastmem_failure);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
            });
            code.L(*end);
            return;
        }
    }
#endif // PS5
    if constexpr (bitsize == 32 || bitsize == 64) {
        if (!fastmem_marker && args[3].GetImmediateAccType() == IR::AccType::VEC) {
            const auto vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
            const auto temporary = ctx.reg_alloc.ScratchGpr(code);
            const auto vector = ctx.reg_alloc.UseXmm(code, args[2]);
            const auto wrapped_fn = write_fallbacks[std::make_tuple(false, bitsize, vaddr.getIdx(), temporary.getIdx())];
            SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
            const EdenPathSiteRef path_site = EdenPathCountTable(code, this, ctx.Location(), inst->GetName(), true);
            const auto pointer = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
            if constexpr (bitsize == 32) code.movd(code.dword[pointer], vector);
            else code.movq(code.qword[pointer], vector);
            ColdEmits(code, ctx).emplace_back([=, this, &ctx] {
                code.L(*abort);
                EdenPathCountCall(code, this, path_site, true);
                if constexpr (bitsize == 32) code.movd(temporary.cvt32(), vector);
                else code.movq(temporary, vector);
                code.call(wrapped_fn);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
            });
            code.L(*end);

            return;
        }
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    // (fp_memory_in_xmm) A scalar that is in an XMM register is stored from there.
    const bool value_in_xmm = bitsize == 128 || (bitsize >= 32 && code.fp_memory_in_xmm && !ordered && args[2].IsInXmm(ctx.reg_alloc));
    const int value_idx = value_in_xmm
                            ? ctx.reg_alloc.UseXmm(code, args[2]).getIdx()
                            : (ordered ? ctx.reg_alloc.UseScratchGpr(code, args[2]).getIdx() : ctx.reg_alloc.UseGpr(code, args[2]).getIdx());
    // The fault path below adjusts vaddr in place, which needs it apart from the value.
    ASSERT(window_slot < 0 || value_in_xmm || value_idx != vaddr.getIdx());
    if (disp && (!fastmem_marker || (!value_in_xmm && value_idx == vaddr.getIdx()))) {
        const Xbyak::Reg64 real_vaddr = ctx.reg_alloc.ScratchGpr(code);
        code.lea(real_vaddr, code.ptr[vaddr + FoldedDisp(*disp)]);
        vaddr = real_vaddr;
        disp.reset();
    }

    const auto wrapped_fn = write_fallbacks[std::make_tuple(ordered, bitsize != 128 && value_in_xmm ? FallbackXmmBits(bitsize) : bitsize, vaddr.getIdx(), value_idx)];

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();

    if (fastmem_marker) {
        // Use fastmem
        EdenPathCountFast(code, this, true);
#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
#else // PS5
        if constexpr (checked_fastmem) {
            const Xbyak::Reg64 index = ctx.reg_alloc.ScratchGpr(code);
            SharedLabel blocked = ctx.GenSharedLabel();
            EmitCheckedFastmemTest(code, vaddr, index, checked_write_blocked, *blocked);
            const auto location = EmitWriteMemoryMov<bitsize>(code, r13 + vaddr, value_idx, ordered);
            ctx.deferred_emits.emplace_back([=, this, &ctx] {
                code.L(*blocked);
                const auto fallback_ptr = EmitCheckedFallbackLookup(code, ctx, bitsize, *abort, vaddr, index);
                EmitWriteMemoryMov<bitsize>(code, fallback_ptr, value_idx, ordered);
                code.jmp(*end, code.T_NEAR);
                code.L(*abort);
                code.call(wrapped_fn);
                AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_fastmem_failure);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
            });
        } else {
#endif // PS5
        if (window_slot >= 0) {
            // Checked with its base (EdenWindowBase): vaddr is the base, or r14 for one past the window.
            const auto location = EmitWriteMemoryMov<bitsize>(code, r13 + vaddr + FoldedDisp(*disp), value_idx, ordered, value_in_xmm);
            ColdEmits(code, ctx).emplace_back([=, this, &ctx] {
                const size_t slot = EdenWindowSlotOffset(window_slot);
                Xbyak::Label inside, inside_again;
                // The fallback comes back here: vaddr is the base again, or what stands for it.
                const auto resume = code.getCurr();
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(-*disp)]);
                code.cmp(vaddr, r14);
                code.jb(inside_again);
                code.mov(vaddr, r14);
                code.L(inside_again);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
                // A fault enters here, with the return to `resume` on the stack.
                const auto stub = code.getCurr<void (*)()>();
                code.cmp(vaddr, r14);
                code.jb(inside);
                code.mov(vaddr, code.qword[code.ABI_JIT_PTR + slot]);
                code.L(inside);
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(*disp)]);
                code.jmp(reinterpret_cast<const void*>(wrapped_fn), code.T_NEAR);
                AddFastmemPatch(location, resume, stub, *fastmem_marker, conf.recompile_on_fastmem_failure);
            });
        } else {
        bool require_abort_handling = false;
        auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);
        if (disp) {
            dest_ptr = dest_ptr + FoldedDisp(*disp);
        }

        const auto location = EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered, value_in_xmm);

        ColdEmits(code, ctx).emplace_back([=, this, &ctx] {
            if (disp) {
                // A fault enters `stub`, which adds disp to vaddr and tail-calls the fallback; the
                // fallback returns to `resume`, which takes disp off again.
                code.L(*abort);
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(*disp)]);
                code.call(wrapped_fn);
                const auto resume = code.getCurr();
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(-*disp)]);
                EmitCheckMemoryAbort(ctx, inst, end);
                code.jmp(*end, code.T_NEAR);
                const auto stub = code.getCurr<void (*)()>();
                code.lea(vaddr, code.ptr[vaddr + FoldedDisp(*disp)]);
                code.jmp(reinterpret_cast<const void*>(wrapped_fn), code.T_NEAR);
                AddFastmemPatch(location, resume, stub, *fastmem_marker, conf.recompile_on_fastmem_failure);
                return;
            }
            code.L(*abort);
            code.call(wrapped_fn);

            AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_fastmem_failure);

            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
        }
#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
#else // PS5
        }
#endif // PS5
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const EdenPathSiteRef path_site = EdenPathCountTable(code, this, ctx.Location(), inst->GetName(), true);
        const auto dest_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered, value_in_xmm);

        ColdEmits(code, ctx).emplace_back([=, this, &ctx] {
            code.L(*abort);
            EdenPathCountCall(code, this, path_site, true);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
    }
    code.L(*end);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        ctx.reg_alloc.HostCall(code, inst, {}, args[1]);

        code.mov(code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)], u8(1));
        EDEN_CONF_ARG();
        if (ordered) {
            code.mfence();
        }
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr) -> T {
            return conf.global_monitor->ReadAndMark<T>(conf.processor_id, vaddr, [&]() -> T {
                return (conf.callbacks->*callback)(vaddr, bitsize / CHAR_BIT);
            });
        });
        code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
    } else {
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
        ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(code, nullptr);

        code.mov(code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)], u8(1));
        EDEN_CONF_ARG();
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& ret) {
            ret = conf.global_monitor->ReadAndMark<Vector>(conf.processor_id, vaddr, [&]() -> Vector {
                return (conf.callbacks->*callback)(vaddr);
            });
        });
        code.movups(result, xword[rsp + ABI_SHADOW_SPACE]);
        ctx.reg_alloc.ReleaseStackSpace(code, 16 + ABI_SHADOW_SPACE);

        ctx.reg_alloc.DefineValue(code, inst, result);
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
        ctx.reg_alloc.Use(code, args[2], HostLoc::XMM1);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(code, inst);
    } else {
        ctx.reg_alloc.HostCall(code, inst, {}, args[1], args[2]);
    }

    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    Xbyak::Label end;
    code.mov(code.ABI_RETURN, u32(1));
    code.movzx(tmp.cvt32(), code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)]);
    code.test(tmp.cvt8(), tmp.cvt8());
    code.je(end);
    code.xor_(tmp.cvt32(), tmp.cvt32());
    code.xchg(tmp.cvt8(), code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)]);
    EDEN_CONF_ARG();
    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr, T value) -> u32 {
            return conf.global_monitor->DoExclusiveOperation<T>(conf.processor_id, vaddr, [&](T expected) -> bool {
                return (conf.callbacks->*callback)(vaddr, value, expected);
            }) ? 0 : 1;
        });
        if (ordered) {
            code.mfence();
        }
    } else {
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        code.movaps(xword[code.ABI_PARAM3], xmm1);
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& value) -> u32 {
            return conf.global_monitor->DoExclusiveOperation<Vector>(conf.processor_id, vaddr, [&](Vector expected) -> bool {
                return (conf.callbacks->*callback)(vaddr, value, expected);
            }) ? 0 : 1;
        });
        if (ordered) {
            code.mfence();
        }
        ctx.reg_alloc.ReleaseStackSpace(code, 16 + ABI_SHADOW_SPACE);
    }
    code.L(end);

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && (conf.fastmem_pointer || conf.page_table));
    if (!conf.page_table && !exception_handler.SupportsFastmem()) {
        EmitExclusiveReadMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    if constexpr (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr(code);

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    EmitExclusiveLock(code, conf, tmp, tmp2.cvt32());

    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)], u8(1));
    EDEN_EXCLUSIVE_ADDRESS(tmp);
    code.mov(qword[tmp], vaddr);

#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
    const auto fastmem_marker = ShouldFastmem(ctx, inst);
#else // PS5
    const auto fastmem_marker = checked_fastmem ? decltype(ShouldFastmem(ctx, inst)){} : ShouldFastmem(ctx, inst);
#endif // PS5
    if (fastmem_marker || conf.page_table) {
        SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
        bool require_abort_handling = !fastmem_marker;

        const auto src_ptr = fastmem_marker ? EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling) : EmitExclusiveVAddrLookup(code, ctx, bitsize, *abort, vaddr, tmp2, tmp);

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        if (fastmem_marker) {
            AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker,
                            conf.recompile_on_exclusive_fastmem_failure);
        }

        code.L(*end);

        if (require_abort_handling) {
            ColdEmits(code, ctx).emplace_back([=, this] {
                code.L(*abort);
                code.call(wrapped_fn);
                code.jmp(*end, code.T_NEAR);
            });
        }
    } else {
        code.call(wrapped_fn);
    }

    EDEN_EXCLUSIVE_VALUE(tmp);
    EmitWriteMemoryMov<bitsize>(code, tmp, value_idx, false);

    EmitExclusiveUnlock(code, conf, tmp, tmp2.cvt32());

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && (conf.fastmem_pointer || conf.page_table));
    if (!conf.page_table && !exception_handler.SupportsFastmem()) {
        EmitExclusiveWriteMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    const auto value = [&] {
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
            return ctx.reg_alloc.UseXmm(code, args[2]);
        } else {
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
            return ctx.reg_alloc.UseGpr(code, args[2]);
        }
    }();
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg32 status = ctx.reg_alloc.ScratchGpr(code).cvt32();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr(code);

    const auto wrapped_fn = exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value.getIdx())];

    EmitExclusiveLock(code, conf, tmp, tmp2.cvt32());

    SharedLabel end = ctx.GenSharedLabel();

    code.mov(status, u32(1));
    code.movzx(tmp.cvt32(), code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)]);
    code.test(tmp.cvt8(), tmp.cvt8());
    code.je(*end, code.T_NEAR);
    EDEN_EXCLUSIVE_ADDRESS(tmp);
    code.cmp(qword[tmp], vaddr);
    code.jne(*end, code.T_NEAR);

    EmitExclusiveTestAndClear(code, conf, vaddr, tmp, rax);

    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)], u8(0));
    EDEN_EXCLUSIVE_VALUE(tmp);

    if constexpr (bitsize == 128) {
        code.mov(rax, qword[tmp + 0]);
        code.mov(rdx, qword[tmp + 8]);
        if (code.HasHostFeature(HostFeature::SSE41)) {
            code.movq(rbx, value);
            code.pextrq(rcx, value, 1);
        } else {
            code.movaps(xmm0, value);
            code.movq(rbx, xmm0);
            code.punpckhqdq(xmm0, xmm0);
            code.movq(rcx, xmm0);
        }
    } else {
        EmitReadMemoryMov<bitsize>(code, rax.getIdx(), tmp, false);
    }

#if !defined(EDEN_A32_FASTMEM) // PS5 without the A32 fastmem window
    const auto fastmem_marker = ShouldFastmem(ctx, inst);
#else // PS5
    const auto fastmem_marker = checked_fastmem ? decltype(ShouldFastmem(ctx, inst)){} : ShouldFastmem(ctx, inst);
#endif // PS5
    if (fastmem_marker || conf.page_table) {
        SharedLabel abort = ctx.GenSharedLabel();
        bool require_abort_handling = !fastmem_marker;

        const auto dest_ptr = fastmem_marker ? EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, tmp) : EmitExclusiveVAddrLookup(code, ctx, bitsize, *abort, vaddr, tmp2, tmp);

        const auto location = code.getCurr();

        switch (bitsize) {
        case 8:
            code.lock();
            code.cmpxchg(code.byte[dest_ptr], value.cvt8());
            break;
        case 16:
            code.lock();
            code.cmpxchg(word[dest_ptr], value.cvt16());
            break;
        case 32:
            code.lock();
            code.cmpxchg(dword[dest_ptr], value.cvt32());
            break;
        case 64:
            code.lock();
            code.cmpxchg(qword[dest_ptr], value.cvt64());
            break;
        case 128:
            code.lock();
            code.cmpxchg16b(ptr[dest_ptr]);
            break;
        default:
            UNREACHABLE();
        }

        code.setnz(status.cvt8());
        ColdEmits(code, ctx).emplace_back([=, this] {
            code.L(*abort);
            code.call(wrapped_fn);

            if (fastmem_marker) AddFastmemPatch(location, code.getCurr(), wrapped_fn, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);

            code.xor_(status.cvt32(), status.cvt32()); //dep-break
            code.test(code.al, code.al);
            code.setz(status.cvt8());
            code.jmp(*end, code.T_NEAR);
        });
    } else {
        code.call(wrapped_fn);
        code.xor_(status.cvt32(), status.cvt32()); //dep-break
        code.test(code.al, code.al);
        code.setz(status.cvt8());
    }

    code.L(*end);
    EmitExclusiveUnlock(code, conf, tmp, eax);
    ctx.reg_alloc.DefineValue(code, inst, status);
    EmitCheckMemoryAbort(ctx, inst);
}

#undef AxxEmitX64
#undef AxxEmitContext
#undef AxxJitState
#undef AxxUserConfig
