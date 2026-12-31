// tex_lookup.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// The hot path: a draw's texture ID and shape to a view, many thousand times a frame.
// Owns: the memos (vka_tmemo), one for each recording thread, so a hit takes no lock: g_tm0 the replay's, g_tm1 to g_tm4 the workers';
//   the check whether an old entry still holds (vm_recheck_log: from the generation log, without a lock; vm_recheck: under g_tmu);
//   id_view, the whole lookup behind a miss; the diagnostics by ID (vka_tex_id_desc, _state, _bytes, _content).
// Lock: none for a hit. A miss takes g_tmu and may make the image (vka_tex_get).
// Threads: the replay thread and up to four recording workers, each with its own memo and nobody else's.
// Entry points: vka_tex_id_view_rec_t / _tm, vka_tex_id_pending_rec_t / _tm, vka_tex_id_target_rec, vka_samp_id_rec, vka_tex_id_info
//   (the shader-ahead workers ask it too), vka_tex_id_buffer.
// Take care: whatever changes what an ID shows must move the generation (tgen_bump), else a memo keeps the old view.

// ---------- Per-draw lookups (vka_draw.c) ----------
// A shader's binding names the shape it samples (dim: SPIR-V Dim, array, multisample, sampled type): the view is made in that shape when the image allows it, else none
static int dim_view_type(uint8_t dim) {
    int a = (dim & DMSH_VK_DIM_ARRAY) != 0;
    switch (dim & DMSH_VK_DIM_MASK) {
    case 0: return a ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    case 1: return a ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    case 2: return VK_IMAGE_VIEW_TYPE_3D;
    case 3: return a ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    default: return -1;
    }
}
// (EglantinePS5: id_view's other answers for the memo, vka_tex_id_view_rec_m: shape, the view is null by view_of's shape tests alone; tgt, the NVN target the
// registration stands for, as vka_tex_id_target answers it)
typedef struct { int shape, tgt; } idv_x;
static VkImageView id_view(const fbset *F, int id, VkCommandBuffer cb, uint8_t dim, int storage, vka_img **imo, uint64_t *sero, idv_x *x);
// An integer texture or image bound where the shader declares float (the translator's default with no type answer, shader_facts.tsv): a racing game samples R8_UINT
// and stores R32_UINT through float declarations and takes the bits back (docs/reference/shaders.md "Integer textures and images through float declarations keep their
// bits"). Undefined in Vulkan; on NVIDIA's driver (the original console's own GPU family) the view of the image's format is bound and the shader sees the integer bits, as Apple's GPUs
// do. Elsewhere such a binding reads as unbound, as before.
// EglantinePS5 (DM_VK_TEX_INT_FLOAT, live, default 1): with RADV too, for sampled textures (never shader images). Its compiler gives an image
// instruction's bits on as they are whatever type the shader declared (ACO looks at the type only to gather on GFX8 and older), and the
// descriptor's format, which is the texture's own, decides what the hardware returns. nvn_recompile_texint.inc says what it is for
int vka_tex_int_float(void) { return V.driver_id == VK_DRIVER_ID_MESA_RADV && VKA_ENV("DM_VK_TEX_INT_FLOAT", 1) > 0; }
static int int_as_float(int storage, int id) {
    if (V.driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY) return 1;
    if (storage || !vka_tex_int_float()) return 0;
    static _Atomic unsigned n; const unsigned k = atomic_fetch_add_explicit(&n, 1, memory_order_relaxed) + 1;
    if (!(k & (k - 1))) VLOG("integer textures sampled through a float declaration, their bits kept (DM_VK_TEX_INT_FLOAT): %u lookups so far, now texture ID %d", k, id);
    return 1;
}
VkImageView vka_tex_id_view(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout) {
    if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
    return id_view(&g_fb0, id, cb, dim, storage, NULL, NULL, NULL);
}
static int in_fb(const fbset *F, const vka_img *im) { for (int i = 0; i < F->n; i++) if (F->im[i] == im) return 1; return 0; }   // (a view of a pass's own target is cut to its other levels: view_of)
// Texture ID id stands for an image the open pass draws into (any level): a draw sampling it after a game barrier inside the pass needs the pass ended first (vka_draw.c
// bar_hazard). An ID whose image is not made yet is not one (the pass's attachments were made when it opened; make_images ends the pass for a new one anyway)
static int id_in_pass(const fbset *F, int id) {
    if (!F->n || id <= 0) return 0;
    TMU_LOCK();
    int r = 0;
    if (id < g_ntreg && g_treg[id].t.serial) { smap_ent *e = map_get(g_treg[id].t.serial); r = e && e->im && in_fb(F, e->im); }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
int vka_tex_id_in_pass(int id) { return id_in_pass(&g_fb0, id); }
// EglantinePS5 (DM_VK_FB_LOOP, vka_draw.c fb_loop_find): the view texture ID id samples image im through starts at the image's level lv and has one of the layers l0+nl. One
// that starts at a finer level does not read lv (view_of cuts it to the levels below the attached one), one that starts at a coarser level neither. Any recording thread
int vka_tex_id_reads_level(int id, const vka_img *im, uint32_t lv, uint32_t l0, uint32_t nl) {
    if (id <= 0) return 0;
    TMU_LOCK();
    int r = 0;
    if (id < g_ntreg && g_treg[id].t.serial) {
        const treg_ent *e = &g_treg[id]; const smap_ent *m = map_get(e->t.serial);
        if (m && m->im == im) {
            const view_t *v = e->has_v ? &e->v : NULL;
            const uint32_t b = v && v->set_levels ? v->base_level : 0, a = v && v->set_layers ? v->min_layer : 0;
            uint32_t n = v && v->set_layers && v->nlayers ? v->nlayers : UINT32_MAX - a;
            const int tgt = v && v->set_target ? v->target : e->t.d.target;
            if ((tgt == NVN_TEXTURE_TARGET_CUBEMAP || tgt == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) && n < 6) n = 6;   // (as view_of)
            const uint32_t b0 = b > im->base ? b - im->base : 0, bn = v && v->set_levels && v->nlevels ? b + v->nlevels : UINT32_MAX;   // (bn: the texture level after its last)
            r = (b0 == lv || (b0 < lv && lv + im->base < bn && vka_mip_loop(im))) && a < l0 + nl && l0 < a + n;   // (the second: a level in the view's middle, DM_VK_MIP_CHAIN_LOOP)
        }
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// (EglantinePS5: fbep, tgt, infb at the end, zero in the entries the older initializers make: "Null views and pass targets in the memo" below; 64 bytes an entry)
typedef struct { int id; uint8_t dim; uint32_t ver, gen, vepoch, pfin; uint64_t uid; vka_img *im; VkImageView v; uint64_t ser; uint32_t fbep; int16_t tgt; uint8_t infb; } vmemo;   // (EglantinePS5: pfin, ser: vm_recheck_log)
// (EglantinePS5: 32768 entries with a multiplicative hash, was 8192 at id * 7 + dim: a racing game's race binds 4,000+ texture IDs and missed ~150 times a frame
// with no texture changed, ids sharing slots; a miss takes the table lock and the image's view list)
enum { VM_BITS = 15 };
// (EglantinePS5: the sampler memo 4096 entries with a multiplicative hash, was 512 at id & 511: sampler IDs reach 16384)
enum { SM_BITS = 12 };
// EglantinePS5 (DM_VK_TEX_MEMO_SUM, read once, default 1; 0: off): a summary of the generation log's steps (lo, hi] for vm_recheck_log, this recording thread's own:
// a Bloom filter of the images (uid) and serials (ser) those steps name, and whether any names a serial. Each step is read once into it (with the log's sequence check,
// as vm_recheck_log reads it), instead of once by every entry that re-checks itself: g_tgen steps ~1,700 times a second in a racing game's race (~28 a frame), so
// nearly every texture binding re-checked its entry against ~28 steps (vm_recheck_log 1.5-1.7 % of the replay thread and of each DM_VK_PAR worker in a 2P race-start
// profile, bench-dp1-2p). An entry whose generation is at or after lo, with hi the generation now, holds by the summary when neither its image nor (with any serial
// step) its serial is in the filter: the steps since its generation are among (lo, hi], so none names them, which is what the log walk checks. Else (a filter hit, an
// entry older than lo, a step not readable yet) the walk decides as before. Two summaries, the second begun when the first covers half its most steps (vs_max) and
// taking its place when it covers them all, so entries up to half of them old stay covered
// EglantinePS5 (DM_VK_TEX_MEMO_SUM_STEPS, read once, default 512; 128: as before): the steps a summary covers. An adventure game's village steps
// g_tgen ~157 times a frame (its textures finalized and its targets made anew), so a binding used once a frame was 157 steps old at its
// re-check and no summary of 128 steps (the second begun at 64) reached back to it: the log walk decided, 157 steps of four atomic loads,
// ~890 times a frame. With 512 the entries up to 256 steps old are covered, which is as far as vm_recheck_log goes (GLOG_N / 2). The filter
// is 16,384 bits (was 2,048) for the four times as many names: at most 2,048 of them set. DM_VK_TEX_MEMO_SUM=2: check, an entry the summary
// clears is walked as well; a step that names it is counted, told (the first 8) and the entry re-checked under the lock, as the walk alone
// would have had it
enum { VS_WORDS = 256, VS_BITS = 14, VS_MAX_MOST = 512 };   // (two bits a name)
typedef struct { uint32_t lo, hi; int valid, anyser; uint64_t b[VS_WORDS]; } vka_vsum;
// EglantinePS5: the memos of one recording thread (a draw instance: vka_draw.c's, or its second instance on a worker thread, vka_draw_i1.c)
typedef struct vka_tmemo { fbset *fb; uint64_t hit, rehit, relog, miss_gen, miss_other, sumhit, nullhit, passhit, miss_slot; vka_vsum vs[2]; vmemo vm[1u << VM_BITS]; struct { int id; uint32_t ver; VkSampler s; } sm[1u << SM_BITS]; } vka_tmemo;
static vka_tmemo g_tm0 = {.fb = &g_fb0}, g_tm1 = {.fb = &g_fb1}, g_tm2 = {.fb = &g_fb2}, g_tm3 = {.fb = &g_fb3};
struct vka_tmemo *const vka_tmemo_i1 = &g_tm1, *const vka_tmemo_i2 = &g_tm2, *const vka_tmemo_i3 = &g_tm3;
// The fourth worker's (DM_VK_PAR_W4): 2.2 MB, made when that worker is (vka_exec.c pw_ready1, before its thread starts), so a game that never calls for it has none
struct vka_tmemo *vka_tmemo_i4; static _Atomic(vka_tmemo *) g_tm4;
int vka_tmemo_i4_make(void) {
    if (vka_tmemo_i4) return 1;
    vka_tmemo *M = calloc(1, sizeof *M); if (!M) return 0;
    M->fb = &g_fb4; vka_tmemo_i4 = M; atomic_store_explicit(&g_tm4, M, memory_order_release);
    return 1;
}
static void vm_stats_take(uint64_t s[8]) {   // (EglantinePS5: the memos' counts, from the VRAM line's thread: a count a recording thread adds meanwhile may be lost)
    vka_tmemo *const all[5] = {&g_tm0, &g_tm1, &g_tm2, &g_tm3, atomic_load_explicit(&g_tm4, memory_order_acquire)};
    for (int k = 0; k < 8; k++) s[k] = 0;
    for (int i = 0; i < 5; i++) { vka_tmemo *M = all[i]; if (!M) continue;
        s[0] += M->hit; s[1] += M->rehit; s[2] += M->relog; s[3] += M->miss_gen; s[4] += M->miss_other; s[5] += M->nullhit; s[6] += M->passhit; s[7] += M->miss_slot;
        M->hit = M->rehit = M->relog = M->miss_gen = M->miss_other = M->nullhit = M->passhit = M->miss_slot = 0; }
}
static uint64_t vm_sum_total(void) {   // (the same thread: the re-checks the summaries cleared so far, DM_VK_TEX_MEMO_SUM)
    vka_tmemo *const all[5] = {&g_tm0, &g_tm1, &g_tm2, &g_tm3, atomic_load_explicit(&g_tm4, memory_order_acquire)}; uint64_t n = 0;
    for (int i = 0; i < 5; i++) if (all[i]) n += all[i]->sumhit;
    return n;
}
void vka_tex_feedback_m(vka_tmemo *M, vka_img *const *ims, const uint32_t *levels, int n) { fb_set(M->fb, ims, levels, n); }
int vka_tex_id_in_pass_m(vka_tmemo *M, int id) { return id_in_pass(M->fb, id); }
// EglantinePS5 (DM_VK_TEX_MEMO_HASH, read once, default 1; 0 = as before): where a binding's entry lies. The hash was id * 0x9E3779B1 + dim * 0x9E3779B9: two multipliers
// 8 apart, so the slot was that of id + dim, and two bindings of neighbouring IDs whose shapes make up the difference (ID 108 as a 2D texture, dim 1, and 100 as a
// 2D array, dim 9) always shared one, each putting the other out at every draw. A digging game, whose materials bind both kinds from one run of IDs, missed 15 % of its
// lookups at any number of draws (run 420: 5,600 a frame at 10,600 draws; a racing game and an adventure game 0.6-1.4 %), each miss the whole lookup, several times under the
// texture table's lock, which every recording thread wants. The shape now goes above the ID's 20 bits before the multiply, and a slot has two ways (an even entry and the one
// after it): the entry that is the binding's, else the one to write over, taken in turn. Only the place changes: an entry answers by the same checks (vm_valid)
static inline unsigned vm_hash(int id, uint8_t dim) { return (unsigned)((((uint64_t)(uint32_t)id | (uint64_t)dim << 20) * 0x9E3779B97F4A7C15ull) >> (64 - VM_BITS)); }
static int vm_hash_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_TEX_MEMO_HASH", 1) != 0; return v; }
static inline vmemo *vm_slot_m(vka_tmemo *M, int id, uint8_t dim) {
    if (!vm_hash_on()) return &M->vm[((uint32_t)id * 2654435761u + (uint32_t)dim * 0x9E3779B9u) >> (32 - VM_BITS)];
    vmemo *const a = &M->vm[vm_hash(id, dim) & ~1u];
    if (a->id == id && a->dim == dim) return a;
    if (a[1].id == id && a[1].dim == dim) return a + 1;
    return !a->im ? a : !a[1].im ? a + 1 : a + (M->miss_other & 1);
}
static inline int vm_valid(const vmemo *m, int id, uint8_t dim) {   // the entry is the ID's as it is now (vm_hit without the open pass's targets)
    // EglantinePS5: a registration or release still queued (g_rq_pending) used to fail every hit, so with ~90 registrations a frame the recording threads took the
    // table lock for most bindings (4P with the DM_VK_PAR workers: ~20 ms a frame waiting there). The queue now bumps the ID's version (a registration) or the
    // generation (a release) as it queues, so an entry still hits only when nothing queued touches it (DM_VK_TEX_MEMO_PENDING=1: the old test as well)
    static int pend = -1; if (pend < 0) pend = VKA_ENV("DM_VK_TEX_MEMO_PENDING", 0) != 0;
    return m->id == id && m->dim == dim && g_tver && !(pend && atomic_load_explicit(&g_rq_pending, memory_order_acquire)) && m->ver == atomic_load_explicit(&g_tver[id], memory_order_acquire) && m->gen == atomic_load_explicit(&g_tgen, memory_order_acquire);
}
// ---------- EglantinePS5: null views and pass targets in the memo ----------
// Two kinds of binding never had an entry, so each took the whole lookup at every draw that bound it (the pending check's table lock, then id_view: the table lock for
// the registration's copy, the pool's liveness, vka_tex_get's table lock, view_of, and for a view vka_view's table lock; on the console each lock is two calls into
// the system library and each __thread variable on the way a call of __emutls_get_address):
// - DM_VK_TEX_MEMO_NULL (read once, default 1; 0: as before): a sampled binding whose texture has an image but no view of the shader's shape, by the shape alone
//   (view_of's 3D and cube tests: a 2D texture in a 3D or cube slot; a digging game's materials keep a 1x1 2D texture in their volume slot, vka_draw.c
//   stage_writes). Those tests read the binding's dim, the registration's view (the ID's version) and what an image keeps for its life or remakes under a new view
//   epoch (its target, size, layers, samples), all of which an entry's validity already covers, so the entry holds the null answer as it holds a view: v is
//   VK_NULL_HANDLE, im the image. The other null answers (no image, a level or layer range outside the image, a class or sample-count mismatch, a view the driver
//   refused) are not kept. A hit answers *scaled 0, as the lookup does for no view. tgt: the NVN target vka_tex_id_target answers for the ID (the registration's),
//   for stage_writes' unbound-binding note, which took the table lock once more a draw (vka_tex_id_target_rec_m)
// - DM_VK_TEX_MEMO_PASS (read once, default 1; 0: as before): a texture whose image is a target of the open pass (a depth buffer sampled while bound, a mip chain
//   drawn level by level). Its view depends on the pass's set (view_of cuts it below the attached level), so an entry made without the set could not answer inside
//   the pass and none was made there. An entry made there is now kept with the set's count (infb, fbep: fb_set counts every set) and answers only while that very
//   set stands, in place of the "not a target" test (vm_fb_ok); every other check is the same. The pass's end or the next pass makes a new set, and the entry misses
static int vm_null_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_TEX_MEMO_NULL", 1) != 0; return v; }
static int vm_pass_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_TEX_MEMO_PASS", 1) != 0; return v; }
// The entry's view is the one view_of would make under the open pass's set: an entry made of a target of the pass it was made in, while that set stands; any other
// while its image is not among the set's targets (as before)
static inline int vm_fb_ok(const fbset *F, const vmemo *m) { return m->infb ? m->fbep == F->ep : !in_fb(F, m->im); }
static inline void vm_count(vka_tmemo *M, const vmemo *m) { if (!m->v) M->nullhit++; if (m->infb) M->passhit++; }
static inline int vm_hit(const fbset *F, const vmemo *m, int id, uint8_t dim) { return vm_valid(m, id, dim) && vm_fb_ok(F, m); }
static inline void vm_used(vka_img *im) { uint64_t tk = g_tick; if (im->used != tk) im->used = tk; use_stamp(im); }   // (a store only when it changes: the image's line stays shared)
// EglantinePS5: only the global generation moved (any texture or image went: ~1,700 times a second in a racing game's race, 3/4 of the misses): the entry m
// (its ID, dim and version matching, its image set) holds still when the ID's texture maps to the same image, which is the image the entry was made from (its uid)
// with the same views (vepoch), its pool alive. A cheap check under the table lock instead of the whole lookup; on success the entry takes the generation read
// before the lock, and *scaled (when not NULL) the image's (DM_VK_TEX_MEMO_RECHECK=0: off)
// EglantinePS5 (DM_VK_TEX_MEMO_LOG, default 1): vm_recheck without the table lock, from the generation log (tgen_bump): every step since the entry's generation was
// about another image than the entry's (uid) and another serial than its ID's (ser; 0: not known, then a serial's step fails it), and no pool was finalized since
// (pfin: a pool's death, treg_dead / pdead, is seen under the lock only). Its image is then still mapped by the ID's serial and alive: each step that drops a mapping to
// it, lets a reference of it go or makes its views again names it (the image is let go only after its last mapping and reference, and then after the GPU's fence).
// Its fields are read as vm_hit reads them. 0: a step concerns it, the log no longer holds the steps since (more than GLOG_N / 2), a slot was being written, a queued
// registration with DM_VK_TEX_MEMO_PENDING=1, or its image is a target of the open pass: the locked re-check decides
static inline void vs_add(vka_vsum *v, uint64_t x) {
    const uint64_t h = x * 0x9E3779B97F4A7C15ull; const unsigned a = (unsigned)(h >> (64 - VS_BITS)), b = (unsigned)(h >> (64 - 2 * VS_BITS)) & ((1u << VS_BITS) - 1);
    v->b[a >> 6] |= 1ull << (a & 63); v->b[b >> 6] |= 1ull << (b & 63);
}
static inline int vs_has(const vka_vsum *v, uint64_t x) {
    const uint64_t h = x * 0x9E3779B97F4A7C15ull; const unsigned a = (unsigned)(h >> (64 - VS_BITS)), b = (unsigned)(h >> (64 - 2 * VS_BITS)) & ((1u << VS_BITS) - 1);
    return (v->b[a >> 6] >> (a & 63) & 1) && (v->b[b >> 6] >> (b & 63) & 1);
}
static inline void vs_start(vka_vsum *v, uint32_t at) { v->lo = v->hi = at; v->valid = 1; v->anyser = 0; memset(v->b, 0, sizeof v->b); }
// The steps after v's hi up to cur read into it, each as vm_recheck_log reads a step (its slot's generation before and after); 0: a step not readable (being written,
// or written over: the summary stays at the step before it, and the walk decides)
static int vs_extend(vka_vsum *v, uint32_t cur) {
    while (v->hi != cur) {
        const uint32_t g = v->hi + 1; glog_ent *e = &g_glog[g & (GLOG_N - 1)];
        if (atomic_load_explicit(&e->gen, memory_order_acquire) != g) return 0;
        const uint64_t u = atomic_load_explicit(&e->uid, memory_order_relaxed), s = atomic_load_explicit(&e->ser, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&e->gen, memory_order_relaxed) != g) return 0;
        vs_add(v, u); if (s) { vs_add(v, s); v->anyser = 1; }
        v->hi = g;
    }
    return 1;
}
static int vs_on(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_TEX_MEMO_SUM", 1); if (v < 0) v = 0; } return v; }   // (2: check)
static uint32_t vs_max(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_TEX_MEMO_SUM_STEPS", 512); v = v < 16 ? 16 : v > VS_MAX_MOST ? VS_MAX_MOST : v; } return (uint32_t)v; }
// 1: no step in (m->gen, cur] names m's image, or (any step naming a serial) its serial, by M's summaries; 0: not known so (the log walk decides)
static int vs_clear(vka_tmemo *M, const vmemo *m, uint32_t cur) {
    vka_vsum *v0 = &M->vs[0], *v1 = &M->vs[1];
    if (!v0->valid || cur - v0->hi > GLOG_N / 2) { vs_start(v0, cur); v1->valid = 0; return 0; }   // (first use, or the log went past: begun again at cur)
    if (!vs_extend(v0, cur)) return 0;
    if (v1->valid && !vs_extend(v1, cur)) return 0;
    const uint32_t most = vs_max();
    if (cur - v0->lo >= most && v1->valid) { *v0 = *v1; v1->valid = 0; }
    if (!v1->valid && cur - v0->lo >= most / 2) vs_start(v1, cur);
    // the summary with the fewest steps that covers (m->gen, cur]
    const vka_vsum *v = v1->valid && m->gen - v1->lo <= cur - v1->lo ? v1 : m->gen - v0->lo <= cur - v0->lo ? v0 : NULL;
    if (!v) return 0;
    if (vs_has(v, m->uid)) return 0;
    if (v->anyser && (!m->ser || vs_has(v, m->ser))) return 0;
    return 1;
}
static int vm_recheck_log(vka_tmemo *M, vmemo *m, int *scaled) {
    if (!VKA_ENV("DM_VK_TEX_MEMO_LOG", 1)) return 0;
    if (VKA_ENV("DM_VK_TEX_MEMO_PENDING", 0) && atomic_load_explicit(&g_rq_pending, memory_order_acquire)) return 0;
    const uint32_t cur = atomic_load_explicit(&g_tgen, memory_order_acquire), d = cur - m->gen;
    if (!d || d > GLOG_N / 2 || (uint32_t)nvn_pool_fin() != m->pfin) return 0;
    const int sum = vs_on() && vs_clear(M, m, cur);   // (EglantinePS5, DM_VK_TEX_MEMO_SUM: the walk below answered by the summary)
    if (sum) M->sumhit++;
    if (!sum || __builtin_expect(vs_on() >= 2, 0)) for (uint32_t k = 1; k <= d; k++) {
        const uint32_t g = m->gen + k; glog_ent *e = &g_glog[g & (GLOG_N - 1)];   // (not const: C11 atomic loads take a non-const object in older clang)
        if (atomic_load_explicit(&e->gen, memory_order_acquire) != g) return 0;   // (a step written over meanwhile: no answer, in the check too)
        const uint64_t u = atomic_load_explicit(&e->uid, memory_order_relaxed), s = atomic_load_explicit(&e->ser, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&e->gen, memory_order_relaxed) != g) return 0;
        if (u == m->uid || (s && (!m->ser || s == m->ser))) {
            static _Atomic int bad; if (sum && atomic_fetch_add(&bad, 1) < 8)
                VRED("texture memo check (DM_VK_TEX_MEMO_SUM=2): the summary cleared texture ID %d (image %llu, serial %llu) over %u steps and step %u names it: re-checked under the lock", m->id, (unsigned long long)m->uid, (unsigned long long)m->ser, d, k);
            return 0; }
    }
    vka_img *im = m->im;
    if (im->uid != m->uid || im->vepoch != m->vepoch || im->pdead || !vm_fb_ok(M->fb, m)) return 0;
    m->gen = cur; vm_used(im); if (scaled) *scaled = im->scaled;
    M->relog++;
    return 1;
}
static int vm_recheck(vka_tmemo *M, vmemo *m, int id, int *scaled) {
    static int recheck = -1; if (recheck < 0) recheck = VKA_ENV("DM_VK_TEX_MEMO_RECHECK", 1);
    if (!recheck) return 0;
    if (vm_recheck_log(M, m, scaled)) return 1;
    int ok = 0; uint32_t gen = atomic_load_explicit(&g_tgen, memory_order_acquire), pfin = (uint32_t)nvn_pool_fin();
    TMU_LOCK();
    if (id < g_ntreg && g_treg[id].t.serial && m->ver == atomic_load_explicit(&g_tver[id], memory_order_acquire)) {   // (registrations applied by TMU_LOCK)
        smap_ent *e = map_get(g_treg[id].t.serial);
        ok = e && e->im == m->im && m->im->uid == m->uid && m->im->vepoch == m->vepoch && vm_fb_ok(M->fb, m) && !m->im->pdead && !treg_dead(id, &g_treg[id]);
        if (ok) { m->gen = gen; m->pfin = pfin; m->ser = g_treg[id].t.serial; vm_used(m->im); if (scaled) *scaled = m->im->scaled; }
    }
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
// vka_tex_id_view for the recording thread (one thread at a time: the replay worker, or the submitting thread inline), with the memo; storage images take the full path
VkImageView vka_tex_id_view_rec_m(vka_tmemo *M, int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled);
VkImageView vka_tex_id_view_rec(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled) { return vka_tex_id_view_rec_m(&g_tm0, id, cb, dim, storage, layout, scaled); }
VkImageView vka_tex_id_view_rec_m(vka_tmemo *M, int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled) {
    if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
    *scaled = 0;
    vka_img *im = NULL;
    if (storage || id <= 0 || id >= (1 << 20) || !VKA_ENV("DM_VK_TEX_MEMO", 1)) { VkImageView v = id_view(M->fb, id, cb, dim, storage, &im, NULL, NULL); *scaled = v && im && im->scaled; return v; }
    vmemo *m = vm_slot_m(M, id, dim);
    if (vm_hit(M->fb, m, id, dim)) { M->hit++; vm_count(M, m); vm_used(m->im); *scaled = m->v ? m->im->scaled : 0;   // (EglantinePS5: a null view's entry answers 0, as the lookup does)
        if (__builtin_expect(atomic_load_explicit(&vka_tas_live, memory_order_relaxed) > 0, 0) && m->im->tas == 1) tas_ph();   // (EglantinePS5, DM_VK_TEX_ASYNC)
        return m->v; }
    // Only the global generation moved, perhaps: vm_recheck
    // (EglantinePS5: not when the entry's image is a target of the open pass: vm_recheck fails on that, after the table lock; the pass's set is this thread's own)
    if (m->id == id && m->dim == dim && m->im && g_tver && m->ver == atomic_load_explicit(&g_tver[id], memory_order_acquire)) {
        if (vm_fb_ok(M->fb, m) && vm_recheck(M, m, id, scaled)) { M->hit++; M->rehit++; vm_count(M, m); if (!m->v) *scaled = 0;   // (EglantinePS5: a null view's entry)
            if (__builtin_expect(atomic_load_explicit(&vka_tas_live, memory_order_relaxed) > 0, 0) && m->im->tas == 1) tas_ph();   // (EglantinePS5, DM_VK_TEX_ASYNC)
            return m->v; }
        M->miss_gen++;
    } else { M->miss_other++; if (m->im && (m->id != id || m->dim != dim)) M->miss_slot++; }   // (EglantinePS5: miss_slot: another binding's entry lies in its place)
    uint32_t gen = atomic_load_explicit(&g_tgen, memory_order_acquire), ver = g_tver ? atomic_load_explicit(&g_tver[id], memory_order_acquire) : 0, pfin = (uint32_t)nvn_pool_fin();
    uint64_t ser = 0; idv_x x = {0, -1}; const uint32_t ep = M->fb->ep;
    VkImageView v = id_view(M->fb, id, cb, dim, 0, &im, &ser, &x);
    // (EglantinePS5, DM_VK_ASTC_ASYNC: not kept when the image's first decoded level moved since view_of read it for v (adef_pump on the replay thread, this lookup on a
    // worker): the entry would hold the view of its small levels under the new view epoch. The epoch is read before that test: an entry kept has the old one, and misses)
    // (EglantinePS5, "Null views and pass targets in the memo": a null view by the shape alone is kept too, im being set then (id_view gives the image before view_of);
    // and an entry of a target of the open pass, with the set's count, read before the lookup: a set made meanwhile keeps nothing)
    if (im && g_tver && (v || (x.shape && vm_null_on()))) {
        const int infb = in_fb(M->fb, im);
        if (!infb || (vm_pass_on() && M->fb->ep == ep)) { const uint32_t ve = im->vepoch;
            if (im->alv == t_view_alv) { *m = (vmemo){id, dim, ver, gen, ve, pfin, im->uid, im, v, ser}; m->fbep = ep; m->infb = (uint8_t)infb; m->tgt = (int16_t)(x.tgt >= 0 && x.tgt < 32767 ? x.tgt : -1); } } }
    *scaled = v && im && im->scaled;
    return v;
}
// EglantinePS5: the entry that answered a binding's pending check (vm_hit, or vm_recheck's success: the entry is the ID's and its image is not a target of the open pass)
static inline void vm_tref(vka_tref *t, const vka_tmemo *M, const vmemo *m) { *t = (vka_tref){m, m->im, m->gen, M->fb->ep, 1}; }
int vka_tex_id_pending_rec_tm(vka_tmemo *M, int id, uint8_t dim, vka_tref *t);
int vka_tex_id_pending_rec_m(vka_tmemo *M, int id, uint8_t dim) { return vka_tex_id_pending_rec_tm(M, id, dim, NULL); }
int vka_tex_id_pending_rec_tm(vka_tmemo *M, int id, uint8_t dim, vka_tref *t) {   // 0 at once when the memo holds the ID (its image was made)
    if (t) t->ok = 0;
    if (id > 0 && id < (1 << 20) && VKA_ENV("DM_VK_TEX_MEMO", 1)) {
        vmemo *m = vm_slot_m(M, id, dim);
        // EglantinePS5: an entry that holds whose image is a target of the open pass (it misses for its view, vm_hit) holds for this too: the ID's image was made.
        // Was vka_tex_id_pending's table lock a binding of such a texture each draw
        if (vm_valid(m, id, dim)) { if (t && vm_fb_ok(M->fb, m)) vm_tref(t, M, m); return 0; }   // (EglantinePS5: vm_fb_ok, an entry made of a target of this pass answers the view lookup too)
        // EglantinePS5: only the generation moved: vm_recheck here (the entry then hits in the view lookup that follows, vka_tex_id_view_rec_m) instead of the table
        // lock here and again there. Its success means the ID's texture maps to an image: not pending
        if (m->id == id && m->dim == dim && m->im && g_tver && m->ver == atomic_load_explicit(&g_tver[id], memory_order_acquire) && m->gen != atomic_load_explicit(&g_tgen, memory_order_acquire)
            && vm_recheck(M, m, id, NULL)) { M->rehit++; if (t) vm_tref(t, M, m); return 0; }
    }
    return vka_tex_id_pending(id);
}
int vka_tex_id_pending_rec(int id, uint8_t dim) { return vka_tex_id_pending_rec_m(&g_tm0, id, dim); }
int vka_tex_id_pending_rec_t(int id, uint8_t dim, vka_tref *t) { return vka_tex_id_pending_rec_tm(&g_tm0, id, dim, t); }
// EglantinePS5: a binding's view from the entry its pending check found (make_images, then stage_writes: was the memo lookup twice a texture binding a draw). The entry
// still answers when vm_hit would: it holds the same image at the same generation and version (no texture or image went, nothing was registered, since; the uploads and
// image swaps between the two bump the generation) and the open pass's set is the one the check saw (fbep: rp_begin's new pass), or its image is not among its targets.
// Else the lookup as before (vka_tex_id_view_rec_m)
VkImageView vka_tex_id_view_rec_tm(vka_tmemo *M, const vka_tref *t, int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled);
VkImageView vka_tex_id_view_rec_t(const vka_tref *t, int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled) { return vka_tex_id_view_rec_tm(&g_tm0, t, id, cb, dim, storage, layout, scaled); }
VkImageView vka_tex_id_view_rec_tm(vka_tmemo *M, const vka_tref *t, int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled) {
    if (t && t->ok && !storage) {
        const vmemo *m = t->m;
        // (EglantinePS5: an entry made of a target of its pass holds while that pass's set stands, vm_fb_ok; a null view's entry answers *scaled 0, as the lookup does)
        if (m->im == t->im && m->gen == t->gen && vm_valid(m, id, dim) && (m->infb ? m->fbep == M->fb->ep : (t->fbep == M->fb->ep || !in_fb(M->fb, m->im)))) {
            if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
            M->hit++; vm_count(M, m); vm_used(m->im); *scaled = m->v ? m->im->scaled : 0;
            if (__builtin_expect(atomic_load_explicit(&vka_tas_live, memory_order_relaxed) > 0, 0) && m->im->tas == 1) tas_ph();   // (EglantinePS5, DM_VK_TEX_ASYNC)
            return m->v;
        }
    }
    return vka_tex_id_view_rec_m(M, id, cb, dim, storage, layout, scaled);
}
// EglantinePS5 (DM_VK_TEX_MEMO_NULL): vka_tex_id_target for the recording thread's unbound-binding note (vka_draw.c stage_writes: asked for every binding without a
// view, at every draw, under the table lock). From the binding's entry when it holds a null view and is the ID's as it is now (vm_valid: the registration the
// target was read from, id_view); else the lookup as before
int vka_tex_id_target_rec_m(vka_tmemo *M, int id, uint8_t dim);
int vka_tex_id_target_rec(int id, uint8_t dim) { return vka_tex_id_target_rec_m(&g_tm0, id, dim); }
int vka_tex_id_target_rec_m(vka_tmemo *M, int id, uint8_t dim) {
    if (id > 0 && id < (1 << 20) && vm_null_on()) { const vmemo *m = vm_slot_m(M, id, dim); if (m->im && !m->v && m->tgt >= 0 && vm_valid(m, id, dim)) return m->tgt; }
    return vka_tex_id_target(id);
}
// EglantinePS5 (DM_VK_2D_AS_3D, read once, default 1; 0: zeros as before): a 2D texture bound where the shader samples a 3D one, sampled as the console does: the
// GPU reads the texture by its own header, the coordinate the 2D texture lacks ignored. A party game's lit materials sample a 1x1 RGBA8 2D texture in their
// 3D slot (binding 261) and multiply their lighting by it: read as zeros, its board, characters and title were black but for emissive parts. The 2D texture's storage is
// made a 3D image of depth 1 (the same block-linear bytes: a block depth of one GOB), a twin under its own serial (serial | VKA_SERIAL_AS3D) that its dirty tracking keeps
// up to date and its release takes with it. NULL when the layouts differ, or the texture is not a single-sampled 2D one with storage. A texture the GPU drew into is read
// as its storage holds it
VkImageView vka_tex_id_view_3d(int id, VkCommandBuffer cb, uint8_t dim, VkImageLayout *layout) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_2D_AS_3D", 1) != 0;
    if (!on || (dim & DMSH_VK_DIM_MASK) != 2 || (dim & DMSH_VK_DIM_MS) || id <= 0 || id >= (1 << 20)) return VK_NULL_HANDLE;
    TMU_LOCK();
    if (id >= g_ntreg || !g_treg[id].t.serial) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    treg_ent e = g_treg[id];
    pthread_mutex_unlock(&g_tmu);
    if (e.t.d.target != NVN_TEXTURE_TARGET_2D || e.t.d.samples > 1 || !e.t.mem || (e.t.serial & VKA_SERIAL_AS3D)) return VK_NULL_HANDLE;
    treg_ent e3 = e;
    e3.t.serial = e.t.serial | VKA_SERIAL_AS3D; e3.t.d.target = NVN_TEXTURE_TARGET_3D; e3.t.d.depth = 1;
    e3.v.set_target = 0; e3.v.set_layers = 0;
    nvn_tex_layout(&e3.t.d, &e3.t.L);
    if (e3.t.L.size != e.t.L.size || e3.t.L.tileH != e.t.L.tileH || e3.t.L.tileD) return VK_NULL_HANDLE;   // (not the same bytes as a 3D texture)
    {   // (diagnosis: once a twin, what its 2D texture's storage holds and whether the GPU drew the 2D image, whose content the storage then does not hold)
        TMU_LOCK(); const smap_ent *te = map_get(e3.t.serial), *se = map_get(e.t.serial); const int fresh = !te, gpu = se && se->im ? se->im->gpu_owned : -1; pthread_mutex_unlock(&g_tmu);
        static _Atomic int said;
        if (fresh && atomic_fetch_add(&said, 1) < 16) {
            uint8_t b[16] = {0}; const void *at = nvn_direct_readable((uint64_t)(uintptr_t)e.t.mem); if (at) memcpy(b, at, sizeof b);
            VLOG("3D twin of texture ID %d (serial %llu, %ux%u format %#x): its storage starts %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x%s; its 2D image %s", id, (unsigned long long)e.t.serial,
                 e.t.d.width, e.t.d.height, e.t.d.format, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15], at ? "" : " (not readable)",
                 gpu < 0 ? "not made yet" : gpu ? "was drawn by the GPU: the twin, made from storage, may not hold its content" : "holds its storage's content");
        }
    }
    nvn_pool_use(1); g_first_sampled = 1; t_adef_samp = 1;
    vka_img *im = treg_dead(id, &e) ? NULL : vka_tex_get(&e3.t, cb);
    t_adef_samp = 0; g_first_sampled = 0; nvn_pool_use(0);
    if (!im || im->samples > 1 || !(im->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return VK_NULL_HANDLE;
    const int want = dim & DMSH_VK_DIM_SINT ? 2 : dim & DMSH_VK_DIM_UINT ? 1 : 0, have = im->f.kind == 1 ? 1 : im->f.kind == 2 ? 2 : 0;
    if (want != have && !(im->f.kind >= 3 && want == 0) && !(want == 0 && int_as_float(0, id))) return VK_NULL_HANDLE;
    if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
    return view_of(g_tm0.fb, &e3, im, VK_IMAGE_VIEW_TYPE_3D, 0, NULL);
}
// EglantinePS5 (DM_VK_TEX_MEMO_INPASS, read once, default 1; 0: vka_tex_id_in_pass_m, the table lock): vka_tex_id_in_pass for a draw's texture bindings after a game
// barrier taken inside the pass (vka_draw.c bar_hazard: every texture binding of every draw of the pass from then on took the table lock). An entry that is the ID's
// as it is now (vm_valid) names the image the ID's texture maps to, which is what the locked lookup finds: the answer is whether that image is in the pass's set
// (an entry made of a target of this very set says so itself). No such entry (a buffer texture, a binding not looked up yet): the lookup as before
int vka_tex_id_in_pass_rec_m(vka_tmemo *M, int id, uint8_t dim);
int vka_tex_id_in_pass_rec(int id, uint8_t dim) { return vka_tex_id_in_pass_rec_m(&g_tm0, id, dim); }
int vka_tex_id_in_pass_rec_m(vka_tmemo *M, int id, uint8_t dim) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_TEX_MEMO_INPASS", 1) != 0;
    const fbset *F = M->fb;
    if (!F->n || id <= 0) return 0;   // (id_in_pass's own first test)
    if (on && id < (1 << 20)) { const vmemo *m = vm_slot_m(M, id, dim); if (m->im && vm_valid(m, id, dim)) return (m->infb && m->fbep == F->ep) || in_fb(F, m->im); }
    return id_in_pass(F, id);
}
// EglantinePS5 (DM_VK_DRAW_PF, vka_draw_pf.h): the lines the lookups above and below read for a binding, asked for ahead: the pair of memo entries of (id, dim)
// (vm_slot_m: 64 bytes each, on up to three lines), the ID's version word, the sampler's memo entry and version word; and an image's line that vm_used and the
// callers read. Nothing is read here but the tables' addresses: an ID out of range asks for nothing
void vka_tex_pf_m(vka_tmemo *M, int id, uint8_t dim, int sid);
void vka_tex_pf(int id, uint8_t dim, int sid) { vka_tex_pf_m(&g_tm0, id, dim, sid); }
void vka_tex_pf_m(vka_tmemo *M, int id, uint8_t dim, int sid) {
    if (!M) return;
    if (id > 0 && id < (1 << 20)) {
        const char *const a = vm_hash_on() ? (const char *)&M->vm[vm_hash(id, dim) & ~1u] : (const char *)&M->vm[((uint32_t)id * 2654435761u + (uint32_t)dim * 0x9E3779B9u) >> (32 - VM_BITS)];
        __builtin_prefetch(a); __builtin_prefetch(a + 64); __builtin_prefetch(a + 2 * sizeof(vmemo) - 1);
        if (g_tver) __builtin_prefetch(&g_tver[id]);
    }
    if (sid > 0 && sid < 4096 * 4) { __builtin_prefetch(&M->sm[((uint32_t)sid * 2654435761u) >> (32 - SM_BITS)]); if (g_sver) __builtin_prefetch(&g_sver[sid]); }
}
void vka_tex_pf_im(const void *im) { const vka_img *const i = im; __builtin_prefetch(&i->used); __builtin_prefetch(&i->ufence); }
VkSampler vka_samp_id_rec_m(vka_tmemo *M, int id);
VkSampler vka_samp_id_rec(int id) { return vka_samp_id_rec_m(&g_tm0, id); }
VkSampler vka_samp_id_rec_m(vka_tmemo *M, int id) {
    if (id <= 0 || id >= 4096 * 4 || !g_sver || !VKA_ENV("DM_VK_TEX_MEMO", 1)) return vka_samp_id(id);
    uint32_t ver = atomic_load_explicit(&g_sver[id], memory_order_acquire);
    typeof(M->sm[0]) *m = &M->sm[((uint32_t)id * 2654435761u) >> (32 - SM_BITS)];
    if (m->id == id && m->ver == ver && m->s) return m->s;
    VkSampler sp = vka_samp_id(id);
    m->id = id; m->ver = ver; m->s = sp;
    return sp;
}
static int vka_id_refmt(vka_img *im, const vka_fmt *f, int img) { TMU_LOCK(); const int r = refmt_need(im, f, img); pthread_mutex_unlock(&g_tmu); return r; }   // (EglantinePS5)
static VkImageView id_view(const fbset *F, int id, VkCommandBuffer cb, uint8_t dim, int storage, vka_img **imo, uint64_t *sero, idv_x *x) {   // (sero: the ID's serial, EglantinePS5; x: idv_x, NULL = not asked)
    TMU_LOCK();
    if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    treg_ent e = g_treg[id];
    if (sero) *sero = e.t.serial;
    if (x) x->tgt = e.has_v && e.v.set_target ? e.v.target : e.t.d.target;   // (EglantinePS5: vka_tex_id_target's answer, from the same registration)
    if (storage && VKA_ENV("DM_VK_IMG_UPGRADE", 1) && img_flag_wanted(e.t.d.format)) e.t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // bound to an image slot: image intent (img_storage_upgrade)
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(1); g_first_sampled = !storage; t_adef_samp = !storage; vka_img *im = treg_dead(id, &e) ? NULL : vka_tex_get(&e.t, cb); t_adef_samp = 0; g_first_sampled = 0; nvn_pool_use(0);
    if (!im) return VK_NULL_HANDLE;
    if (!storage && im->ast == 1 && !im->aprio) im->aprio = 1;   // (EglantinePS5, DM_VK_ASTC_ASYNC: a draw binds it: decoded before the ones only the pool table names)
    if (g_tlflag && g_tlflag[id]) {   // (made at its first use: its slot in the pool table is written at the next submission)
        TMU_LOCK();
        if (g_tlflag[id]) { g_tlflag[id] = 0; g_tl_pending--; g_tl_first_use++; dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id); }
        pthread_mutex_unlock(&g_tmu);
    }
    // EglantinePS5 (DM_VK_VIEW_REMAKE): the image made again when its format list lacks the view's format. First of all, so that what vka_tex_id_pending said is done here
    { const int uvf = e.has_v && e.v.set_format ? e.v.format : e.t.d.format; vka_fmt uf;
      if (__builtin_expect(uvf != im->d.format || e.img, 0) && im->f.kind <= 2 && vka_fmt_of(uvf, &uf) && uf.kind <= 2 && vka_id_refmt(im, &uf, storage || e.img)) vka_tex_refmt(im, &uf, cb); }
    int vt = dim_view_type(dim);
    if (vt < 0) return VK_NULL_HANDLE;
    if (((dim & DMSH_VK_DIM_MS) != 0) != (im->samples > 1)) return VK_NULL_HANDLE;
    if (storage && (im->m.z || !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT))) vka_par_quiesce("a shader image");   // (EglantinePS5, DM_VK_IMG_PIN: before img_own / img_storage_upgrade below)
    if (storage && im->scaled) vka_tex_unscale(im, cb, "a shader image");   // (vka_tex_id_storage_pending ended the pass)
    if (storage && im->m.z) { TMU_LOCK(); img_own(im, cb); pthread_mutex_unlock(&g_tmu); }   // (a shader image: memory of its own before the draw writes it; vka_tex_id_storage_pending ended the pass)
    if (!storage && im->m.size >= big_min()) { TMU_LOCK(); im->nsamp++; pthread_mutex_unlock(&g_tmu); }   // (DM_VK_BIGIMG_MB: bound for sampling)
    if (storage && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { TMU_LOCK(); int ok = img_storage_upgrade(im, cb); pthread_mutex_unlock(&g_tmu); if (!ok) return VK_NULL_HANDLE; }
    // Bound as a shader image: the GPU writes it (nvn_mtl.m mtl_tex_gpu_owned: ShaderWrite usage), so its storage is no longer its content. Without this a CPU write near a
    // tracked image's pages re-uploaded stale storage over what a compute pass wrote (a digging game's 1x1 R16F texture, re-uploaded in the level)
    // EglantinePS5 (DM_VK_LINEAR_RO, live, default 1; 0: written, as before): a linear texture the shader only loads from (storage 2) is not written: its image stays its storage's
    // content, uploaded again after a CPU write, and no copy back puts an older image over what the CPU writes meanwhile
    if (storage == 1 || (storage && !((im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) && VKA_ENV("DM_VK_LINEAR_RO", 1)))) vka_img_written(im);
    if (!storage && !(im->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return VK_NULL_HANDLE;
    // The sampled type must be the image format's class (float / sint / uint): another class is undefined in Vulkan
    // Lichii: the class of the format the view takes (view_of: the texture view's or the texture's), as the console reads it: an R32UI view of an RGBA8 image is uint
    // (an adventure game's lighting writes its RGBA8 and R11G11B10F targets as R32UI shader images). A view format outside the image's format list falls back to the image's own (vka_view)
    vka_fmt vf; int vkind = im->f.kind;
    if (vka_fmt_of(e.has_v && e.v.set_format ? e.v.format : e.t.d.format, &vf) && vf.kind != im->f.kind && vf.kind <= 2 && im->f.kind <= 2) {
        TMU_LOCK();
        if (img_lists(im, vf.vk)) vkind = vf.kind; else view_unlisted(im, vf.vk);   // (unlisted: unbound in this run; the pair is learned for the next images)
        pthread_mutex_unlock(&g_tmu);
    }
    int want = dim & DMSH_VK_DIM_SINT ? 2 : dim & DMSH_VK_DIM_UINT ? 1 : 0, have = vkind == 1 ? 1 : vkind == 2 ? 2 : 0;
    if (want != have && !(vkind >= 3 && want == 0) && !(want == 0 && int_as_float(storage, id))) return VK_NULL_HANDLE;
    if (imo) *imo = im;
    if (!storage && im->tas == 1) tas_ph();   // (EglantinePS5, DM_VK_TEX_ASYNC: its placeholder sampled)
    return view_of(F, &e, im, vt, storage, x ? &x->shape : NULL);
}
vka_img *vka_tex_id_img(int id, VkCommandBuffer cb) {   // the image of texture ID id (DM_VK_NANSCAN), NULL = none
    TMU_LOCK();
    if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) { pthread_mutex_unlock(&g_tmu); return NULL; }
    treg_ent e = g_treg[id];
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(1); vka_img *im = treg_dead(id, &e) ? NULL : vka_tex_get(&e.t, cb); nvn_pool_use(0);
    return im;
}
// EglantinePS5 (DM_VK_PASS_DUMP): the first level and layer of texture ID id's view
void vka_tex_id_sub(int id, uint32_t *lv, uint32_t *l0) {
    *lv = *l0 = 0;
    TMU_LOCK();
    if (id > 0 && id < g_ntreg && g_treg[id].has_v) { const view_t *v = &g_treg[id].v; if (v->set_levels) *lv = v->base_level; if (v->set_layers) *l0 = v->min_layer; }
    pthread_mutex_unlock(&g_tmu);
}
// DM_VK_NANSCAN_DUMP: level 0 of texture ID id as its storage holds it now (deswizzled), written to DM_TEMP as nan-now-<serial>.blk
void vka_tex_id_dump(int id) {
    TMU_LOCK();
    if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) { pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = g_treg[id];
    pthread_mutex_unlock(&g_tmu);
    vka_fmt f; if (!e.t.mem || !vka_fmt_of(e.t.d.format, &f)) return;
    uint32_t bx = (e.t.d.width + f.bw - 1) / f.bw, by = (e.t.d.height + f.bh - 1) / f.bh; size_t pitch = (size_t)bx * f.bpb, n = pitch * by;
    uint8_t *buf = malloc(n); if (!buf) return;
    nvn_pool_use(1); int bad = treg_dead(id, &e) || (e.t.pool && !nvn_pool_live(e.t.pool, NULL, NULL)) || mtl_deswizzle_guest(&e.t, 0, 0, buf, pitch); nvn_pool_use(0);   // (a finalized pool's storage is not read; EglantinePS5: through the backing)
    if (!bad) {
        char fn[512]; snprintf(fn, sizeof fn, "%s/nan-now-%llu.blk", getenv("DM_TEMP") ? getenv("DM_TEMP") : "/data/local/tmp", (unsigned long long)e.t.serial);
        FILE *fo = fopen(fn, "wb"); if (fo) { fwrite(buf, 1, n, fo); fclose(fo); VLOG("NaN scan: texture ID %d serial %llu storage %p (pool flags %#x, layout %d): level 0 as it is now written to %s", id, (unsigned long long)e.t.serial, (void *)e.t.mem, pool_flags(e.t.pool), e.t.has_layout, fn); }
    }
    free(buf);
}
// DM_VK_NANSCAN: texture ID id's storage now against its last upload: changed with the tracker's knowledge (re-uploaded at the next submission) or without it (a missed write)
void vka_tex_id_check(int id) {
    nvn_pool_use(1); TMU_LOCK();
    if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) { pthread_mutex_unlock(&g_tmu); nvn_pool_use(0); return; }
    smap_ent *e = map_get(g_treg[id].t.serial); vka_img *im = e ? e->im : NULL;
    if (im && im->track && !im->gpu_owned && im->mem && im->hash && !img_pool_dead(im)) {
        uint64_t h = mem_hash_g(im->mem, im->L.size); int dirty = nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp);
        static _Atomic int n; if (h != im->hash && atomic_fetch_add(&n, 1) < 32) { char why[600]; nvn_dirty_debug(im->span, im->mem, im->L.size, im->stamp, why, sizeof why);
            {   // the mapping's protection as the kernel has it (diagnostic)
                FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t a = (uintptr_t)im->mem;
                while (f && fgets(ln, sizeof ln, f)) { unsigned long lo, hi; if (sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) { size_t k = strlen(why); ln[strcspn(ln, "\n")] = 0; snprintf(why + k, sizeof why - k, "; maps: %s", ln); break; } }
                if (f) fclose(f);
            }
            VLOG("NaN scan: texture ID %d serial %llu storage %p+%#llx changed since its upload; the dirty tracker %s: %s", id, (unsigned long long)im->serial, (const void *)im->mem, (unsigned long long)im->L.size, dirty ? "knows (re-upload pending)" : "MISSED it", why); }
    }
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
}
// What texture ID id is, for a report: its texture, the registration's view and the image (or why there is none)
void vka_tex_id_desc(int id, char *b, size_t n) {
    TMU_LOCK();
    if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) { snprintf(b, n, "not registered"); pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = g_treg[id]; smap_ent *m = map_get(e.t.serial); vka_img *im = m ? m->im : NULL;
    pthread_mutex_unlock(&g_tmu);
    const view_t *v = e.has_v ? &e.v : NULL;
    snprintf(b, n, "serial %llu target %d format %#x %ux%ux%u levels %u flags %#x%s; view target %d layers %u+%u format %#x; image %s %ux%ux%u layers %u usage %#x",
             (unsigned long long)e.t.serial, e.t.d.target, e.t.d.format, e.t.d.width, e.t.d.height, e.t.d.depth, e.t.d.levels, e.t.d.flags, e.img ? " (image slot)" : "",
             v && v->set_target ? v->target : -1, v && v->set_layers ? v->min_layer : 0, v && v->set_layers ? v->nlayers : 0, v && v->set_format ? v->format : 0,
             im ? "made" : m ? "refused" : "not made", im ? im->w : 0, im ? im->h : 0, im ? im->depth : 0, im ? im->layers : 0, im ? im->usage : 0);
}
// EglantinePS5 (DM_VK_PASS_DUMP_ALL): texture ID id's image, for a texture that shows something else than it should
void vka_tex_id_state(int id, char *b, size_t n) {
    TMU_LOCK();
    if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) { snprintf(b, n, "no texture"); pthread_mutex_unlock(&g_tmu); return; }
    smap_ent *m = map_get(g_treg[id].t.serial); const vka_img *im = m ? m->im : NULL;
    if (!im) snprintf(b, n, "NO IMAGE, texture pool finalized %d", treg_dead(id, &g_treg[id]));
    else snprintf(b, n, "image of serial %llu%s (format %#x, VkFormat %d), first content recorded %d, put off %d, whole uploads %d, levels ready from %u (asynchronous decode %d), left out at the top %u, starts at %u, "
                  "GPU-written %d, sparse residency %d, storage gone %d, finalized texture's %d, looks at its storage left %u (%u of the places empty), made %.1f s ago, used %.1f s ago",
                  (unsigned long long)im->serial, im->serial != g_treg[id].t.serial ? " (ANOTHER TEXTURE'S)" : "", im->d.format, (int)im->f.vk, im->inited, im->tas, im->upok, im->alv, im->ast, im->base, im->vmin,
                  im->gpu_owned, im->rs != NULL, im->pdead, im->orphan, im->lw_n, im->lw_empty, (double)(g_tick - im->born) / 240.0, (double)(g_tick - im->used) / 240.0);
    pthread_mutex_unlock(&g_tmu);
}
// EglantinePS5 (diagnosis, DM_VK_DRAW_TRACE_FULL): what texture ID id's storage holds now (at most 4 MiB of it) and where its image's content came from
// EglantinePS5 (DM_VK_PASS_DUMP_BYTES=<KiB>, live, default 0; with DM_VK_PASS_DUMP_ALL): a block-compressed texture of the dumped frame of at most so many KiB of storage: its
// blocks counted (zero ones; of ASTC those invalid or HDR, which the decoder makes transparent black too) and its storage in hex as it lies in guest memory (block-linear), so
// that they can be decoded off the console. 4 MiB a dump. An older sports game's "Select User": the player's portrait has blocks that are clear
void vka_tex_id_bytes(int id) {
    static int live; static uint64_t room; if (live != vka_pd_live) { live = vka_pd_live; room = 4u << 20; }
    const int kb = VKA_ENV("DM_VK_PASS_DUMP_BYTES", 0); if (kb <= 0) return;
    TMU_LOCK();
    if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) { pthread_mutex_unlock(&g_tmu); return; }
    const treg_ent e = g_treg[id];
    pthread_mutex_unlock(&g_tmu);
    vka_fmt f = {0}; const uint64_t size = e.t.L.size; const int as = e.t.d.format >= 0x79 && e.t.d.format <= 0x94;
    if (!size || size > (uint64_t)kb << 10 || size > room || !e.t.mem || !vka_fmt_of(e.t.d.format, &f) || !(as || compressed(&f))) return;
    static const uint8_t abw[14] = {4, 5, 5, 6, 6, 8, 8, 8, 10, 10, 10, 10, 12, 12}, abh[14] = {4, 4, 5, 5, 6, 5, 6, 8, 5, 6, 8, 10, 10, 12};
    uint8_t *p = malloc(size); if (!p) return;
    int sp = 0; nvn_pool_use(1);
    const int rd = !treg_dead(id, &e) && !(e.t.pool && !nvn_pool_live(e.t.pool, NULL, &sp)) && !sp;
    const uint64_t miss = rd ? dm_guest_read_mapped(p, (uintptr_t)e.t.mem, size) : 0;
    nvn_pool_use(0);
    if (!rd) { free(p); return; }
    room -= size;
    const uint32_t bb = as ? 16 : f.bpb; uint64_t zero = 0; static const uint8_t z[16];
    for (uint64_t o = 0; o + bb <= size; o += bb) zero += !memcmp(p + o, z, bb);
    uint64_t c[AS_N] = {0}; const unsigned k = (unsigned)(e.t.d.format - 0x79) % 14u; if (as) astc_count(c, p, size, abw[k], abh[k]);
    vka_pd_log("pass dump:   T%d bytes: serial %llu format %#x %dx%d levels %d, %llu bytes at %#llx, packaged block height byte + 1: %d (0: automatic), %llu pages not mapped: %llu blocks of %u bytes, %llu zero; ASTC: invalid %llu, HDR %llu, void extent %llu, "
               "1 partition %llu, with two planes %llu, 2 / 3 / 4 partitions %llu / %llu / %llu, partitions with two planes %llu", id, (unsigned long long)e.t.serial, e.t.d.format, (int)e.t.d.width, (int)e.t.d.height, (int)e.t.d.levels,
               (unsigned long long)size, (unsigned long long)(uintptr_t)e.t.mem, e.t.d.pkg_block_h, (unsigned long long)miss, (unsigned long long)(size / bb), bb, (unsigned long long)zero, (unsigned long long)c[AS_BAD], (unsigned long long)c[AS_HDR],
               (unsigned long long)c[AS_VOID], (unsigned long long)c[AS_1P], (unsigned long long)c[AS_1P_DUAL], (unsigned long long)c[AS_2P], (unsigned long long)c[AS_3P], (unsigned long long)c[AS_4P], (unsigned long long)c[AS_MULTI_DUAL]);
    static const char hx[] = "0123456789abcdef";
    for (uint64_t o = 0; o < size; o += 1024) {   // (lines of zeros left out)
        char ln[2049]; const uint64_t m = size - o < 1024 ? size - o : 1024; int any = 0;
        for (uint64_t i = 0; i < m; i++) { const uint8_t v = p[o + i]; any |= v; ln[2 * i] = hx[v >> 4]; ln[2 * i + 1] = hx[v & 15]; }
        ln[2 * m] = 0; if (any) vka_pd_log("pass dump:   T%d +%#llx %s", id, (unsigned long long)o, ln);
    }
    free(p);
}
void vka_tex_id_content(int id, char *b, size_t n) {
    static const char *const modes[] = {"zeros", "storage, once", "storage, tracked", "sparse storage"};
    TMU_LOCK();
    if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) { snprintf(b, n, "no content"); pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = g_treg[id]; smap_ent *m = map_get(e.t.serial); vka_img *im = m ? m->im : NULL;
    const int mode = im ? im->mode & 3 : -1, gpu = im ? im->gpu_owned : 0, mem = im ? im->from_mem : 0, track = im ? im->track : 0;
    pthread_mutex_unlock(&g_tmu);
    uint64_t set = 0, first = 0, miss = 0, size = e.t.L.size < (4u << 20) ? e.t.L.size : 4u << 20; uint8_t head[16] = {0}; int sp = 0;
    nvn_pool_use(1);
    const int rd = e.t.mem && !treg_dead(id, &e) && !(e.t.pool && !nvn_pool_live(e.t.pool, NULL, &sp)) && !sp;
    for (uint64_t o = 0; rd && o < size; o += 4096) {
        uint8_t pg[4096]; const size_t k = size - o < sizeof pg ? (size_t)(size - o) : sizeof pg;
        // (page by page through the guest's and the virtual pools' page tables, a page with nothing mapped as zeros and counted: g_read copies what is not the arena's in place,
        // and with DM_VK_VPOOL_ALIAS=0 a virtual pool's range has nothing mapped at its own addresses: a team shooter ended there, run 373)
        miss += dm_guest_read_mapped(pg, (uintptr_t)e.t.mem + o, k);
        for (size_t i = 0; i < k; i++) if (pg[i] && !set++) { first = o + i; const size_t at = i & ~(size_t)15; memcpy(head, pg + at, k - at < 16 ? k - at : 16); }
    }
    nvn_pool_use(0);
    int o = snprintf(b, n, "storage %s%llu of %llu bytes set, the first at %#llx:", rd ? "" : "not read, ", (unsigned long long)set, (unsigned long long)size, (unsigned long long)first);
    for (int i = 0; i < 16 && o > 0 && (size_t)o < n; i++) o += snprintf(b + o, n - (size_t)o, " %02x", head[i]);
    if (miss && o > 0 && (size_t)o < n) o += snprintf(b + o, n - (size_t)o, "; %llu pages not mapped", (unsigned long long)miss);
    if (o > 0 && (size_t)o < n) snprintf(b + o, n - (size_t)o, "; image content: %s, GPU-written %d, from memory %d, tracked %d", mode < 0 ? "no image" : modes[mode], gpu, mem, track);
}
int vka_tex_id_one_texel(int id) {   // 1: a texture of one texel (EglantinePS5, diagnosis: DM_VK_ONES_CYCLE)
    TMU_LOCK();
    const int one = id > 0 && id < g_ntreg && g_treg[id].t.serial && g_treg[id].t.d.width == 1 && g_treg[id].t.d.height == 1;
    pthread_mutex_unlock(&g_tmu);
    return one;
}
int vka_tex_id_target(int id) {
    TMU_LOCK();
    int t = id > 0 && id < g_ntreg && g_treg[id].t.serial ? (g_treg[id].has_v && g_treg[id].v.set_target ? g_treg[id].v.target : g_treg[id].t.d.target) : -1;
    pthread_mutex_unlock(&g_tmu);
    return t;
}
// EglantinePS5 (guest-reads; g_tinfo above): both at once, without g_tmu when no registration is queued or being applied. 1 = registered (*target, *format as the
// two above answer), 0 = not
int vka_tex_id_info(int id, int *target, int *format) {
    *target = *format = -1;
    // (claim-cost) A registration still queued (g_rq_pending: the next holder of g_tmu applies it) sent the reader to g_tmu, behind the new-texture path's
    // uploads: now the queue answers, under its own lock (held by the game's thread for a copy, by treg_drain for the swap): the last registration of id
    // there, else the word. A drain setting the words (g_tinfo_seq odd: the queue's registrations, microseconds) is waited out; a word changed meanwhile, asked again
    if (VKA_ENV("DM_VK_TEX_INFO_LOCKFREE", 1) > 0 && !atomic_load_explicit(&g_tinfo_bad, memory_order_relaxed)) {
        const int queue = VKA_ENV("DM_VK_TEX_INFO_QUEUE", 1) > 0;
        for (int tries = 0; tries < 256; tries++) {
            const uint32_t s1 = atomic_load(&g_tinfo_seq);
            if (s1 & 1) {
#if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#endif
                continue;
            }
            uint64_t w = 0; int found = 0;
            const int pend = atomic_load(&g_rq_pending);
            if (pend && !queue) break;
            if (pend) pthread_mutex_lock(&g_rqmu);
            if (pend && id > 0) for (int i = g_nrq - 1; i >= 0 && !found; i--) if (g_rq[i].id == id) { w = tinfo_word(&g_rq[i].t, g_rq[i].has_v ? &g_rq[i].v : NULL); found = 1; }
            if (!found && id > 0 && id < (1 << 20)) { _Atomic uint64_t *b = atomic_load_explicit(&g_tinfo[id / TINFO_BLOCK], memory_order_acquire); if (b) w = atomic_load_explicit(&b[id % TINFO_BLOCK], memory_order_acquire); }
            if (pend) pthread_mutex_unlock(&g_rqmu);
            if (atomic_load(&g_tinfo_seq) == s1) {
                atomic_fetch_add_explicit(&g_tinfo_c[0], 1, memory_order_relaxed);
                if (pend) atomic_fetch_add_explicit(&g_tinfo_c[3], 1, memory_order_relaxed);
                if (!(w >> 63)) return 0;
                *target = (int)(uint32_t)(w >> 32 & 0x7fffffffu); *format = (int)(uint32_t)w;
                return 1;
            }
        }
    }
    const uint64_t t0 = now_ns();
    TMU_LOCK();
    const int ok = id > 0 && id < g_ntreg && g_treg[id].t.serial;
    if (ok) { *target = g_treg[id].has_v && g_treg[id].v.set_target ? g_treg[id].v.target : g_treg[id].t.d.target;
              *format = g_treg[id].has_v && g_treg[id].v.set_format ? g_treg[id].v.format : g_treg[id].t.d.format; }
    pthread_mutex_unlock(&g_tmu);
    atomic_fetch_add_explicit(&g_tinfo_c[1], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_tinfo_c[2], now_ns() - t0, memory_order_relaxed);
    return ok;
}
void vka_tex_id_info_counts(uint64_t c[4]) { for (int i = 0; i < 4; i++) c[i] = atomic_load_explicit(&g_tinfo_c[i], memory_order_relaxed); }
// Lichii: texture ID id as a texel buffer (vka_draw.c tbuf_view): a buffer texture's storage address (*addr), texel size (*texel) and bytes (*bytes: its width in texels, at most the device's
// texel buffer elements), and the Vulkan format of its NVN format (its view's) when the device makes texel buffers of it (storage: storage texel buffers, else uniform
// ones); VK_FORMAT_UNDEFINED otherwise (not registered, not a buffer texture, its pool finalized, no such format)
VkFormat vka_tex_id_buffer(int id, int storage, uint64_t *addr, uint64_t *bytes, uint32_t *texel) {
    TMU_LOCK();
    treg_ent e = id > 0 && id < g_ntreg && g_treg[id].t.serial ? g_treg[id] : (treg_ent){0};
    pthread_mutex_unlock(&g_tmu);
    if (!e.t.serial || e.t.d.target != NVN_TEXTURE_TARGET_BUFFER || !e.t.mem || treg_dead(id, &e)) return VK_FORMAT_UNDEFINED;
    int nf = e.has_v && e.v.set_format ? e.v.format : e.t.d.format, bw, bh, bpb = nvn_fmt_bpb(nf, &bw, &bh);
    VkFormat f = fmt_ent_of(nf).vk;
    static _Atomic uint32_t known[512];   // by NVN format: the format's buffer features | bit 31 once asked
    uint32_t bf = nf >= 0 && nf < 512 ? atomic_load_explicit(&known[nf], memory_order_relaxed) : 0;
    if (!(bf >> 31) && f != VK_FORMAT_UNDEFINED) {
        VkFormatProperties p; vk.vkGetPhysicalDeviceFormatProperties(V.pd, f, &p);
        bf = (uint32_t)p.bufferFeatures | 1u << 31;
        if (nf >= 0 && nf < 512) atomic_store_explicit(&known[nf], bf, memory_order_relaxed);
    }
    if (f == VK_FORMAT_UNDEFINED || bpb <= 0 || !(bf & (storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT))) return VK_FORMAT_UNDEFINED;
    uint64_t texels = e.t.d.width < V.props.limits.maxTexelBufferElements ? e.t.d.width : V.props.limits.maxTexelBufferElements;
    *addr = (uint64_t)(uintptr_t)e.t.mem; *bytes = texels * (uint64_t)bpb; *texel = (uint32_t)bpb;
    return f;
}
int vka_tex_id_storage_pending(int id) {
    TMU_LOCK();
    smap_ent *e = id > 0 && id < g_ntreg && g_treg[id].t.serial ? map_get(g_treg[id].t.serial) : NULL;
    int r = e && e->im && ((!(e->im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && storage_able(e->im) && !e->im->holds) || e->im->m.z || (e->im->scaled && !e->im->holds));   // (a zero-shared image gets memory of its own, a scaled one its own size: outside the pass too)
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// (DM_VK_CS_OVERLAP) The image that texture ID id's next binding uses, found without recording anything: 1 and *im; 0 = no image there; -1 = the binding makes one,
// or makes it again (vka_tex_id_pending; storage: vka_tex_id_storage_pending too), so which it will be is not known yet
int vka_tex_id_made(int id, int storage, const void **im) {
    if (storage && vka_tex_id_storage_pending(id)) return -1;
    TMU_LOCK();
    int r = 0;
    if (id > 0 && id < g_ntreg && g_treg[id].t.serial) {
        const smap_ent *e = map_get(g_treg[id].t.serial);
        if (!e || (e->im && refmt_id(&g_treg[id], e->im) && !treg_dead(id, &g_treg[id]))) r = -1;
        else if (e->im) { *im = e->im; r = 1; }
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
int vka_tex_id_pending(int id) {
    TMU_LOCK();
    int r = 0;
    if (id > 0 && id < g_ntreg && g_treg[id].t.serial) { const smap_ent *e = map_get(g_treg[id].t.serial); r = !e || (e->im && refmt_id(&g_treg[id], e->im) && !treg_dead(id, &g_treg[id])); }   // (EglantinePS5, DM_VK_VIEW_REMAKE: or it is made again for this ID's view)
    pthread_mutex_unlock(&g_tmu);
    return r;
}
