// tex_pick.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// What a new BC image will be: BC1, BC3, BC4, BC5 or BC7 for an ASTC texture, and at full size or one or two levels smaller.
// Owns: the scans of ASTC storage for alpha and grey and their answers (g_ascan); the staging copy made with the scan (g_apre) and
//   the ones a draw's textures make together (g_apg); how short memory is (pool_free_est, vka_pool_short, _critical, _rise, _low);
//   the textures made smaller (g_psk, g_rsk); the hitch report's "new textures" line (vka_tex_burst_line).
// Lock: g_tmu, except g_ascan (g_ascmu, so vk-texwarm can scan ahead) and the pressure functions, which any thread may ask.
// Threads: the replay thread and the recording workers; vk-texwarm and the upload helpers through ascan_run.
// Entry points: astc_bc1, shrink_base, vka_pool_short, vka_pool_critical, vka_pool_rise, vka_tex_astc_copy, vka_tex_burst_line.
// Take care: two ASTC textures copied into each other need the same block size, so a copy can settle the choice (g_acopy).

// ---------- BC1 for opaque ASTC (Lichii) ----------
// An ASTC texture decoded on the GPU whose storage holds data and only opaque blocks when its image is made gets a BC1 image instead of BC3: half the memory, as Lichii's
// texture cache decides it (ASTC::IsOpaque over a storage of at most 64 MiB, all of it mapped). Copies between images of one ASTC format need one BC block size on both sides
// (vkCmdCopyImage; a BC1 image beside a BC3 one was 'needs a draw' and skipped, 393d656f4e), so the block size is decided per copy group:
//   - a texture over storage that an ASTC image already has takes that image's format;
//   - storage seen in a texture copy between ASTC textures keeps the block size the copy settled on (g_acopy) when its image is made again;
//   - in a copy between a BC1 and a BC3 image, the side the GPU wrote (or a sparse array, the copy destination) keeps its format and the other side's image is made again
//     in it from its storage (astc_reformat); when neither can change, the copy is skipped (logged);
//   - sparse ASTC textures (a racing game's 8192x8192x68 arrays, filled only by texture copies: their storage holds no data) are BC1. Their copy sources follow them: every one seen in a racing game's race scans opaque (1858 copies, none with alpha); a source with alpha
//     made BC1 for such a copy loses its alpha (counted, logged).
// Open: a CPU write that brings alpha into a BC1 texture's storage loses it (the format is decided once, as in the texture cache). EDEN_NX2_ASTC_BC1=0: no opaque scan, so BC3 except sparse arrays and their copy groups
typedef struct { uintptr_t a; uint8_t k; } acopy_ent;   // (k: the target, AK_*)
static acopy_ent *g_acopy; static size_t g_acopycap, g_acopyn;   // storage of ASTC textures seen in a texture copy, and the target it settled on (open addressing; under g_tmu)
static uint64_t g_bc3_why[10];   // (EglantinePS5: astc_bc1's reasons for BC3)
static uint64_t g_bc1_n[6];   // ASTC images made BC1; kept BC3: alpha or unscanned; by their copy group; made again for a copy; sparse made BC1; sources with alpha made BC1
static acopy_ent *acopy_get(uintptr_t a) {
    if (!g_acopycap || !a) return NULL;
    for (size_t i = (size_t)((a >> 8) * 0x9E3779B97F4A7C15ull >> 20) & (g_acopycap - 1);; i = (i + 1) & (g_acopycap - 1)) { if (g_acopy[i].a == a) return &g_acopy[i]; if (!g_acopy[i].a) return NULL; }
}
static void acopy_set(uintptr_t a, uint8_t k) {
    acopy_ent *e = acopy_get(a);
    if (!a || e) { if (e) e->k = k; return; }
    if ((g_acopyn + 1) * 2 > g_acopycap) {
        acopy_ent *o = g_acopy; size_t oc = g_acopycap; g_acopycap = oc ? oc * 2 : 1024; g_acopy = calloc(g_acopycap, sizeof *g_acopy); g_acopyn = 0;
        if (!g_acopy) { g_acopy = o; g_acopycap = oc; return; }
        for (size_t i = 0; i < oc; i++) if (o[i].a) acopy_set(o[i].a, o[i].k);
        free(o);
    }
    for (size_t i = (size_t)((a >> 8) * 0x9E3779B97F4A7C15ull >> 20) & (g_acopycap - 1);; i = (i + 1) & (g_acopycap - 1)) if (!g_acopy[i].a) { g_acopy[i].a = a; g_acopy[i].k = k; g_acopyn++; return; }
}
// EglantinePS5: textures one level smaller under memory pressure (DM_VK_SHRINK=1, default on). A racing game's race needs ~6.1 GB of images, sparse tiles and
// pools for its ASTC art made BC1/BC3 (2-4x the ASTC bytes); with the game's memory that leaves the PS5 kernel short, allocations then wait for the memory service
// (40-950 ms) or fail, and the frame time doubles. While the device heap is at DM_VK_SHRINK_HEAP_PCT (97) % of its budget or more, or for 10 s after an image
// allocation failed or took over 50 ms, a new ASTC texture with mip levels of at least DM_VK_SHRINK_MIN_KB (512) KiB of storage is made from its level 1: a quarter
// of the memory, its finest level left out (views, uploads and copies already follow an image's base level, as for sparse textures). Made once: it stays so.
static _Atomic int g_shrink_on; static _Atomic uint64_t g_shrink_until; static uint64_t g_shrunk, g_shrunk_bytes;
void vka_tex_mem_pressure(void) { atomic_store(&g_shrink_until, now_ns() + 10000000000ull); }
// EglantinePS5: memory is tight (vka.h vka_mem_tight): the host's use at DM_VK_BUDGET_TIGHT_PCT (100) % of its budget or more at vka_tex_budget's last look, or an image
// allocation failed or took over 50 ms within 10 s. Read by vka_dev.c's scratch (DM_VK_SCRATCH_WAIT_MS) and the budget's tight mark (DM_VK_BUDGET_TIGHT_IDLE)
static _Atomic int g_tight_use; static uint64_t g_tight_bytes;   // (g_tight_bytes: images let go of by the tight mark's idle time only, under g_tmu)
int vka_mem_tight(void) { return atomic_load_explicit(&g_tight_use, memory_order_relaxed) || now_ns() < atomic_load_explicit(&g_shrink_until, memory_order_relaxed); }
static void shrink_update(void) {   // (vka_tex_budget, about every 16 frames)
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_SHRINK", 1) != 0;
    if (!on) { g_shrink_on = 0; return; }
    uint64_t u = 0, b = 0; int vka_device_heap(uint64_t *, uint64_t *);
    int full = vka_device_heap(&u, &b) && b && u * 100 >= b * (uint64_t)VKA_ENV("DM_VK_SHRINK_HEAP_PCT", 97);
    int was = g_shrink_on, now = full || now_ns() < atomic_load(&g_shrink_until);
    if (now != was) { g_shrink_on = now; static int nl; if (nl++ < 40) VLOG("textures one level smaller: %s (device heap %.0f of %.0f MiB; %llu made so, %.0f MiB of storage)", now ? "on" : "off",
                                                                     u / 1048576.0, b / 1048576.0, (unsigned long long)g_shrunk, g_shrunk_bytes / 1048576.0); }
}
// EglantinePS5 (DM_VK_SHRINK_POOL_MIB, live, default 3584; 0: off. PS5): textures made smaller by what the pool has free now, at each new image, not only by
// shrink_update's device heap mark once a frame or so. An adventure game's first frame in the forest village (run 3 frame 11024: one frame of 3.5 s) made 3,656 images
// (driver memory 582 -> 4,205 MiB, images 3,304 MiB, upload staging 426 MiB) while the game's memory grew 4,277 -> 5,076 MiB: the pool went from 4,030 MiB free to
// 11 and the system killed the process at 201.7 s, before vka_tex_budget looked again (the heap mark turned on at 203.9 s in run 2, which survived with 1-11 MiB).
// A new ASTC texture shrink_would takes (levels of DM_VK_SHRINK_MIN_KB and up) is made from level 1 while the pool has less than DM_VK_SHRINK_POOL_MIB free, and
// from level 2 (a sixteenth) while it has less than DM_VK_SHRINK2_POOL_MIB (default 512; 0: never two) and the texture has three levels or more and
// DM_VK_SHRINK2_MIN_KB (0: never) KiB of storage or more; an opaque one takes BC1 then (astc_bc1), as while the heap is tight. It stays so for the run, as the heap mark's
// do. 3584 catches the area load before its big arrays (serials 4003/4004, 439 MiB, made at 198.6 s with ~3.4 GiB free) and not the title and cutscenes before it
// (4,006 MiB free in run 4 at 194 s); in the forest village's play the pool stays at 0-800 MiB free (heap mark on anyway), so two levels apply to its big new
// textures then: a quality cost, against the seconds-long stalls and the kill. What the pool has free: the frontend's look (vka_mem_budget on PS5: the device budget plus EDEN_NVN_BUDGET_SPARE_MIB less the use, at most ~0.2 s old),
// less what images and scratch took since that look changed: a burst moves faster than the look. DM_VK_SHRINK=0 turns this off too
static _Atomic uint64_t g_pool_at_ns, g_pool_use = ~0ull, g_pool_base; static _Atomic int64_t g_pool_free = -1; static _Atomic int g_pool_lv;
static uint64_t g_pshrunk[3], g_pshrunk_bytes[3];   // (under g_tmu) textures made smaller by the pool's mark (not the heap's), by levels left out: [1] one, [2] two
static int64_t pool_free_est(void) {   // bytes, -1 = not known (any thread)
#if defined(__PROSPERO__)
    const uint64_t t = now_ns(), mine = g_img_bytes + vka_scratch_bytes(NULL);   // (g_img_bytes read without g_tmu: an estimate's input)
    if (t - atomic_load_explicit(&g_pool_at_ns, memory_order_relaxed) >= 4000000ull) {   // (a look every 4 ms at most: two atomic loads in the frontend)
        atomic_store_explicit(&g_pool_at_ns, t, memory_order_relaxed);
        uint64_t u = 0, b = 0;
        if (!vka_mem_budget(&u, &b) || !b) { atomic_store(&g_pool_free, -1); return -1; }
        static int64_t spare = -1; if (spare < 0) { const char *e = getenv("EDEN_NVN_BUDGET_SPARE_MIB"); spare = (int64_t)(e && *e ? strtoull(e, NULL, 10) : 1536) << 20; }
        // (a new look: what the replay took since counts from here. A use of 0 says only that the pool has the whole device budget or more free: counted from each look)
        if (u != atomic_load(&g_pool_use) || !u) { atomic_store(&g_pool_use, u); atomic_store(&g_pool_base, mine); }
        atomic_store(&g_pool_free, (int64_t)b + spare - (int64_t)u);
    }
    const int64_t f = atomic_load(&g_pool_free); if (f < 0) return -1;
    const uint64_t base = atomic_load(&g_pool_base);
    // (EglantinePS5: never under 0, which reads "not known": in oot-soak60 the estimate went to -2 .. -130 MiB at 410.9 s and each time the floor was
    //  logged "above the floor again", with the pool empty: the floor's and the target's measures were off for the last 8 s of the run)
    const int64_t r = f - (mine > base ? (int64_t)(mine - base) : 0);
    return r < 0 ? 0 : r;
#else
    return -1;
#endif
}
static int pool_shrink_level(void) {   // 0, or the levels a new ASTC texture leaves out for the pool (1 or 2)
    const int64_t m1 = (int64_t)VKA_ENV("DM_VK_SHRINK_POOL_MIB", 3584) << 20; if (m1 <= 0) return 0;
    const int64_t f = pool_free_est(); if (f < 0) return 0;
    const int64_t m2 = (int64_t)VKA_ENV("DM_VK_SHRINK2_POOL_MIB", 0) << 20;
    if (t_la) { const int64_t g = f - (256ll << 20); return m2 > 0 && g < m2 ? 2 : g < m1 ? 1 : 0; }   // (DM_VK_TEX_POOL_AHEAD: as in the burst, where the scene's targets are made first; the mark's state stays)
    const int lv = m2 > 0 && f < m2 ? 2 : f < m1 ? 1 : 0, was = atomic_exchange(&g_pool_lv, lv);
    if (lv != was) { static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 48)
        VLOG("pool mark: %.0f MiB free (estimate): new ASTC textures %s (DM_VK_SHRINK_POOL_MIB %.0f, DM_VK_SHRINK2_POOL_MIB %.0f; made smaller for the pool so far: %llu one level, %llu two, %.0f MiB of storage); upload staging %s",
             f / 1048576.0, lv == 2 ? "two levels smaller" : lv ? "one level smaller" : "as the heap mark says", m1 / 1048576.0, m2 / 1048576.0, (unsigned long long)g_pshrunk[1], (unsigned long long)g_pshrunk[2],
             (g_pshrunk_bytes[1] + g_pshrunk_bytes[2]) / 1048576.0, lv ? "capped (DM_VK_UPLOAD_INFLIGHT_TIGHT_MB)" : "as before"); }
    return lv;
}
int vka_pool_short(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_SHRINK", 1) != 0; return on ? pool_shrink_level() : 0; }   // (vka.h: vka_dev.c's upload staging)
// EglantinePS5 (DM_VK_POOL_CRITICAL_MIB, live, default 256; 0: off. PS5): the hard floor. An adventure game (run C3) sat at 2-12 MiB in the pool's largest block and
// ~334 MiB in pieces from 368 s, then the game's memory took 147 MiB more and the system killed the process at 376.2 s. While the pool has less than this free (the
// same estimate as the pool mark): new big ASTC textures are made two levels smaller (DM_VK_SHRINK2_MIN_KB and up, whatever DM_VK_SHRINK2_POOL_MIB says), stale render
// targets go after BUDGET_IDLE ticks and are looked for four times as often (rt_stale_idle), the mesh emulation's buffers come down within an eighth of their window
// (vka_draw.c DM_VK_MESH_EMU_DECAY), idle scratch blocks go at once (DM_VK_SCRATCH_IDLE_CRIT_MB, 0) and no spare one is made ahead (vka_dev.c). Nothing the game
// still draws or samples goes for it. A "pool floor" line at each crossing; counts in the 10 s "pool:" line
static _Atomic int g_crit_was; static _Atomic uint64_t g_crit_n, g_crit_ns, g_crit_at;
int64_t vka_pool_free(void) { return pool_free_est(); }
int vka_pool_critical(void) {
    const int64_t m = (int64_t)VKA_ENV("DM_VK_POOL_CRITICAL_MIB", 256) << 20; if (m <= 0) return 0;
    const int64_t f = pool_free_est(); const int c = f >= 0 && f < m;
    const int was = atomic_exchange(&g_crit_was, c);
    if (c != was) {
        const uint64_t t = now_ns();
        if (c) { atomic_fetch_add(&g_crit_n, 1); atomic_store(&g_crit_at, t); } else { const uint64_t a = atomic_load(&g_crit_at); if (a && t > a) atomic_fetch_add(&g_crit_ns, t - a); }
        static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 64)
            VLOG("pool floor: %.0f MiB free (estimate): %s (DM_VK_POOL_CRITICAL_MIB %.0f; %llu times so far, %.1f s in all)", f / 1048576.0,
                 c ? "critical: big new ASTC textures two levels smaller, stale targets sooner, mesh buffers and staging held down" : "above the floor again",
                 m / 1048576.0, (unsigned long long)atomic_load(&g_crit_n), atomic_load(&g_crit_ns) / 1e9);
    }
    return c;
}
// EglantinePS5 (DM_VK_POOL_TARGET_MIB, live, default 768; 0: off. PS5): the steady state's mark, above the floor. Between the pool's mark for new textures
// (DM_VK_SHRINK_POOL_MIB, 3584) and the floor (256) nothing acted: an adventure game (library-20261221) played from 320 to 402 s with 380-560 MiB free and the
// floor crossed for 16 s of the run in all, then one area change took 600 MiB within 10 s (new targets, 258 MiB more of zero-shared ones) and the pool was
// empty at 412 s, the process ended at 419 s. While the pool has less than this free (the same estimate as the floor's), what costs neither a picture nor an
// upload goes early: stale render targets after DM_VK_RT_STALE_OOM_IDLE ticks (1200, 4-10 s) instead of DM_VK_RT_STALE_IDLE (7200), looked for twice as often,
// so memory comes back to the target at the game's own pace and not only once the floor is crossed. Nothing the game still draws or samples goes for it, and
// no texture is made smaller for it (the floor's and the pool mark's own). Counted in the 10 s "pool:" line
// EglantinePS5 (DM_VK_POOL_RISE, live, default 0: off; headless/main.cpp sets 1 for an adventure game. PS5): what the pool has free falling fast, seen before it is under a mark. In run 371 (an adventure game's
// area change at 408-413 s) the pool went from 1,076 to 350 MiB in 5 s, taken by images (+400), the game's memory (+246) and the heap (+112) together, and the floor
// was noticed 0.5 s before the end. Only for the game it is for: a racing game plays at 570-760 MiB free and keeps its rules (its spare block among them). The estimate is sampled every 100 ms and kept for 1 s; while it is under DM_VK_POOL_RISE_MIB (1536) and, at the pace of the last
// second, would be under twice the floor (DM_VK_POOL_CRITICAL_MIB) within DM_VK_POOL_RISE_MS (2000), the relief that costs neither a picture nor an upload
// begins, and lasts 3 s from the last such look: the target's rules (vka_pool_low), the mesh emulation's per-draw buffers at the size of one draw and its idle blocks
// given back after 64 submissions (vka_draw.c). 2: the pool is under its floor as well: no spare image block is made ahead, and a new one is allocated only after
// the images let go of are out of the old ones (vka_imgmem.c, DM_VK_POOL_WAIT_MS). 0: neither. That run's figures give 1 at 408.7 s. A "pool rise" line at each beginning
int vka_pool_rise(void) {
    enum { RN = 10 };
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static int64_t ring[RN]; static uint64_t rat[RN]; static unsigned ri;   // (under mu)
    static _Atomic uint64_t next_ns, until_ns;
    if (!VKA_ENV("DM_VK_POOL_RISE", 0)) return 0;
    const int64_t f = pool_free_est(); if (f < 0) return 0;
    const uint64_t t = now_ns();
    if (t >= atomic_load_explicit(&next_ns, memory_order_relaxed) && !pthread_mutex_trylock(&mu)) {
        if (t >= atomic_load_explicit(&next_ns, memory_order_relaxed)) {
            atomic_store_explicit(&next_ns, t + 100000000ull, memory_order_relaxed);
            int64_t top = f; uint64_t top_at = t;   // (the most free within the last second)
            for (int i = 0; i < RN; i++) if (rat[i] && t - rat[i] <= 1100000000ull && ring[i] > top) { top = ring[i]; top_at = rat[i]; }
            ring[ri % RN] = f; rat[ri++ % RN] = t;
            const int64_t drop = top - f, floor2 = (int64_t)VKA_ENV("DM_VK_POOL_CRITICAL_MIB", 256) << 21;
            // (its pace over the time it took, at least 0.5 s: one large allocation is not a pace)
            const double s = (double)(t - top_at) / 1e9, pace = (double)drop / (s < 0.5 ? 0.5 : s);
            if (drop >= (64ll << 20) && f < (int64_t)VKA_ENV("DM_VK_POOL_RISE_MIB", 1536) << 20 && (double)f - pace * VKA_ENVF("DM_VK_POOL_RISE_MS", 2000.0) / 1e3 < (double)floor2) {
                static uint64_t n; static int nl;
                if (t >= atomic_exchange(&until_ns, t + 3000000000ull)) { n++; if (nl++ < 64) { uint64_t all = 0; const uint64_t in = vka_imem_block_free(&all);
                    VLOG("pool rise %llu: %.0f MiB free (estimate), %.0f MiB less than %.1f s ago: relief for 3 s and longer while it lasts (DM_VK_POOL_RISE): images %.0f MiB, %.0f of %.0f MiB free in their blocks, %.0f MiB of images let go of and not yet back, mesh emulation %.0f MiB, scratch %.0f MiB",
                         (unsigned long long)n, f / 1048576.0, drop / 1048576.0, s, g_img_bytes / 1048576.0, in / 1048576.0, all / 1048576.0, atomic_load(&g_dying) / 1048576.0,
                         atomic_load_explicit(&vka_memu_bytes, memory_order_relaxed) / 1048576.0, vka_scratch_bytes(NULL) / 1048576.0); } }
            }
        }
        pthread_mutex_unlock(&mu);
    }
    if (f < (int64_t)VKA_ENV("DM_VK_POOL_CRITICAL_MIB", 256) << 20) return 2;
    return t < atomic_load_explicit(&until_ns, memory_order_relaxed);
}
uint64_t vka_tex_dying(void) { return atomic_load(&g_dying); }
static _Atomic int g_low_was; static _Atomic uint64_t g_low_n, g_low_ns, g_low_at;
int vka_pool_low(void) {
    const int64_t m = (int64_t)VKA_ENV("DM_VK_POOL_TARGET_MIB", 768) << 20; if (m <= 0) return 0;
    const int64_t f = pool_free_est(); const int c = (f >= 0 && f < m) || vka_pool_rise();   // (falling fast: the same rules sooner)
    if (c != atomic_exchange(&g_low_was, c)) {
        const uint64_t t = now_ns();
        if (c) { atomic_fetch_add(&g_low_n, 1); atomic_store(&g_low_at, t); } else { const uint64_t a = atomic_load(&g_low_at); if (a && t > a) atomic_fetch_add(&g_low_ns, t - a); }
    }
    return c;
}
// (EglantinePS5: the time under a mark with the stretch it is under now: the sums grow only when the mark is left again, and run 375's stood still for its last 400 s,
// all of them under the floor)
static double mark_s(_Atomic uint64_t *sum, _Atomic uint64_t *at, _Atomic int *in) {
    uint64_t v = atomic_load(sum); const uint64_t a = atomic_load(at), t = now_ns(); if (atomic_load(in) && a && t > a) v += t - a; return v / 1e9; }
static int shrink_now(void) {   // 1: textures one level smaller now (the heap mark, a slow or failed allocation within 10 s, or the pool's mark)
    return g_shrink_on || (VKA_ENV("DM_VK_SHRINK", 1) && (now_ns() < atomic_load_explicit(&g_shrink_until, memory_order_relaxed) || vka_pool_short()));
}
// EglantinePS5 (DM_VK_SHRINK_BURST_KB, live, default 0: off; a sports game: 256): while the pool has less than its reserve free (DM_VK_POOL_SHRINK_MIB), textures of
// at least that much storage are made one level smaller, not DM_VK_SHRINK_MIN_KB: 1,720 of the 1,829 that got no memory in run 376 were under 512 KiB
static uint64_t shrink_min(void) {
    const int64_t kb = (int64_t)VKA_ENV("DM_VK_SHRINK_MIN_KB", 512), b = (int64_t)VKA_ENV("DM_VK_SHRINK_BURST_KB", 0);
    if (b <= 0 || b >= kb) return (uint64_t)kb * 1024u;
    const int64_t m = (int64_t)VKA_ENV("DM_VK_POOL_SHRINK_MIB", 0) << 20, fr = m > 0 ? pool_free_est() : -1;
    return (uint64_t)(fr >= 0 && fr < m ? b : kb) * 1024u;
}
static int shrink_would(const tex_t *t, const vka_fmt *f) {   // (EglantinePS5) a new image of t made now would start at level 1 (shrink_base's test, nothing counted)
    return f->astc_bw && (t->d.target == NVN_TEXTURE_TARGET_2D || t->d.target == NVN_TEXTURE_TARGET_2D_ARRAY) && t->d.levels >= 2 && t->d.samples <= 1
        && t->L.size >= shrink_min() && t->d.width >= 64 && t->d.height >= 64 && shrink_now();
}
// EglantinePS5 (DM_VK_SHRINK_BC_POOL_MIB, live, default 1024; 0: never, as before. PS5): BC textures of the game's own too, while a shader reads the texture pool by index and the
// pool has less than that free. Such a shader makes an image for every registered texture and none may be evicted while it goes on (DM_VK_EVICT_POOL_GUARD): a sports game's
// 14,770 took the pool from ~4 GiB to nothing in one frame, 2 GiB of them BC, and it stayed empty until the game ended. The sizes are
// shrink_would's; only textures filled from their storage (mode, at the caller), never one the GPU draws
static int g_lazy_all;   // (under g_tmu) vka_tex_lazy_make runs: the shader that reads the pool is about to
static uint64_t g_bcshrunk, g_bcshrunk_bytes;
// EglantinePS5: why a BC texture is not made smaller (the "BC textures" line beside the "pool" line, every 10 s when something changed): at its creation (bc_shrink_why, each
// new BC image), and when the pool's looks go over the live images (psk_why, the last look). Run 384m ended with 1,844 MiB of BC images where the other
// runs had 1,200: under 256 made smaller at the load, 58 by the looks, and nothing said why
enum { BS_YES, BS_TARGET, BS_ONE_LEVEL, BS_SMALL, BS_FLAGS, BS_OFF, BS_NO_EST, BS_ROOM, BS_NOT_READ, BS_MODE, BS_N };
static const char *const g_bs_name[BS_N] = {"smaller", "target or samples", "one level", "too small", "linear or image", "switched off", "pool not known", "pool has room", "pool not read by index", "not filled from storage"};
static uint64_t g_bs_n[BS_N], g_bs_b[BS_N];   // (under g_tmu) new BC images by that, their storage's bytes
static int bc_shrink_why(const tex_t *t, const vka_fmt *f) {   // (f: BC)
    if (!(t->d.target == NVN_TEXTURE_TARGET_2D || t->d.target == NVN_TEXTURE_TARGET_2D_ARRAY) || t->d.samples > 1) return BS_TARGET;
    if (t->d.levels < 2) return BS_ONE_LEVEL;
    if (t->L.size < shrink_min() || t->d.width < 64 || t->d.height < 64) return BS_SMALL;
    if (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_IMAGE)) return BS_FLAGS;
    const int64_t m = (int64_t)VKA_ENV("DM_VK_SHRINK_BC_POOL_MIB", 1024) << 20;
    if (!VKA_ENV("DM_VK_SHRINK", 1) || m <= 0) return BS_OFF;
    const int64_t fr = pool_free_est();
    return fr < 0 ? BS_NO_EST : fr >= m ? BS_ROOM : g_lazy_all || pool_read_now() ? BS_YES : BS_NOT_READ;
}
static int bc_shrink_would(const tex_t *t, const vka_fmt *f) { return !f->astc_bw && compressed(f) && bc_shrink_why(t, f) == BS_YES; }
static void bs_count(const tex_t *t, int why) { g_bs_n[why]++; g_bs_b[why] += t->L.size; }
static uint32_t bc_shrink_base(const tex_t *t, const vka_fmt *f) {
    if (f->astc_bw || !compressed(f)) return 0;
    const int why = bc_shrink_why(t, f); bs_count(t, why);
    if (why != BS_YES) return 0;
    g_bcshrunk++; g_bcshrunk_bytes += t->L.size;
    if (!(g_bcshrunk & (g_bcshrunk - 1))) VLOG("BC textures one level smaller, the pool short and read by index (DM_VK_SHRINK_BC_POOL_MIB): %llu so far, %.0f MiB of storage (this one serial %llu %ux%u format %#x)",
                                                 (unsigned long long)g_bcshrunk, g_bcshrunk_bytes / 1048576.0, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format);
    return 1;
}
// Two levels smaller only where a game is known to bear it (DM_VK_SHRINK2_MIN_KB, live, default 0: never; headless/main.cpp sets 4096 for two games). A racing game's large
// ground textures hold what its shaders look up, not only a picture: from level 1 they are right, from level 2 the ground was black in patches and in wrong colours. It
// showed only once the pool was under its floor, after ~2 hours of play (soak545; from the first race with DM_VK_POOL_CRITICAL_MIB=8192, right again without the second level)
static int shrink_two(const tex_t *t) {
    const int64_t kb = (int64_t)VKA_ENV("DM_VK_SHRINK2_MIN_KB", 0);
    return kb > 0 && t->d.levels >= 3 && t->L.size >= (uint64_t)kb * 1024u && t->d.width >= 128 && t->d.height >= 128 && (vka_pool_short() >= 2 || vka_pool_critical());
}
static uint32_t shrink_base(const tex_t *t, const vka_fmt *f) {
    if (!shrink_would(t, f)) return 0;
    g_shrunk++; g_shrunk_bytes += t->L.size;
    const uint32_t b = shrink_two(t) ? 2 : 1;
    if (!g_shrink_on || b == 2) { g_pshrunk[b]++; g_pshrunk_bytes[b] += t->L.size; }   // (made smaller where the heap mark alone would not have)
    return b;
}
// EglantinePS5 (DM_VK_ASTC_SCAN_COPY_SHRINK, live, default 1; 0: as before): while textures are made one level smaller (g_shrink_on: the device heap at 97 %, which
// held through every burst after ~40-50 s of the cold 1P-4P runs bench-y*), the one-copy prestage (astc_pre_make, DM_VK_ASTC_SCAN_COPY) was off for every texture,
// though only one of at least DM_VK_SHRINK_MIN_KB (512 KiB, 64x64 and up, two levels or more) is shrunk: the 2P course load's and split screen's bursts (~580
// textures, ~165 KiB each) scanned ~300 textures' storage on the replay thread (11-17 ms) and copied it again for the decode (5-6 ms). Now only a texture
// shrink_base would shrink is left out. DM_VK_TEX_PREP_SHRINK (live, default 0) does the same for the draw's groups (prep_want): off by default, as the cold runs
// of pgo-use195+ spent more on the groups' path than without them (after 60 s, bursts of 150+ textures: prestage + scans + copies 68.8 us a texture in the 157
// bursts with groups, 46.5 in the 383 without; the path 166.6 against 139.6 us). When the heap turns tight between the prestage and the image (a 512 KiB+
// texture then shrunk), the decode does not take the span (upload_astc_gpu's one-copy check: not a shrunk image) and copies as before: the same bytes, answers
// and images either way
static int prep_shrink_skip(const tex_t *t, const vka_fmt *f, int group) {
    return (group ? VKA_ENV("DM_VK_TEX_PREP_SHRINK", 0) : VKA_ENV("DM_VK_ASTC_SCAN_COPY_SHRINK", 1)) ? shrink_would(t, f) : shrink_now(); }
// EglantinePS5 (DM_VK_RESHRINK_MB, live, default 32; 0: off): an ASTC image of at least that many MiB made from level 0 before textures were made one level smaller
// (g_shrink_on, or the pool's mark: shrink_now) is let go of once that is on, and made again from level 1 at its next use, as a texture first used then is: a quarter of the memory, and BC1 where its
// storage scans opaque (astc_bc1). An adventure game (run 2) made its two 1365x1365x90 ASTC 8x8 arrays (serials 4003 and 4004, sampled every frame: 287 and 152 MiB of
// the 6 dedicated images' 873) at 198 s, 6 s before the device heap passed the mark (9256 of 8149 MiB at 203.9 s), and kept them at full size for the rest of the run
// while every new texture was made smaller and the pool was short. One image a look (vka_tex_budget, every 256 ticks), the largest first, each texture serial once
// a run (RESHRINK_N); only images whose content is their storage, as the budget's eviction takes (never GPU-written, not held outside the recording thread, waiting
// for a copy back, zero-shared, sparse, of a finalized pool, scaled, or waiting for a decode or a first content), and none of a texture copy group (g_acopy: a copy's
// content is not in the storage). The image may be in use: the DM_VK_PAR workers record what they have first (vka_par_quiesce), and nothing goes while they are busy.
// Its first use after reads and decodes its storage again (a hitch of that texture's size, once)
enum { RESHRINK_N = 64 };
static uint64_t g_rsk[RESHRINK_N]; static uint8_t g_rsk_made[RESHRINK_N]; static int g_nrsk;   // (under g_tmu) serials let go of; made again since (logged once)
static uint64_t g_rsk_bytes[2];   // (under g_tmu) their bytes when let go of, and those of the images made again
static int rsk_find(uint64_t s) { for (int i = 0; i < g_nrsk; i++) if (g_rsk[i] == s) return i; return -1; }
static uint64_t rsk_min(void) { const double mb = VKA_ENVF("DM_VK_RESHRINK_MB", 32.0); return mb > 0 ? (uint64_t)(mb * 1048576.0) : 0; }
static int reshrink_cand(const vka_img *im, uint64_t min) {   // (caller holds g_tmu) im may be let go of to be made again from level 1
    if (!min || !(im->f.astc_bw || (compressed(&im->f) && !im->brt)) || im->base || im->bytes < min || im->scaled || im->gpu_owned || im->holds || im->wb_pending || im->m.z || im->vpool || im->rs
        || im->pdead || im->tas || im->ast || im->vdiscarded || !im->mem || !im->L.size || g_nrsk >= RESHRINK_N || rsk_find(im->serial) >= 0 || acopy_get((uintptr_t)im->mem)) return 0;
    tex_t t; memset(&t, 0, sizeof t); t.d = im->d; t.L = im->L;   // (shrink_would reads the description and the storage's size only)
    return im->f.astc_bw ? shrink_would(&t, &im->f) : bc_shrink_would(&t, &im->f);   // (EglantinePS5: BC ones too, DM_VK_SHRINK_BC_POOL_MIB)
}
// EglantinePS5 (DM_VK_POOL_SHRINK_MIB, live, default 0: off; headless/main.cpp sets 1024 for an adventure game. PS5): a reserve in the pool, kept by making the images a
// pool-reading shader holds smaller. Such a game's textures are all kept (DM_VK_EVICT_POOL_GUARD: each let go of comes back at the next draw), so from an area change on
// nothing gave memory back: in run 375 images stood at 3.0 GiB from 460 s to the end (861 s), 1.3 GiB of them compressed ones not bound by a draw for 120 s, with
// 0-96 MiB free in the pool. While the pool has less than that free (less what these looks gave in the last 12 s: the driver keeps it 10 s,
// RADV_PS5_TRIM_QUARANTINE_MS), a look every 32 ticks lets go of up to DM_VK_POOL_SHRINK_MB (24) MiB of them; the draw after makes them again from one level further down,
// a quarter of the memory. It can still be sampled: coarser, never blank. Which: ASTC and BC images filled from their storage, of one texture, at least
// DM_VK_POOL_SHRINK_KB (256) KiB, not bound by a draw for DM_VK_POOL_SHRINK_IDLE (1200) ticks, from level 0; under the floor (vka_pool_critical) also from level 1
// when 1 MiB or more, never further than level 2. Those of 2 MiB and more first, the largest first (they free whole 2 MiB pieces); then in the order they lie in
// their blocks, so neighbours go together and pieces come free. The level is kept by texture serial (g_psk) for as long as the texture lives, so each goes down once
// or twice and never up: nothing is made again and again. DM_VK_POOL_SHRINK_FILL (default 1; 0: none): those uploaded once without write tracking too.
// One line every 10 s at most, only when something was given
typedef struct { uint64_t s; uint32_t lv; } psk_ent;
static psk_ent *g_psk; static size_t g_pskcap, g_pskn;   // (under g_tmu) by serial: the level its images start at; open addressing, at most half full
static uint64_t g_psk_n[5];   // (under g_tmu) images made smaller, their bytes before, of them to level 2; made again since, their bytes
static psk_ent *psk_at(psk_ent *t, size_t cap, uint64_t s) { size_t i = (size_t)(s * 0x9E3779B97F4A7C15ull >> 32) & (cap - 1); while (t[i].s && t[i].s != s) i = (i + 1) & (cap - 1); return &t[i]; }
static uint32_t psk_get(uint64_t s) { return g_pskn && s ? psk_at(g_psk, g_pskcap, s)->lv : 0; }
static int psk_set(uint64_t s, uint32_t lv) {   // 0: no room
    if ((g_pskn + 1) * 2 > g_pskcap) {   // (grown, without the textures that are gone)
        size_t keep = 0; const int idx = treg_idx_on();
        for (size_t i = 0; i < g_pskcap; i++) if (g_psk[i].s) { if (idx && !map_get(g_psk[i].s) && !treg_head(g_psk[i].s)) g_psk[i].lv = 0; else keep++; }
        size_t cap = 1024; while (cap < (keep + 1) * 4) cap *= 2;
        if (cap > (1u << 18)) return 0;
        psk_ent *n = calloc(cap, sizeof *n); if (!n) return 0;
        for (size_t i = 0; i < g_pskcap; i++) if (g_psk[i].s && g_psk[i].lv) *psk_at(n, cap, g_psk[i].s) = g_psk[i];
        free(g_psk); g_psk = n; g_pskcap = cap; g_pskn = keep;
    }
    psk_ent *e = psk_at(g_psk, g_pskcap, s); if (!e->s) { e->s = s; g_pskn++; }
    e->lv = lv; return 1;
}
static uint32_t psk_base(const tex_t *t, uint32_t base) {   // the level a new image of t filled from its storage starts at: base, or further down
    const uint32_t lv = psk_get(t->serial); return lv > base && (int)lv < (int)t->d.levels ? lv : base;
}
static int img_pool_named(const vka_img *im);
// (what stays as it is for an image comes before "used lately", so that it does not hide behind it)
enum { PK_YES, PK_SMALL, PK_ONE_LEVEL, PK_ALREADY, PK_GPU, PK_HELD, PK_SHARED, PK_BLOCK_RT, PK_DEAD, PK_WAITS, PK_MODE, PK_SHAPE, PK_USED, PK_LEVEL_SET, PK_COPY, PK_UNNAMED, PK_N };
static const char *const g_pk_name[PK_N] = {"can go", "too small", "one level", "smaller already", "GPU-written", "held", "shared", "block target", "pool finalized", "content waits", "not filled from storage", "shape", "used lately", "level set", "copy group", "no ID"};
static uint64_t g_pk_n[PK_N], g_pk_b[PK_N], g_pk_looks;   // (under g_tmu) the live BC images by that, their bytes, at the last look; looks so far
static int psk_why(const vka_img *im, uint64_t min, uint64_t idle, int crit, int fill) {   // (caller holds g_tmu; im: compressed)
    if (im->bytes < min) return PK_SMALL;
    if (im->levels < 2) return PK_ONE_LEVEL;
    if (im->base && (!crit || im->base > 1 || im->bytes < (1u << 20))) return PK_ALREADY;
    if (im->gpu_owned) return PK_GPU;
    if (im->holds || im->wb_pending) return PK_HELD;
    if (im->refs != 1) return PK_SHARED;
    if (im->brt && !im->f.astc_bw) return PK_BLOCK_RT;
    if (im->pdead) return PK_DEAD;
    if (im->tas || im->ast) return PK_WAITS;
    if (!(im->mode == ST_TRACK || im->mode == ST_FILL) || (!fill && !im->track)) return PK_MODE;
    if (im->m.z || im->vpool || im->rs || im->scaled || im->vdiscarded || !im->mem || !im->L.size || (im->d.target != NVN_TEXTURE_TARGET_2D && im->d.target != NVN_TEXTURE_TARGET_2D_ARRAY)
        || im->d.samples > 1 || im->w < 64 || im->h < 64 || (im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_IMAGE))) return PK_SHAPE;
    if (im->used + idle >= g_tick) return PK_USED;
    if (psk_get(im->serial) > im->base) return PK_LEVEL_SET;
    if (acopy_get((uintptr_t)im->mem)) return PK_COPY;   // (a copy group's content is not in its storage)
    return img_pool_named(im) ? PK_YES : PK_UNNAMED;
}
static int psk_cand(const vka_img *im, uint64_t min, uint64_t idle, int crit, int fill) {   // (caller holds g_tmu)
    if (!compressed(&im->f)) return 0;
    const int why = psk_why(im, min, idle, crit, fill);
    if (!im->f.astc_bw) { g_pk_n[why]++; g_pk_b[why] += im->bytes; }
    return why == PK_YES;
}
static void shrink_why_line(void) {   // (beside the "pool" line)
    static uint64_t seen[2]; uint64_t bn[BS_N], bb[BS_N], pn[PK_N], pb[PK_N], looks, all = 0;
    TMU_LOCK(); memcpy(bn, g_bs_n, sizeof bn); memcpy(bb, g_bs_b, sizeof bb); memcpy(pn, g_pk_n, sizeof pn); memcpy(pb, g_pk_b, sizeof pb); looks = g_pk_looks; pthread_mutex_unlock(&g_tmu);
    for (int i = 0; i < BS_N; i++) all += bn[i];
    if (all == seen[0] && looks == seen[1]) return;
    seen[0] = all; seen[1] = looks;
    char o[1400]; size_t k = (size_t)snprintf(o, sizeof o, "made so far:");
    for (int i = 0; i < BS_N && k < sizeof o; i++) if (bn[i]) k += (size_t)snprintf(o + k, sizeof o - k, " %s %llu (%.0f MiB of storage),", g_bs_name[i], (unsigned long long)bn[i], bb[i] / 1048576.0);
    if (k < sizeof o) k += (size_t)snprintf(o + k, sizeof o - k, " | live, at the last of %llu looks:", (unsigned long long)looks);
    for (int i = 0; i < PK_N && k < sizeof o; i++) if (pn[i]) k += (size_t)snprintf(o + k, sizeof o - k, " %s %llu (%.0f MiB),", g_pk_name[i], (unsigned long long)pn[i], pb[i] / 1048576.0);
    VLOG("BC textures, why not one level smaller: %s", o);
}
static int psk_cmp(const void *a, const void *b) {
    const vka_img *x = *(vka_img *const *)a, *y = *(vka_img *const *)b; const int bx = x->bytes >= (2u << 20), by = y->bytes >= (2u << 20);
    if (bx != by) return by - bx;
    if (bx) return x->bytes > y->bytes ? -1 : x->bytes < y->bytes;
    if (x->m.blk != y->m.blk) return (uintptr_t)x->m.blk < (uintptr_t)y->m.blk ? -1 : 1;
    return x->m.off < y->m.off ? -1 : x->m.off > y->m.off;
}
static void rsk_made(const vka_img *im) {   // (caller holds g_tmu) a new image of a texture let go of above: logged once
    const int i = g_nrsk ? rsk_find(im->serial) : -1;
    if (i < 0 || g_rsk_made[i]) return;
    g_rsk_made[i] = 1; g_rsk_bytes[1] += im->bytes;
    VLOG("big ASTC or BC texture serial %llu %ux%u layers %u format %#x made again from level %u: %.1f MiB (VkFormat %d; DM_VK_RESHRINK_MB; so far %.0f MiB let go of, %.0f MiB made again)",
         (unsigned long long)im->serial, im->d.width, im->d.height, im->layers, im->d.format, im->base, im->bytes / 1048576.0, im->f.vk, g_rsk_bytes[0] / 1048576.0, g_rsk_bytes[1] / 1048576.0);
}
// EglantinePS5 (DM_VK_TEX_WARM_SCAN, live, default 1; 0: off; with DM_VK_TEX_WARM): astc_bc1's scans of a new ASTC texture's storage (whether it holds data, its alpha:
// ASTC::IsOpaque, DM_VK_ASTC_BC45's greys; 22 ms of the replay thread in the 2P course load's 594-texture frame) done on vk-texwarm when the texture is registered
// (warm_push, ascan_run) and kept per storage range: its address and size, the dirty-page generation taken before the scan and its tracked range (the scan
// write-protects the pages first, nvn_dirty_protect, as an upload does: a CPU write after it gives them a newer generation, nvn_tracking.c). astc_bc1 and
// astc_storage_opaque take the answers while no page of the range was written since; else (not scanned yet, written since, not tracked, a page not mapped then) they
// scan as before. ASCAN_N ranges, a new one in the place of the one there. Counted (the hitch line's "warmed" part): ranges scanned ahead, answers taken, ranges
// written since their scan, scans done here with no answer ready
enum { ASCAN_N = 8192 };
typedef struct { uintptr_t mem; uint64_t n, stamp; const void *span; uint8_t ready, any, opaque, luma, luma_known; } ascan_ent;
static ascan_ent g_ascan[ASCAN_N];
static pthread_mutex_t g_ascmu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_ascan_n[5];   // ([4], EglantinePS5: a ready answer of another range put out of its place by a new scan)
static int warm_on(void);
static int ascan_on(void) { return warm_on() && VKA_ENV("DM_VK_TEX_WARM_SCAN", 1) != 0; }
static uint32_t ascan_slot(uintptr_t mem, uint64_t n) { return (uint32_t)((((uint64_t)mem >> 4) ^ (n * 0x9E3779B97F4A7C15ull)) * 0xD6E8FEB86659FD93ull >> 40) & (ASCAN_N - 1); }
static int ascan_get(const uint8_t *mem, uint64_t n, ascan_ent *o) {   // 1: [mem, mem + n) scanned ahead (*o) and not written since
    if (!mem || !n || !ascan_on()) return 0;
    pthread_mutex_lock(&g_ascmu); *o = g_ascan[ascan_slot((uintptr_t)mem, n)]; pthread_mutex_unlock(&g_ascmu);
    if (!o->ready || o->mem != (uintptr_t)mem || o->n != n) { atomic_fetch_add_explicit(&g_ascan_n[3], 1, memory_order_relaxed); return 0; }
    if (nvn_dirty_since_span(o->span, mem, (size_t)n, o->stamp)) { atomic_fetch_add_explicit(&g_ascan_n[2], 1, memory_order_relaxed); return 0; }
    atomic_fetch_add_explicit(&g_ascan_n[1], 1, memory_order_relaxed);
    return 1;
}
// vk-texwarm (warm_main): the storage of an ASTC texture scanned as astc_bc1 does, run by run through its backing. 0: nothing kept (storage the tracker does not cover,
// whose writes it would not see; a page not mapped, not the guest's memory: astc_bc1 sees to those itself)
static int ascan_run(const uint8_t *mem, uint64_t n) {
    if (!mem || !n || ((uintptr_t)mem & 15) || n > 64u << 20 || !nvn_dirty_tracked(mem, (size_t)n)) return 0;
    const uint64_t stamp = nvn_dirty_now(); nvn_dirty_protect(mem, (size_t)n);   // (the stamp, the protection, then the reads: as an upload)
    const int luma = astc_bc45();
    int any = 0, opaque = 1, grey = luma;
    for (uint64_t o = 0; o < n; ) {   // (runs end at a page's end: each but the last holds whole 16-byte blocks, as up_bytes_g's)
        size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)mem + o, (size_t)(n - o), &len);
        if (!len || !b) return 0;
        if (!any) any = mem_any(b, len);
        if (opaque) opaque = vka_astc_opaque(b, len);
        if (grey) grey = astc_luma(b, len);
        if (any && !opaque && !grey) break;   // (nothing more to learn)
        o += len;
    }
    const ascan_ent e = {(uintptr_t)mem, n, stamp, nvn_dirty_span(mem, (size_t)n), 1, (uint8_t)any, (uint8_t)opaque, (uint8_t)grey, (uint8_t)luma};
    pthread_mutex_lock(&g_ascmu);
    ascan_ent *slot = &g_ascan[ascan_slot((uintptr_t)mem, n)];
    if (slot->ready && (slot->mem != (uintptr_t)mem || slot->n != n)) atomic_fetch_add_explicit(&g_ascan_n[4], 1, memory_order_relaxed);
    *slot = e; pthread_mutex_unlock(&g_ascmu);
    atomic_fetch_add_explicit(&g_ascan_n[0], 1, memory_order_relaxed);
    return 1;
}
static void bc1_fmt(vka_fmt *f) { f->vk = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; f->view = f->srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK; f->bpb = 8; }
static int astc_storage_opaque(const vka_img *im) {   // its storage, scanned as astc_bc1 does (0: alpha, or not scanned)
    ascan_ent sc;   // (EglantinePS5, DM_VK_TEX_WARM_SCAN: the answer of vk-texwarm's scan)
    return im->mem && im->L.size && im->L.size <= 64u << 20 && !im->vpool && !dm_guest_unmapped((uintptr_t)im->mem, im->L.size) &&
           (ascan_get(im->mem, im->L.size, &sc) ? sc.opaque : up_bytes_g(UP_OPAQUE, NULL, im->mem, (size_t)im->L.size, GDP_SCAN));
}
// EglantinePS5 (DM_VK_ASTC_SCAN_COPY, live, default 1; 0: off): a new ASTC texture whose format astc_bc1 scans on the recording thread (no answer from vk-texwarm, DM_VK_TEX_WARM_SCAN)
// and whose decode takes one staging span for all of its storage (upload_astc_gpu, DM_VK_ASTC_ONE_COPY) is read once, not twice: astc_bc1's scans (data, alpha,
// DM_VK_ASTC_BC45's greys) run over each 4 KiB as it is copied into that span (up_copy_scan_g), taken here from the upload batch the decode will be recorded into,
// and the decode reads the span (astc_pre_take) instead of a second copy from guest memory. In the 2P course load's 598-texture frame the scans read 325 textures'
// storage (20.6 ms) and their decodes' copies read it again (20.2 ms, with the rest). As an upload does, the dirty-page generation is taken and the pages
// write-protected before the read (stamp, protect, then read): a tracked texture's upload takes that stamp (upload_tracked), so a CPU write after the read is seen at
// the next check. The span is used only by the texture it was made for, in the batch it was taken in (vka_up_batches unchanged: the batch is held from here,
// vka_up_begin, to the end of vka_tex_get_: astc_pre_end), and only when the upload reads the storage itself: not when pending GPU writes or unmapped pages give it
// a copy of its own (upload_tracked, upload_fill), nor a shrunk image, a part decode (DM_VK_ASTC_ASYNC). Else it is dropped (staging the batch frees with
// the rest) and the decode copies as before. The same bytes in the span, the same answers, the same images. Counted in the burst line: made, used, dropped, MiB
typedef struct { uint64_t serial, size, batch, stamp; vka_span sp; uint8_t on, used, tracked; } astc_pre_t;
static astc_pre_t g_apre;   // (under g_tmu: the new texture vka_tex_get_ makes)
static VkCommandBuffer g_apre_cb;   // (under g_tmu) vka_tex_get_'s cb while astc_bc1 runs for it: a prestage may be made (NULL: not from vka_tex_get_)
static _Atomic uint64_t g_apre_n[4];   // made, used by the decode, dropped, bytes made
static int astc_pre_make(const tex_t *t, const vka_fmt *f, ascan_ent *o) {   // caller holds g_tmu; 1: made, *o the scans' answers
    VkCommandBuffer cb = g_apre_cb; const nvn_texdesc *d = &t->d; const uint64_t n = t->L.size;
    if (!cb || g_apre.on || !VKA_ENV("DM_VK_ASTC_SCAN_COPY", 1) || !VKA_ENV("DM_VK_ASTC_ONE_COPY", 1) || !(cb == vka_rp_cb() || vka_par_cb(cb)) || !vka_up_on()) return 0;
    if (!n || n > (4u << 20) || ((uintptr_t)t->mem & 15) || d->target == NVN_TEXTURE_TARGET_3D || (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) return 0;
    if (prep_shrink_skip(t, f, 0) || adef_on() || (t->pool && pool_sparse(t->pool))) return 0;   // (a shrunk image, a part decode: no one copy; upload_astc_gpu's checks)
    const uint32_t levels = d->levels ? d->levels : 1, layers = t->L.layers ? t->L.layers : 1;
    for (uint32_t i = 0; i < levels; i++) for (uint32_t ly = 0; ly < layers; ly++) {   // (as upload_astc_gpu's one-copy check)
        uint64_t off, len; sub_range(d, &t->L, i, ly, &off, &len);
        if (len && (off % 256 || off + len > n)) return 0; }
    VkCommandBuffer ub = vka_up_begin(); if (!ub) return 0;
    if (!vka_up_is(ub)) { vka_up_end(); return 0; }
    const int trk = nvn_dirty_tracked(t->mem, (size_t)n); uint64_t stamp = 0;
    if (trk) { stamp = nvn_dirty_now(); nvn_dirty_protect(t->mem, (size_t)n); }   // (stamp, protect, then read: upload_tracked)
    vka_span sp; int any = 0, opaque = 0, grey = 0; const int luma = !f->srgb && astc_bc45();
    if (!vka_scratch(n, 256, &sp) || !up_copy_scan_g(sp.ptr, t->mem, (size_t)n, luma, &any, &opaque, &grey)) { vka_up_end(); return 0; }
    g_apre = (astc_pre_t){t->serial, n, vka_up_batches(), stamp, sp, 1, 0, (uint8_t)trk};
    atomic_fetch_add_explicit(&g_apre_n[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_apre_n[3], n, memory_order_relaxed);
    memset(o, 0, sizeof *o); o->any = (uint8_t)any; o->opaque = (uint8_t)opaque; o->luma = (uint8_t)grey; o->luma_known = (uint8_t)luma;
    return 1;
}
static int astc_pre_is(const tex_t *t) { return g_apre.on && !g_apre.used && g_apre.serial == t->serial && g_apre.size == t->L.size; }   // (caller holds g_tmu)
static void astc_pre_drop(const tex_t *t) { if (astc_pre_is(t)) g_apre.used = 2; }   // the upload reads a copy of its own (pending GPU writes, unmapped pages)
// A tracked upload of t: 1 and the stamp taken before the read (dropped when the storage was not tracked then: its read had no stamp)
static int astc_pre_stamp(const tex_t *t, uint64_t *stamp) {
    if (!astc_pre_is(t)) return 0;
    if (!g_apre.tracked) { astc_pre_drop(t); return 0; }
    *stamp = g_apre.stamp; return 1;
}
// The decode of t in batch ub takes the span (1), with every one-copy condition upload_astc_gpu checked
static int astc_pre_take(const tex_t *t, VkCommandBuffer ub, vka_span *out) {
    if (!astc_pre_is(t) || !vka_up_is(ub) || vka_up_batches() != g_apre.batch) return 0;
    g_apre.used = 1; *out = g_apre.sp; return 1;
}
static void astc_pre_end(void) {   // vka_tex_get_'s end (caller holds g_tmu): the batch let go of; counted
    if (!g_apre.on) return;
    atomic_fetch_add_explicit(&g_apre_n[g_apre.used == 1 ? 1 : 2], 1, memory_order_relaxed);
    g_apre.on = 0; g_apre.used = 0;
    vka_up_end();
}
// EglantinePS5 (DM_VK_TEX_PREP, live, default 1; 0: off): a draw's new ASTC textures prestaged together (vka_tex_prep_ids, from vka_draw.c make_images before it
// makes their images). In a burst of new textures the replay thread read and scanned each texture's storage on its own (astc_pre_make: 85 MiB, 30 ms in the 2P
// course load's 600-texture frame, most textures under the helpers' 512 KiB mark, so on that thread alone, with the memory service's unpacks of packed storage
// in the read). The textures a draw is about to make whose astc_bc1 would call astc_pre_make, or take vk-texwarm's answers and leave the copy to the decode
// (prep_want: the same checks), are read together instead: each one's stamp taken and pages write-protected, a staging span taken in the open upload batch (vka_up_room first sends the batch
// when the draw's new textures would pass its budgets, so they all go into one), then every texture's storage copied into its span and scanned (UP_COPYSCAN
// parts of every texture at once on the upload helpers and this thread, up_parallel). Each texture's astc_bc1 then takes its entry (astc_pre_group) in place of
// astc_pre_make: the same g_apre from there (its decode reads the span, astc_pre_take; a tracked upload takes the stamp, astc_pre_stamp), the same bytes, answers and
// images; an entry is taken only by the thread that made it, for the same serial and size, in the batch it was made in (else dropped: the texture is read again as
// before). What no image took is dropped at make_images' end (vka_tex_prep_end); its staging goes with its batch. At most APG_N textures a draw; groups of fewer
// than two textures are left to astc_pre_make. Counted in the burst line ("prestaged together")
enum { APG_N = 48 };
typedef struct { astc_pre_t p; pthread_t th; uint8_t any, opaque, grey, luma; } apg_ent;
static apg_ent g_apg[APG_N]; static int g_napg;   // (under g_tmu) one thread's group at a time (t_apg: this thread's)
static __thread int t_apg;
static _Atomic uint64_t g_apg_n[8];   // groups, textures prestaged in them, taken by their first use, dropped, bytes read, parts run; the others' storage touched: textures, bytes
static _Atomic uint64_t g_lso_n[7];   // (EglantinePS5, DM_VK_TEX_LAZY_SORT, vka_tex_lazy_make) pending IDs put in their storage's order, the ns that took with the list for the memory service; DM_VK_TEX_AHEAD_FLAGGED: textures listed by that rule alone, their bytes; flagged ones left out as the GPU's, their bytes; IDs left out as another one's texture or image
void eden_guest_ahead_counts(unsigned long long out[10]) __attribute__((weak));
void eden_guest_ahead_more(unsigned long long out[7]) __attribute__((weak));
void eden_guest_ahead_faults(unsigned long long out[6]) __attribute__((weak));
int vka_tex_prep_on(void) { return VKA_ENV("DM_VK_TEX_PREP", 1) != 0; }
static int astc_pre_group(const tex_t *t, const vka_fmt *f, ascan_ent *o) {   // caller holds g_tmu; 1: t's prestage from its draw's group taken as astc_pre_make's, *o its answers
    VkCommandBuffer cb = g_apre_cb;
    if (!g_napg || !cb || g_apre.on || !(cb == vka_rp_cb() || vka_par_cb(cb))) return 0;
    for (int i = 0; i < g_napg; i++) {
        apg_ent *e = &g_apg[i];
        if (!e->p.on || e->p.serial != t->serial || e->p.size != t->L.size || !pthread_equal(e->th, pthread_self())) continue;
        e->p.on = 0;   // (taken or dropped: once)
        const int luma = !f->srgb && astc_bc45();
        VkCommandBuffer ub = luma == e->luma ? vka_up_begin() : VK_NULL_HANDLE;
        if (ub && (!vka_up_is(ub) || vka_up_batches() != e->p.batch)) { vka_up_end(); ub = VK_NULL_HANDLE; }
        if (!ub) { atomic_fetch_add_explicit(&g_apg_n[3], 1, memory_order_relaxed); return 0; }
        g_apre = e->p; g_apre.on = 1; g_apre.used = 0;   // (as astc_pre_make leaves it: astc_pre_end lets the batch go and counts it)
        atomic_fetch_add_explicit(&g_apre_n[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_apre_n[3], e->p.size, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_apg_n[2], 1, memory_order_relaxed);
        memset(o, 0, sizeof *o); o->any = e->any; o->opaque = e->opaque; o->luma = e->grey; o->luma_known = (uint8_t)luma;
        return 1;
    }
    return 0;
}
static uint64_t g_ak_n[5], g_ak_burst;   // EglantinePS5: ASTC images made, by target (astc_bc1's own choices); BC7 left for the BC3 target's formats inside a burst
// The target of a texture that keeps every channel: BC3, or BC7 (DM_VK_ASTC_TARGET=bc7) outside a burst (caller holds g_tmu)
static int astc_wide(void) {
    if (!astc_t7()) return AK_BC3;
    if (!VKA_ENV("DM_VK_ASTC_BC7_BURST", 0)) {
        if (t_la) { g_ak_burst++; return AK_BC3; }   // (EglantinePS5, DM_VK_TEX_POOL_AHEAD: the burst's textures, only sooner: BC7 would take 132 MiB more for an adventure game's 408 opaque ones)
        adef_frame();   // (g_ad_used: the bytes of ASTC blocks whose decode this frame recorded so far)
        if (g_ad_used > (uint64_t)(VKA_ENVF("DM_VK_ASTC_BC7_BURST_MIB", 8.0) * 1048576.0)) { g_ak_burst++; return AK_BC3; }
    }
    return AK_BC7;
}
static void astc_bc1(const tex_t *t, vka_fmt *f) {   // caller holds g_tmu
    if (!f->astc_bw || !vka_astc_gpu_on()) return;
    if (!t->mem) { ak_fmt(f, astc_wide()); return; }
    for (int i = memidx_first((uintptr_t)t->mem); i < g_nidx && g_idx[i].lo == (uintptr_t)t->mem; i++) {
        const vka_img *o = g_idx[i].im; if (!o->f.astc_bw || img_pool_dead(g_idx[i].im)) continue;
        ak_fmt(f, ak_of(o->f.vk));
        return;
    }
    const acopy_ent *e = acopy_get((uintptr_t)t->mem);
    if (e) { g_bc1_n[2]++; ak_fmt(f, e->k); return; }
    int sp = 0;
    if (t->pool && nvn_pool_live(t->pool, NULL, &sp) && sp) { g_bc1_n[4]++; bc1_fmt(f); return; }
    const int wide = astc_wide();
    // (EglantinePS5, DM_VK_TEX_ASYNC: a texture whose first content is put off is not read now, not even for its format: the target that keeps every channel, as for
    // storage too large to scan; no prestage either, astc_pre_make / astc_pre_group)
    if (t_tas_noscan) { atomic_fetch_add_explicit(&g_ta[TA_NOSCAN], 1, memory_order_relaxed); ak_fmt(f, wide); g_ak_n[wide]++; return; }
    // (EglantinePS5: why kept BC3, counted: [0] no size or over 64 MiB, [1] no pool, [2] unmapped, [3] no data yet, [4] alpha (bytes in [5..9]))
    // (EglantinePS5, DM_VK_TEX_WARM_SCAN: the data, alpha and grey scans' answers from vk-texwarm where it scanned the storage and no page was written since: ascan_get)
    int why = !t->L.size || t->L.size > 64u << 20 ? 0 : !t->pool ? 1 : dm_guest_unmapped((uintptr_t)t->mem, t->L.size) ? 2 : -2;
    // (EglantinePS5, DM_VK_TEX_PREP: read and scanned with its draw's others, astc_pre_group, first: its decode then reads that copy too. Its answers are those of a
    // read made after vk-texwarm's, whose answers hold only while no page was written since: the same, or newer)
    ascan_ent sc; int have = why == -2 && astc_pre_group(t, f, &sc);
    if (why == -2 && !have) have = ascan_get(t->mem, t->L.size, &sc);
    if (why == -2 && !have) have = astc_pre_make(t, f, &sc);   // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: scanned while copied into the decode's staging)
    if (why == -2) why = !(have ? sc.any : mem_any_g(t->mem, t->L.size)) ? 3
                       : !(have ? sc.opaque : up_bytes_g(UP_OPAQUE, NULL, t->mem, (size_t)t->L.size, GDP_SCAN)) ? 4 : -1;   // (EglantinePS5: a large storage scanned on the upload helpers too)
    // (EglantinePS5, DM_VK_ASTC_BC45: a scanned texture of greys: BC4, or with alpha BC5 where it would be BC3)
    if ((why < 0 || (why == 4 && wide == AK_BC3)) && !f->srgb && astc_bc45() && (have && sc.luma_known ? sc.luma : up_bytes_g(UP_LUMA, NULL, t->mem, (size_t)t->L.size, GDP_SCAN))) {
        const int k = why < 0 ? AK_BC4 : AK_BC5; ak_fmt(f, k); g_ak_n[k]++; return; }
    if (why >= 0) { g_bc1_n[1]++; g_bc3_why[why]++; g_bc3_why[5 + why] += t->L.size; ak_fmt(f, wide); g_ak_n[wide]++; return; }
    // Opaque: BC1 under the BC3 target (a burst's too); under BC7 only while the heap is tight (shrink_update), where half the bytes matter more than the 5 dB
    if (wide == AK_BC3 || shrink_now()) { g_bc1_n[0]++; bc1_fmt(f); g_ak_n[AK_BC1]++; return; }   // (EglantinePS5: shrink_now, the pool's mark too)
    ak_fmt(f, wide); g_ak_n[wide]++;
}
static int astc_reformat(vka_img *im, int k, VkCommandBuffer cb);
// A texture copy between ASTC textures (vka_exec.c copy_t2t): the two take one block size, kept for their storage from now on. 1: they do
int vka_tex_astc_copy(vka_img *s, vka_img *d, VkCommandBuffer cb) {
    if (s->f.vk != d->f.vk) vka_par_quiesce("another ASTC block size");   // (EglantinePS5, DM_VK_IMG_PIN: an image may be remade below; the workers' queued segments first)
    nvn_pool_use(1); TMU_LOCK();   // (astc_storage_opaque and the remade images' uploads read guest storage)
    if (d->vpool) g_arr_src[s->f.bpb == 8 ? 0 : astc_storage_opaque(s) ? 1 : 2]++;
    int k = ak_of(d->f.vk), ok = 1;
    if (s->f.vk != d->f.vk) {
        const int ks = ak_of(s->f.vk), kd = k;
        int dfix = d->gpu_owned || d->vpool || d->holds, sfix = s->gpu_owned || s->vpool || s->holds;   // (sides whose image cannot be made again from storage)
        // (EglantinePS5: neither fixed: the target that keeps every channel, the destination's first; BC3 when neither does)
        k = dfix ? kd : sfix ? ks : ak_wide(kd) ? kd : ak_wide(ks) ? ks : AK_BC3;
        if (k == AK_BC1) { vka_img *o = ks != AK_BC1 ? s : d; if (!astc_storage_opaque(o) && g_bc1_n[5]++ < 8)
            VRED("ASTC texture serial %llu %ux%u format %#x: made BC1 for a texture copy with a BC1 image (serial %llu), its storage does not scan opaque: alpha lost", (unsigned long long)o->serial, o->w, o->h,
                 o->d.format, (unsigned long long)(o == s ? d : s)->serial); }
        else if (!ak_wide(k)) { vka_img *o = ks != k ? s : d; static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8)
            VRED("ASTC texture serial %llu %ux%u format %#x (%s): made %s for a texture copy with a %s image (serial %llu) that cannot be made again: channels lost if it holds more", (unsigned long long)o->serial, o->w, o->h,
                 o->d.format, ak_name(ak_of(o->f.vk)), ak_name(k), ak_name(k), (unsigned long long)(o == s ? d : s)->serial); }
        ok = (ks == k || astc_reformat(s, k, cb)) && (kd == k || astc_reformat(d, k, cb));
    }
    acopy_set((uintptr_t)s->mem, (uint8_t)k); acopy_set((uintptr_t)d->mem, (uint8_t)k);
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
    return ok;
}
// EglantinePS5: vka_tex_get's new-texture path, cumulative ns (replay thread): 0 count, 1 all of it, 2 img_create, 3 img_first_use, 4 the throttle
static uint64_t g_tg[5];
void vka_tex_new_steps(uint64_t o[5]) { for (int i = 0; i < 5; i++) o[i] = g_tg[i]; }
// EglantinePS5 (measurement): the hitch report's "new textures" line (vka_perf.c, at every present: emit only for a hitch line): the steps of g_nt, the GPU ASTC upload
// steps (g_ast_ns) and the upload batches' (vka_up_steps) since the last call. Empty when the frame made no new texture and sent no batch
static void tas_burst_part(char *o, size_t n, int emit);   // (EglantinePS5, DM_VK_TEX_ASYNC: below, "Asynchronous first contents")
static void uj_burst_part(char *o, size_t n, int emit);   // (EglantinePS5, DM_VK_UPLOAD_DEFER: below, before upload)
void vka_tex_burst_line(char *o, size_t n, int emit) {
    static uint64_t p_nt[NT_COUNT], p_ast[4], p_up[6], p_w[5], p_hs[14], p_as[5], p_pre[4], p_pg[8], p_bv[8], p_ta[VKA_TA_N], p_ls[7]; static unsigned long long p_ah[10], p_am[7], p_af[6];
    uint64_t c[NT_COUNT], d[NT_COUNT], a[4], u[6], w[5], hs[14], as[5], pre[4], pg[8], bv[8], ta[VKA_TA_N], ls[7]; unsigned long long ah[10] = {0}, am[7] = {0}, af[6] = {0};
    for (int k = 0; k < 7; k++) { const uint64_t x = atomic_load_explicit(&g_lso_n[k], memory_order_relaxed); ls[k] = x - p_ls[k]; p_ls[k] = x; }   // (EglantinePS5, DM_VK_TEX_LAZY_SORT)
    if (eden_guest_ahead_counts) { eden_guest_ahead_counts(ah); for (int k = 0; k < 10; k++) { const unsigned long long x = ah[k]; ah[k] = x - p_ah[k]; p_ah[k] = x; } }   // (EDEN_CRAM_AHEAD)
    if (eden_guest_ahead_faults) { eden_guest_ahead_faults(af); for (int k = 0; k < 6; k++) { const unsigned long long x = af[k]; af[k] = x - p_af[k]; p_af[k] = x; } }
    if (eden_guest_ahead_more) { eden_guest_ahead_more(am); for (int k = 0; k < 7; k++) { const unsigned long long x = am[k]; am[k] = x - p_am[k]; p_am[k] = x; } }
    for (int k = 0; k < VKA_TA_N; k++) { const uint64_t x = atomic_load_explicit(&vka_ta_n[k], memory_order_relaxed); ta[k] = x - p_ta[k]; p_ta[k] = x; }   // (EglantinePS5, DM_VK_TEX_AHEAD)
    void vka_astc_host_stats(uint64_t *); vka_astc_host_stats(hs);   // (EglantinePS5: the host's ASTC recording, vka_dev.c)
    for (int k = 0; k < 14; k++) { const uint64_t x = hs[k]; hs[k] = x - p_hs[k]; p_hs[k] = x; }
    for (int k = 0; k < 8; k++) { const uint64_t x = atomic_load_explicit(&g_bv_n[k], memory_order_relaxed); bv[k] = x - p_bv[k]; p_bv[k] = x; }   // (EglantinePS5, DM_VK_ASTC_VIEW_ASYNC)
    for (int k = 0; k < NT_COUNT; k++) { c[k] = atomic_load_explicit(&g_nt[k], memory_order_relaxed); d[k] = c[k] - p_nt[k]; p_nt[k] = c[k]; }
    for (int k = 0; k < 5; k++) { const uint64_t x = atomic_load_explicit(&g_warm[k], memory_order_relaxed); w[k] = x - p_w[k]; p_w[k] = x; }
    for (int k = 0; k < 5; k++) { const uint64_t x = atomic_load_explicit(&g_ascan_n[k], memory_order_relaxed); as[k] = x - p_as[k]; p_as[k] = x; }
    for (int k = 0; k < 4; k++) { const uint64_t x = atomic_load_explicit(&g_apre_n[k], memory_order_relaxed); pre[k] = x - p_pre[k]; p_pre[k] = x; }
    for (int k = 0; k < 8; k++) { const uint64_t x = atomic_load_explicit(&g_apg_n[k], memory_order_relaxed); pg[k] = x - p_pg[k]; p_pg[k] = x; }   // (EglantinePS5, DM_VK_TEX_PREP)
    void vka_up_steps(uint64_t *); vka_up_steps(u);
    for (int k = 0; k < 4; k++) { const uint64_t x = g_ast_ns[k]; a[k] = x - p_ast[k]; p_ast[k] = x; }
    for (int k = 0; k < 6; k++) { const uint64_t x = u[k]; u[k] = x - p_up[k]; p_up[k] = x; }
    char jb[1408]; uj_burst_part(jb, sizeof jb, emit);   // (EglantinePS5, DM_VK_UPLOAD_DEFER)
    char tb[640]; tas_burst_part(tb, sizeof tb, emit);   // (EglantinePS5, DM_VK_TEX_ASYNC: counted every present, given with the line)
    if (n) o[0] = 0;
    if (!emit || !n || (!d[NT_N] && !u[5] && !w[0] && !tb[0])) return;
    const uint64_t steps = d[NT_LOCK] + d[NT_SCAN] + d[NT_MODE] + d[NT_CREATE] + d[NT_FIRST] + d[NT_THROT] + d[NT_PREP], rest = d[NT_ALL] > steps ? d[NT_ALL] - steps : 0;
    // (EglantinePS5: the GPU ASTC uploads less their named steps: staging, copies, decodes, batch points, block views; the views and decodes of other paths are in
    // these too, so this is a floor of 0)
    const uint64_t astc_named = a[0] + a[1] + a[2] + a[3] + d[NT_BVIEW], astc_rest = d[NT_ASTC] > astc_named ? d[NT_ASTC] - astc_named : 0;
    snprintf(o, n, "new textures: %llu in %.1f ms on the new-texture path (%.3f ms a texture): prestaged together %.1f, table lock %.1f, ASTC format scans %.1f, content mode %.1f, images made %.1f, "
                   "first contents %.1f, staging throttle %.1f, the rest %.1f; in the first contents (and re-uploads): image barriers %.1f ms (%llu; %llu left to the batch's end, "
                   "DM_VK_UPLOAD_BAR_ONE), write protection %.1f, CPU-written content %.1f, deswizzles %.1f, copy commands %.1f (%llu calls, %llu regions, DM_VK_UPLOAD_COPY_BATCH), "
                   "GPU ASTC staging %.1f, its copies from guest memory %.1f, decodes recorded %.1f, batch points %.1f, block views made %.1f (%llu); uploads %.1f ms (storage lookups %.1f; "
                   "GPU ASTC uploads %.1f, their steps not named above %.1f); upload batches sent %llu (end %.1f ms, queue lock %.1f, submit %.1f, "
                   "retire %.1f, begin %.1f); memory-service faults in the path %llu (%.1f ms; unpacks and wakes %llu, %.1f ms; of them one unit %llu, %.1f ms, a block lent %llu, %.1f ms); "
                   "of all faults %.1f ms in the ASTC format scans, %.1f ms in the first contents; IDs of finalized textures looked at (DM_VK_PARK_INDEX) %llu (%.1f ms, %d listed)",
             (unsigned long long)d[NT_N], d[NT_ALL] / 1e6, d[NT_N] ? d[NT_ALL] / 1e6 / (double)d[NT_N] : 0.0, d[NT_PREP] / 1e6, d[NT_LOCK] / 1e6, d[NT_SCAN] / 1e6, d[NT_MODE] / 1e6,
             d[NT_CREATE] / 1e6, d[NT_FIRST] / 1e6, d[NT_THROT] / 1e6, rest / 1e6, d[NT_BAR] / 1e6, (unsigned long long)d[NT_NBAR], (unsigned long long)d[NT_BARLEFT],
             d[NT_PROT] / 1e6, d[NT_GW] / 1e6, d[NT_DESW] / 1e6, d[NT_CP] / 1e6, (unsigned long long)d[NT_NCP], (unsigned long long)d[NT_NRG],
             a[0] / 1e6, a[1] / 1e6, a[2] / 1e6, a[3] / 1e6, d[NT_BVIEW] / 1e6, (unsigned long long)d[NT_NBVIEW], d[NT_UPALL] / 1e6, d[NT_UPSET] / 1e6, d[NT_ASTC] / 1e6, astc_rest / 1e6, (unsigned long long)u[5], u[0] / 1e6, u[1] / 1e6, u[2] / 1e6, u[3] / 1e6, u[4] / 1e6,
             (unsigned long long)d[NT_FLT], d[NT_FLTNS] / 1e6, (unsigned long long)d[NT_UNP], d[NT_UNPNS] / 1e6,
             (unsigned long long)d[NT_FU], d[NT_FUNS] / 1e6, (unsigned long long)d[NT_FB], d[NT_FBNS] / 1e6, d[NT_FSCAN] / 1e6, d[NT_FFIRST] / 1e6, (unsigned long long)d[NT_NPARK], d[NT_PARK] / 1e6, g_npark - g_park_holes);
    size_t k = strlen(o);
    // (EglantinePS5, DM_VK_TEX_LAZY_SORT, EDEN_CRAM_AHEAD: the pool-reading makes' storage unpacked ahead of them, on the memory service's threads)
    if (ls[0] | ah[0]) { snprintf(o + k, n - k, "; storage unpacked ahead (EDEN_CRAM_AHEAD): %llu IDs in their storage's order, listed in %.1f ms; %llu lists of %llu slots: %llu lent, %llu made the guest's, "
                                  "%llu woken, %llu there already, %llu left to the reader, %llu it had passed, %llu left with the pool short; %.1f ms on the service's threads; blocks lent in all %llu; "
                                  "waits for a block the reader is done with (EDEN_CRAM_AHEAD_KEEP) %llu; pinned slots (EDEN_CRAM_AHEAD_UNITS) %llu: units brought back %llu, there already %llu, "
                                  "left to the reader %llu; %.1f ms on the service's threads", (unsigned long long)ls[0], ls[1] / 1e6,
                                  ah[0], ah[1], ah[2], ah[3], ah[4], ah[5], ah[6], ah[7], am[0], ah[8] / 1e6, ah[9], am[6], am[1], am[2], am[3], am[4], am[5] / 1e6); k = strlen(o);
        // (EglantinePS5: what the list left to the renderer's own threads, and what DM_VK_TEX_AHEAD_FLAGGED put on it)
        snprintf(o + k, n - k, "; the renderer's own unpacks and wakes while a list ran: %llu in slots not on it (%.1f ms), %llu in slots on it (%.1f ms), of both waits for a thread at the slot %llu (%.1f ms); "
                               "textures listed though flagged as an image's or a target's (DM_VK_TEX_AHEAD_FLAGGED) %llu (%.1f MiB), flagged and left out %llu (%.1f MiB); IDs of a texture listed already or with an image to share %llu",
                               af[0], af[1] / 1e6, af[2], af[3] / 1e6, af[4], af[5] / 1e6, (unsigned long long)ls[2], ls[3] / 1048576.0, (unsigned long long)ls[4], ls[5] / 1048576.0, (unsigned long long)ls[6]); k = strlen(o); }
    if (jb[0]) { snprintf(o + k, n - k, "%s", jb); k = strlen(o); }
    if (tb[0]) { snprintf(o + k, n - k, "%s", tb); k = strlen(o); }   // (EglantinePS5, DM_VK_TEX_ASYNC: early in the line, ahead of the parts a long line may cut)
    // EglantinePS5: the host's ASTC recording (vk_nvn_direct_astc.cpp: its decodes, encodes, copies and barriers, wherever the replay called it from: the
    // decodes' recording above, the batch points, the batches' end), DM_VK_ASTC_BATCH: the levels decoded at the flush, a dispatch for all those of a program
    if (hs[1] | hs[3]) { snprintf(o + k, n - k, "; the host's ASTC recording %.1f ms (%.3f ms a level): %llu levels (%llu decoded at the flush, DM_VK_ASTC_BATCH), %llu flushes of its slots, "
                                  "%llu dispatches (%.1f a flush), %llu copy calls (%llu regions), %llu barriers, %llu levels written into their images (DM_VK_ASTC_DIRECT_WRITE), %llu decoder pipelines compiled in there (%.1f ms, EDEN_NX2_ASTC_AHEAD_ALL)",
                                  hs[0] / 1e6, hs[1] ? hs[0] / 1e6 / (double)hs[1] : 0.0,
                                  (unsigned long long)hs[1], (unsigned long long)hs[2], (unsigned long long)hs[3], (unsigned long long)hs[4], hs[3] ? (double)hs[4] / (double)hs[3] : 0.0,
                                  (unsigned long long)hs[5], (unsigned long long)hs[6], (unsigned long long)hs[7], (unsigned long long)hs[8], (unsigned long long)hs[12], hs[13] / 1e6); k = strlen(o); }
    // (EglantinePS5, DM_VK_ASTC_VIEW_ASYNC: the block views made on vk-bview, their time there, the waits for them: the drains' here, the host's at its flushes, and the
    // levels whose view was still not made there, copied)
    if (bv[0] | bv[2] | bv[4] | hs[9]) { snprintf(o + k, n - k, "; block views made on vk-bview (DM_VK_ASTC_VIEW_ASYNC) %llu (%.1f ms there), taken at the host's flushes %llu (waited %.2f ms, %llu not made in time: copied), "
                                          "drains %llu (%.2f ms), made by the host's flushes themselves (DM_VK_ASTC_VIEW_HELP) %llu in %llu flushes (%.2f ms, %.2f of CPU)",
                                          (unsigned long long)bv[0], bv[1] / 1e6, (unsigned long long)hs[9], hs[10] / 1e6, (unsigned long long)hs[11],
                                          (unsigned long long)bv[2], bv[3] / 1e6, (unsigned long long)bv[4], (unsigned long long)bv[6], bv[5] / 1e6, bv[7] / 1e6); k = strlen(o); }
    if (w[0] | w[2]) { snprintf(o + k, n - k, "; storage warmed ahead in the frame (DM_VK_TEX_WARM): %llu textures (%.1f MiB), %llu passed over, %llu faults on vk-texwarm (%.1f ms)",
                                (unsigned long long)w[0], w[1] / 1048576.0, (unsigned long long)w[2], (unsigned long long)w[3], w[4] / 1e6); k = strlen(o); }
    // (EglantinePS5, DM_VK_TEX_WARM_SCAN: the ASTC format scans done there, and the answers the new textures took)
    if (as[0] | as[1] | as[2] | as[3] | as[4]) { snprintf(o + k, n - k, "; ASTC format scans ahead (DM_VK_TEX_WARM_SCAN): %llu scanned on vk-texwarm, %llu answers taken, %llu written since, %llu scanned here, "
                                                         "%llu answers put out by other ranges' scans", (unsigned long long)as[0], (unsigned long long)as[1], (unsigned long long)as[2],
                                                         (unsigned long long)as[3], (unsigned long long)as[4]); k = strlen(o); }
    // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: the scans here done while copying into the decode's staging, astc_pre_make; their time is the format scans' above)
    if (pre[0] | pre[2]) { snprintf(o + k, n - k, "; ASTC format scans with the staging copy (DM_VK_ASTC_SCAN_COPY): %llu (%.1f MiB), %llu read by their decode, %llu dropped",
                                  (unsigned long long)pre[0], pre[3] / 1048576.0, (unsigned long long)pre[1], (unsigned long long)pre[2]); k = strlen(o); }
    // (EglantinePS5, DM_VK_TEX_PREP: those read with their draw's others, vka_tex_prep_ids; their time is "prestaged together" above, the rest of their textures' path the steps')
    if (pg[0] | pg[3]) { snprintf(o + k, n - k, "; of them prestaged together (DM_VK_TEX_PREP): %llu draws, %llu textures (%.1f MiB in %llu parts), %llu taken by their first use, %llu dropped; "
                                "the draws' other new textures' storage touched there %llu (%.1f MiB)",
                                (unsigned long long)pg[0], (unsigned long long)pg[1], pg[4] / 1048576.0, (unsigned long long)pg[5], (unsigned long long)pg[2], (unsigned long long)pg[3],
                                (unsigned long long)pg[6], pg[7] / 1048576.0); k = strlen(o); }
    // (EglantinePS5, DM_VK_TEX_AHEAD: the look-aheads on vk-texahead, the storage they queued and vk-texwarm touched, the walks' ends that waited for one; of the new
    // textures read from storage, those queued ahead of their draw)
    if (ta[VKA_TA_WALKS] | ta[VKA_TA_TOUCHED] | ta[VKA_TA_NEW])
        snprintf(o + k, n - k, "; storage touched ahead of the draws (DM_VK_TEX_AHEAD): %llu look-aheads on vk-texahead (%.1f ms, %llu records, %llu texture binds, %llu IDs looked up; "
                 "%llu cut by their walk's end, %llu ends waited %.2f ms), %llu textures queued (%.1f MiB), %llu touched on vk-texwarm (%.1f ms; faults %llu, %.1f ms; "
                 "of them ASTC format scans %llu, DM_VK_TEX_AHEAD_SCAN); "
                 "of %llu new textures read from storage %llu were queued ahead",
                 (unsigned long long)ta[VKA_TA_WALKS], ta[VKA_TA_WALK_NS] / 1e6, (unsigned long long)ta[VKA_TA_RECS], (unsigned long long)ta[VKA_TA_BINDS], (unsigned long long)ta[VKA_TA_IDS],
                 (unsigned long long)ta[VKA_TA_CUT], (unsigned long long)ta[VKA_TA_WAITS], ta[VKA_TA_WAIT_NS] / 1e6, (unsigned long long)ta[VKA_TA_QUEUED], ta[VKA_TA_QBYTES] / 1048576.0,
                 (unsigned long long)ta[VKA_TA_TOUCHED], ta[VKA_TA_TOUCH_NS] / 1e6, (unsigned long long)ta[VKA_TA_FLT], ta[VKA_TA_FLT_NS] / 1e6,
                 (unsigned long long)ta[VKA_TA_SCANNED], (unsigned long long)ta[VKA_TA_NEW], (unsigned long long)ta[VKA_TA_HIT]);
}

