// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: nvn_recompile.c's translations kept across runs (vk_recompiled.bin, its use table and prune), included by nvn_recompile.c. Not part of
// NVN_RECOMPILE_STAMP (recompile_stamp.cmake): a change here (the file's handling) does not throw away every user's kept translations; a change of what
// a record holds must change RC_FILE_MAGIC (a file of another magic is started again).
// ---------- Translations kept across runs ----------
// $DM_TEMP/vk_recompiled.bin: each translation as it was first made, by its translation slot, so the next run takes it as it is
// rather than translating again with that run's first draw's state, whose SPIR-V may differ
// (another texture bound when a slot's type is read) and miss the pipeline cache.
// The file is tied to NVN_RECOMPILE_STAMP, a hash of the sources a translation depends on made at build time
// (recompile_stamp.cmake), and to the device and driver (the recompiler's profile follows them), no longer to the executable's size and
// modification time: every build started it again, so the first run after one translated every shader on the frame path. A record also
// keeps the shader's control section (rc_control) and its own constants (c1, inside the code the key hashes), so a later run makes the shader
// before the game sets it: the prewarm list's pipelines are made at boot from these (vka_rc_by_key).
// Records: magic, size of the rest, slot, the shader key and the pixel shader's per-primitive inputs it was made for, gl_depth, per-primitive outputs,
// vertex input types, the nvn_direct_shader fields, c1's size, the rc_control's size, descriptors, SPIR-V, rc_control, c1. Lichii: also "LRCS" records, the header
// alone (key set, the rest 0): a shader translated speculatively (spec_main) in an earlier run, not done again
#define RC_FILE_MAGIC 0x3643524cu   // "LRC6"
#define RC_REC_MAGIC 0x5243524cu    // "LRCR"
#define RC_SPEC_MAGIC 0x5343524cu   // "LRCS"
#include "eden_storage.h"   // EglantinePS5: here, not in nvn_recompile.c, whose hash is in the translations' stamp
typedef struct { uint32_t magic, size; uint64_t slot, key; uint32_t prim_inputs; int32_t gl_depth; uint32_t prim; uint64_t vin_types; uint32_t local[3], shared, input_mask, output_mask, ssbo_align, uses_render_area, desc_count, spirv_words, c1_len, ctl_len; } rc_rec;
static size_t rc_rec_rest(const rc_rec* r) { return (size_t)r->desc_count * sizeof(nvn_direct_shader_desc) + (size_t)r->spirv_words * 4 + r->ctl_len + r->c1_len; }
// ---------- The code left in the file (EglantinePS5; DM_RC_LEAN_KB, live, default 64; 0 = every record whole in memory for the run, as before) ----------
// Every record was read whole at the start and stayed: hundreds of MiB in a game with large compute shaders, more with every run, though a record is
// read once, when its shader is made. Now a record in memory is one of two:
//  - whole, as in the file, with its offset there after it (rc_rec_off): the small ones, until they are taken;
//  - lean (RC_LEAN_MAGIC, in memory only): the header, the offset and the control section. Those whose SPIR-V is DM_RC_LEAN_KB KiB
//    or more from the start, the others once taken. A lean one stays where it is until the teardown: shaders point into its control section.
// disk_take hands out whole ones, of its caller's own: the small one taken out of the table, or the record read from the file again
#define RC_LEAN_MAGIC 0x4c43524cu    // "LRCL"
typedef struct { rc_rec r; int64_t off; } rc_lean;   // the control section follows
_Static_assert(sizeof(rc_lean) == sizeof(rc_rec) + sizeof(int64_t), "no padding: rc_rec_control");
static int g_disk_rfd = -1;                          // (set by disk_open) the file, open to read: records are only ever appended to it
static _Atomic int64_t g_rec_bytes;                  // what the records in memory take
static int64_t rc_lean_min(void) { return (int64_t)VKA_ENV("DM_RC_LEAN_KB", 64) << 10; }
static int64_t rc_rec_off(const rc_rec* r) {
    int64_t off; memcpy(&off, (const uint8_t*)r + (r->magic == RC_LEAN_MAGIC ? sizeof *r : r->size), sizeof off); return off;
}
static void rc_rec_set_off(rc_rec* r, int64_t off) { memcpy((uint8_t*)r + (r->magic == RC_LEAN_MAGIC ? sizeof *r : r->size), &off, sizeof off); }
static size_t rc_rec_mem(const rc_rec* r) { return r->magic == RC_LEAN_MAGIC ? sizeof(rc_lean) + r->ctl_len : r->size + sizeof(int64_t); }
static const rc_control* rc_rec_control(const rc_rec* r) {
    if (r->magic == RC_LEAN_MAGIC) return (const rc_control*)((const uint8_t*)r + sizeof(rc_lean));
    return (const rc_control*)((const uint8_t*)r + sizeof *r + (size_t)r->desc_count * sizeof(nvn_direct_shader_desc) + (size_t)r->spirv_words * 4);
}
static rc_rec* rc_lean_of(const rc_rec* r) {   // a lean one of whole record r (malloc'd); NULL: no memory
    rc_lean* l = malloc(sizeof *l + r->ctl_len);
    if (!l) return NULL;
    memcpy(&l->r, r, sizeof *r); l->off = rc_rec_off(r);
    memcpy(l + 1, rc_rec_control(r), r->ctl_len);
    l->r.magic = RC_LEAN_MAGIC;
    return &l->r;
}
// The record of r (either kind) read from the file fd, whole (malloc'd); NULL: not there as r says
static rc_rec* rc_pull(int fd, const rc_rec* r) {
#ifndef _WIN32
    uint8_t* m = fd >= 0 ? malloc(r->size + sizeof(int64_t)) : NULL; const int64_t off = rc_rec_off(r); size_t got = 0;
    while (m && got < r->size) {
        const ssize_t n = pread(fd, m + got, r->size - got, (off_t)(off + (int64_t)got));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    rc_rec* w = (rc_rec*)m; const size_t past = offsetof(rc_rec, size);   // (the same header but for the magic, and the same control section)
    if (m && got == r->size && w->magic == RC_REC_MAGIC && !memcmp(m + past, (const uint8_t*)r + past, sizeof *r - past) &&
        !memcmp(rc_rec_control(w), rc_rec_control(r), r->ctl_len)) { rc_rec_set_off(w, off); return w; }
    free(m);
#else
    (void)fd; (void)r;
#endif
    static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("recompiler: the kept translation of %016llx could not be read again: made anew", (unsigned long long)r->key);
    return NULL;
}
static rc_map g_disk;      // slot -> its record, whole or lean (malloc'd)
static rc_map g_spec_done; // key -> 1: translated speculatively in an earlier run or this one
static FILE* g_disk_f; static int g_disk_state;   // 0 not opened, 1 open, -1 none
// EglantinePS5: the file only grew: every translation any run made stays, and each is read into the heap at boot (a racing game: 4,370 translations, 228 MiB,
// 13% more in a day of runs on the same course). $DM_TEMP/vk_recompiled.use keeps a run count and, by translation slot, the last run whose game drew with it
// (vka_rc_shader; the prewarm's own use does not count). At boot, once the file is over DM_RC_CACHE_MB (160 MiB), the translations not drawn with for
// DM_RC_KEEP_RUNS (30) runs are left out and the file is written again without them (they are translated again when met). A slot with no use entry counts
// as used in this run (a translation made before the table, or one whose run ended before the table was written)
#define RC_USE_MAGIC 0x5553524cu   // "LRSU"
static rc_map g_use;                 // slot -> (last run used) + 1, under g_mu
static uint32_t g_run; static char g_use_path[1024]; static unsigned g_use_new; static uint64_t g_use_saved_ns;
static void use_load(void) {
    FILE* f = fopen(g_use_path, "rb"); uint32_t h[2] = {0, 0};
    if (f && fread(h, 4, 2, f) == 2 && h[0] == RC_USE_MAGIC) {
        g_run = h[1];
        struct { uint64_t slot; uint32_t run, pad; } e;
        while (fread(&e, sizeof e, 1, f) == 1) if (e.slot) rc_put(&g_use, e.slot, (void*)(uintptr_t)((uint64_t)e.run + 1));
    }
    if (f) fclose(f);
    g_run++;
}
// ---------- The files' writes off the frame path (EglantinePS5, claim-cost; DM_RC_WRITE_THREAD, read once, default 1; 0 = on the calling thread, as before) ----------
// A translation's record was appended to vk_recompiled.bin (fwrite and fflush of up to a megabyte of SPIR-V) and the use table written whole every 20 s
// (fopen, a few dozen KiB, fclose, rename) on the thread that made or first drew with the shader, the frame path's mostly, with g_mu held, which the claims
// (vka_sa_claim), the look-ahead and the shader-ahead workers take for every stage. And a use table that could not be written (no $DM_TEMP folder: the
// cold runs' "coldtest-none/x") was tried again at every first use of a translation once 64 were new: one failing fopen each, under g_mu. Now the bytes are
// copied under g_mu and written in order by a thread of their own (vk-rcwrite, at the compile threads' priority; it writes what is queued before it leaves
// at the game's stop), and a use table that could not be written is not tried again in the run. More than RC_W_MAX_BYTES queued: written at once, as before
typedef struct rc_wjob { struct rc_wjob* next; int kind; uint32_t run; size_t n; uint8_t b[]; } rc_wjob;   // kind 0: bytes for vk_recompiled.bin; 1: the use table's entries
static const size_t RC_W_MAX_BYTES = 16u << 20;
static rc_olock g_w_mu = RC_OLOCK_INIT; static pthread_cond_t g_w_cv = PTHREAD_COND_INITIALIZER;
static rc_wjob *g_w_head, *g_w_tail; static size_t g_w_bytes; static int g_w_up;   // (under g_w_mu) the queue; its thread: 0 not started, 1 running, -1 none (written at once)
static _Atomic int g_use_fail;   // the use table could not be written: not tried again in this run
typedef struct { uint64_t slot; uint32_t run, pad; } rc_use_ent;
// EglantinePS5 (DM_RC_CACHE_MAX_MB, live, default 1024; 0: no bound, as before): DM_RC_CACHE_MB bounds nothing by itself: over it only what no run has
// drawn with for DM_RC_KEEP_RUNS runs goes, and a file of 490 MiB had nothing that old. At this size no more translations are added (they are
// made again in the next run), until old ones go. And since a file this large takes long to write again at the start, that waits until a
// quarter of it would go (DM_RC_PRUNE_MIN_MB stays the least)
static int64_t g_disk_bytes;         // (under g_mu) the file's size, with what is queued for it
static int64_t rc_cache_max(void) { return (int64_t)VKA_ENV("DM_RC_CACHE_MAX_MB", 1024) << 20; }
static int use_write(const rc_use_ent* e, size_t n, uint32_t run) {   // the use table written whole (a new file, renamed over the old): 1 = written
    char tmp[1040]; snprintf(tmp, sizeof tmp, "%s.tmp", g_use_path);
    const int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (f < 0) { atomic_store(&g_use_fail, 1); VRED("recompiler: %s not written (errno %d): not tried again in this run", tmp, errno); return 0; }
    const uint32_t h[2] = {RC_USE_MAGIC, run}; const size_t size = sizeof h + n * sizeof *e;
    uint8_t* all = malloc(size); int ok = all != NULL;   // (one write)
    if (ok) { memcpy(all, h, sizeof h); if (n) memcpy(all + sizeof h, e, n * sizeof *e); ok = eden_write_all(f, all, size, "translation_uses"); }
    free(all);
    if (close(f) || !ok || rename(tmp, g_use_path)) { remove(tmp); static int k; if (k++ < 2) VRED("recompiler: %s not written", g_use_path); return 0; }
    return 1;
}
static rc_wjob* use_snapshot(void) {   // (caller holds g_mu) the use table's entries, for use_write
    size_t n = 0; for (size_t i = 0; i < g_use.cap; i++) n += g_use.e[i].key != 0;
    rc_wjob* w = malloc(sizeof *w + n * sizeof(rc_use_ent));
    if (!w) return NULL;
    w->next = NULL; w->kind = 1; w->run = g_run; w->n = n * sizeof(rc_use_ent);
    rc_use_ent* e = (rc_use_ent*)w->b; size_t k = 0;
    for (size_t i = 0; i < g_use.cap; i++) if (g_use.e[i].key) e[k++] = (rc_use_ent){g_use.e[i].key, (uint32_t)((uintptr_t)g_use.e[i].val - 1), 0};
    return w;
}
static void rc_w_run(rc_wjob* w) {   // (no lock held: the file is this thread's or, written at once, under g_mu)
    if (w->kind == 0) { if (g_disk_f) { fflush(g_disk_f); 
        // (EglantinePS5) A record written in part is cut off again: those appended after it were never read back, and the next
        // opening cut them all off
        const off_t was = lseek(fileno(g_disk_f), 0, SEEK_END);
        if (!eden_write_all(fileno(g_disk_f), w->b, w->n, "translations") && (was < 0 || ftruncate(fileno(g_disk_f), was))) { fclose(g_disk_f); g_disk_f = NULL; } } }   // (opened to append; nothing is left in its buffer)
    else use_write((const rc_use_ent*)w->b, w->n / sizeof(rc_use_ent), w->run);
    free(w);
}
static void rc_w_wake(void) { ol_lock(&g_w_mu); pthread_cond_broadcast(&g_w_cv); ol_unlock(&g_w_mu); }
// EglantinePS5 (EDEN_QUIET_WRITES; DM_RC_WRITE_GATHER_MS, default 2000; 0 = each record by itself, as before): a cold run made its
// translations one after the other and each was a write of its own, thousands in a game's first minutes, while the storage gives every
// write ~0.96 s once it is behind, whoever's it is. The writer now waits that long after a first record (less when RC_W_GATHER_BYTES are
// queued or the game stops) and writes what has come by then at once. A run killed meanwhile loses those records only: they are translated
// again, and a record cut in two is dropped at the next opening (disk_open), as before
static const size_t RC_W_GATHER_BYTES = 4u << 20;
static uint64_t rc_w_gather_ms(void) { static int ms = -1; if (ms < 0) { ms = eden_quiet_writes() ? VKA_ENV("DM_RC_WRITE_GATHER_MS", 2000) : 0; if (ms < 0) ms = 0; } return (uint64_t)ms; }
static void rc_w_run_list(rc_wjob* w) {   // the jobs in their order, records that follow each other in one write
    while (w) {
        rc_wjob* end = w; size_t n = 0, k = 0;
        for (; end && end->kind == 0 && (!k || n + end->n <= 2 * RC_W_GATHER_BYTES); end = end->next) { n += end->n; k++; }
        rc_wjob* all = k > 1 ? malloc(sizeof *all + n) : NULL;
        if (!all) { rc_wjob* next = w->next; rc_w_run(w); w = next; continue; }   // (one record, a use table, or no memory)
        all->next = NULL; all->kind = 0; all->run = 0; all->n = 0;
        while (w != end) { rc_wjob* next = w->next; memcpy(all->b + all->n, w->b, w->n); all->n += w->n; free(w); w = next; }
        rc_w_run(all);
    }
}
static void* rc_w_main(void* arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "vk-rcwrite"); setpriority(PRIO_PROCESS, 0, 10);
    ol_lock(&g_w_mu);
    for (;;) {
        while (!g_w_head && !vka_leaving()) ol_cond_wait(&g_w_mu, &g_w_cv, NULL);
        if (!g_w_head) break;   // (leaving, with everything queued written)
        if (rc_w_gather_ms()) {
            struct timespec until; clock_gettime(CLOCK_REALTIME, &until);
            until.tv_sec += (time_t)(rc_w_gather_ms() / 1000); until.tv_nsec += (long)(rc_w_gather_ms() % 1000) * 1000000;
            if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; until.tv_sec++; }
            while (g_w_bytes < RC_W_GATHER_BYTES && !vka_leaving()) if (ol_cond_wait(&g_w_mu, &g_w_cv, &until)) break;
            rc_wjob* list = g_w_head; g_w_head = g_w_tail = NULL; g_w_bytes = 0;
            ol_unlock(&g_w_mu);
            rc_w_run_list(list);
            ol_lock(&g_w_mu);
            continue;
        }
        rc_wjob* w = g_w_head; g_w_head = w->next; if (!g_w_head) g_w_tail = NULL; g_w_bytes -= w->n;
        ol_unlock(&g_w_mu);
        rc_w_run(w);
        ol_lock(&g_w_mu);
    }
    g_w_up = -1;   // (a write after the stop is made at once)
    ol_unlock(&g_w_mu);
    return NULL;
}
// w queued for the writer (it owns w now); 0 = not queued (the caller writes it at once: rc_w_run)
static int rc_w_put(rc_wjob* w) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_RC_WRITE_THREAD", 1) > 0;
    if (!on || vka_leaving()) return 0;
    ol_lock(&g_w_mu);
    if (!g_w_up) g_w_up = vka_thread(rc_w_main, NULL, rc_w_wake) ? -1 : 1;
    const int q = g_w_up > 0 && g_w_bytes + w->n <= RC_W_MAX_BYTES;
    if (q) { w->next = NULL; if (g_w_tail) g_w_tail->next = w; else g_w_head = w; g_w_tail = w; g_w_bytes += w->n; pthread_cond_signal(&g_w_cv); }
    const int full = !q && g_w_up > 0 && rc_w_gather_ms() > 0;
    ol_unlock(&g_w_mu);
    // (EglantinePS5, EDEN_QUIET_WRITES) The queue is full: the storage is far behind. Written at once, the frame path waited for it; the
    // record is left out instead (translated again next run; a use table comes again)
    if (full) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("recompiler: %zu bytes not kept in the file: the storage is behind", w->n); free(w); return 1; }
    return q;
}
// Bytes for vk_recompiled.bin (caller holds g_mu, g_disk_f open): queued, or written at once
static void disk_append(rc_wjob* w) { if (w && !rc_w_put(w)) rc_w_run(w); }
static rc_wjob* rc_wjob_new(size_t n) { rc_wjob* w = malloc(sizeof *w + (n ? n : 1)); if (w) { w->next = NULL; w->kind = 0; w->run = 0; w->n = 0; } return w; }
static void rc_wjob_add(rc_wjob* w, const void* b, size_t n) { if (n) { memcpy(w->b + w->n, b, n); w->n += n; } }
static void use_save(void) {   // (caller holds g_mu: disk_open at boot) written at once
    rc_wjob* w = g_use_path[0] && !atomic_load(&g_use_fail) ? use_snapshot() : NULL;
    if (!w) return;
    rc_w_run(w);
    g_use_new = 0; g_use_saved_ns = now_ns();
}
static void rc_use(rc_shader* r, uint64_t slot) {   // the game draws with r (vka_rc_shader): its slot's run, saved now and then (a few dozen KiB)
    if (r->used || !g_run) return;
    r->used = 1;
    ol_lock(&g_mu);
    rc_put(&g_use, slot, (void*)(uintptr_t)((uint64_t)g_run + 1));
    rc_wjob* w = NULL;
    if (++g_use_new >= 64 && now_ns() - g_use_saved_ns > 20000000000ull && g_use_path[0] && !atomic_load_explicit(&g_use_fail, memory_order_relaxed)) {
        w = use_snapshot(); g_use_new = 0; g_use_saved_ns = now_ns();   // (tried once in 20 s at most, written or not)
    }
    ol_unlock(&g_mu);
    if (w && !rc_w_put(w)) rc_w_run(w);   // (the table's own file: written at once outside g_mu when there is no writer)
}
// The translations not drawn with for DM_RC_KEEP_RUNS runs left out when the file is over DM_RC_CACHE_MB: the file written again (a new file, renamed over the old).
// recs: the records read (each a whole record as in the file), keep[i] 0 for those left out. Caller holds g_mu
// A lean one's bytes come from the file as it was (g_disk_rfd); where each now is goes into the records, and the new file is the one read from
static int disk_rewrite(const char* path, const uint64_t stamp[2], uint8_t** recs, const uint64_t* slots, unsigned n, const uint64_t* spec, unsigned nspec, int64_t* bytes) {
    char tmp[1040]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE* f = fopen(tmp, "wb"); if (!f) return 0;
    uint32_t magic = RC_FILE_MAGIC; int ok = fwrite(&magic, 4, 1, f) == 1 && fwrite(stamp, 8, 2, f) == 2;
    for (unsigned i = 0; ok && i < nspec; i++) { rc_rec r; memset(&r, 0, sizeof r); r.magic = RC_SPEC_MAGIC; r.size = sizeof r; r.key = spec[i]; ok = fwrite(&r, sizeof r, 1, f) == 1; }
    for (unsigned i = 0; ok && i < n; i++) if (recs[i]) {
        const rc_rec* r = (const rc_rec*)recs[i]; rc_rec* w = r->magic == RC_LEAN_MAGIC ? rc_pull(g_disk_rfd, r) : NULL;
        ok = (w || r->magic != RC_LEAN_MAGIC) && fwrite(w ? w : r, 1, r->size, f) == r->size;
        free(w);
    }
    (void)slots;
    if (fclose(f) || !ok) { remove(tmp); return 0; }
    const int fd = g_disk_rfd >= 0 ? open(tmp, O_RDONLY | O_BINARY) : -1;
    if (rename(tmp, path)) { if (fd >= 0) close(fd); remove(tmp); return 0; }
    if (fd >= 0) {   // (not opened: the old file stays open and is read as before; it holds every record still)
        int64_t at = 4 + 16 + (int64_t)nspec * (int64_t)sizeof(rc_rec);
        for (unsigned i = 0; i < n; i++) if (recs[i]) { rc_rec* r = (rc_rec*)recs[i]; rc_rec_set_off(r, at); at += r->size; }
        close(g_disk_rfd); g_disk_rfd = fd;
    }
    FILE* g = fopen(path, "rb"); if (g) { fseeko(g, 0, SEEK_END); *bytes = ftello(g); fclose(g); }
    return 1;
}
// (EglantinePS5, boot time) The file's records read into tables of their own (not g_disk / g_spec_done: no lock needed), so a
// thread started before the device exists can read them (DM_RC_PRELOAD). want: the stamp the records must carry (NULL: any; the
// one found is kept in had, for disk_open to check).
typedef struct {
    int opened, header_ok;          // the file opened; its magic right (and, with want, its stamp)
    int cut_short;                  // (EglantinePS5) not read to its end for want of memory or by a read error: nothing is cut off or written again
    uint64_t had[2];
    rc_map disk, spec;              // slot -> record (malloc'd), key -> 1
    uint8_t** rv; uint64_t* rs; unsigned nrec; uint64_t* sk; unsigned nsk;   // the records in file order (left-out older records NULL), for the prune
    int64_t good, end; unsigned n, ns;
    int rfd;                        // the file open to read, + 1 (0: not: every record is whole and stays)
    uint64_t ns_read;               // the read's time
} rc_loaded;
static void rc_loaded_free(rc_loaded* L) {   // (the records themselves too: for a file that is not taken)
    for (size_t i = 0; i < L->disk.cap; i++) if (L->disk.e[i].key) free(L->disk.e[i].val);
    free(L->disk.e); free(L->spec.e); free(L->rv); free(L->rs); free(L->sk);
    if (L->rfd) close(L->rfd - 1);
    memset(L, 0, sizeof *L);
}
static void rc_read_file(const char* path, const uint64_t* want, rc_loaded* L) {
    memset(L, 0, sizeof *L);
    const uint64_t t0 = now_ns();
    FILE* f = fopen(path, "rb");
    if (!f) return;
    L->opened = 1;
#ifndef _WIN32
    if (rc_lean_min() > 0) L->rfd = open(path, O_RDONLY | O_BINARY) + 1;
#endif
    // (EglantinePS5, boot time: DM_RC_READ_BUF_KB, default 8192; 0 = libc's buffer, as before) The file is read record by record (header,
    // then the rest), ~3,500 records of ~50 KiB: with libc's small buffer every record took its own reads, ~0.6 ms each on the console
    // (3552 translations read in 2155 ms, bench-bp1-1p), and the guest thread whose NVN call opened it first ('Prepare Thread', on core 0)
    // held its core meanwhile: the game's main thread waited 795 ms to be scheduled. Read in large pieces now.
    const size_t rbuf_size = (size_t)VKA_ENV("DM_RC_READ_BUF_KB", 8192) << 10;
    char* rbuf = rbuf_size ? malloc(rbuf_size) : NULL;
    if (rbuf) setvbuf(f, rbuf, _IOFBF, rbuf_size);
    unsigned caprec = 0, capsk = 0; int pool = 0;
    uint32_t magic = 0;
    if (fread(&magic, 4, 1, f) == 1 && magic == RC_FILE_MAGIC && fread(L->had, 8, 2, f) == 2 && (!want || (L->had[0] == want[0] && L->had[1] == want[1]))) {
        L->header_ok = 1;
        rc_rec r; L->good = ftello(f);
        while (fread(&r, sizeof r, 1, f) == 1 && (r.magic == RC_REC_MAGIC || r.magic == RC_SPEC_MAGIC)) {
            if (r.magic == RC_SPEC_MAGIC) { if (r.size != sizeof r) break;
                if (!r.key) { free(L->spec.e); L->spec = (rc_map){0}; L->ns = L->nsk = 0; L->good = ftello(f); continue; }   // (vka_rc_spec_void)
                rc_put(&L->spec, rc_key(r.key), (void*)1); L->ns++; L->good = ftello(f);
                if (L->nsk == capsk) { capsk = capsk ? capsk * 2 : 1024; uint64_t* x = realloc(L->sk, capsk * sizeof *L->sk); if (!x) { L->cut_short = 1; break; } L->sk = x; } L->sk[L->nsk++] = r.key; continue; }
            size_t rest = rc_rec_rest(&r);
            if (r.size != sizeof r + rest) break;
            uint8_t* m = malloc(sizeof r + rest + sizeof(int64_t)); if (!m) { L->cut_short = 1; break; }
            memcpy(m, &r, sizeof r);
            if (fread(m + sizeof r, 1, rest, f) != rest) { if (ferror(f)) L->cut_short = 1; free(m); break; }
            if (r.ctl_len < sizeof(rc_control) || rc_control_bytes(rc_rec_control((const rc_rec*)m)) != r.ctl_len) { free(m); break; }
            // (Lichii: by the slot of its depth mode: records written before the mode was part of the slot have the key's own in r.slot)
            const uint64_t sl = rc_translation_slot(r.key, r.prim_inputs, (int)rc_rec_control((const rc_rec*)m)->stage, r.gl_depth, r.vin_types);
            rc_ent* old = rc_find(&L->disk, sl);
            if (old) { for (unsigned k = 0; k < L->nrec; k++) if (L->rv[k] == old->val) { L->rv[k] = NULL; break; } free(old->val); }   // (a later record of the slot replaces it)
            if (L->nrec == caprec) { caprec = caprec ? caprec * 2 : 1024; uint8_t** x = realloc(L->rv, caprec * sizeof *L->rv); uint64_t* y = realloc(L->rs, caprec * sizeof *L->rs);
                if (x) L->rv = x; if (y) L->rs = y; if (!x || !y) { L->cut_short = 1; free(m); if (old) old->val = NULL; break; } }
            if (!pool) {   // (EglantinePS5, DM_VK_TEX_POOL_AHEAD: a kept shader reads the texture pool by index, as rc_bind tells of one translated now)
                const nvn_direct_shader_desc* const d = (const nvn_direct_shader_desc*)(m + sizeof r);
                for (uint32_t k = 0; k < r.desc_count && !pool; k++) pool = d[k].pool != 0;
                if (pool) vka_tex_pool_expect();
            }
            rc_rec_set_off((rc_rec*)m, L->good);
            if (L->rfd && (int64_t)r.spirv_words * 4 >= rc_lean_min()) { uint8_t* const l = (uint8_t*)rc_lean_of((const rc_rec*)m); if (l) { free(m); m = l; } }
            rc_put(&L->disk, sl, m);
            L->rv[L->nrec] = m; L->rs[L->nrec++] = sl;
            L->n++; L->good = ftello(f);
        }
        // A run killed while it appended a record leaves part of one at the end: cut there (disk_open), or this run's records would follow it and never be read
        // (EglantinePS5) Not when it was memory or the storage that failed: what follows is good, and was cut off for good
        if (ferror(f)) L->cut_short = 1;
        if (L->cut_short) { L->end = L->good; VRED("recompiler: %s read in part (no memory, or a read error): the rest is left as it is", path); }
        else { fseeko(f, 0, SEEK_END); L->end = ftello(f); }
    }
    fclose(f);
    free(rbuf);   // (the buffer only for this read)
    L->ns_read = now_ns() - t0;
}

// (EglantinePS5, boot time: DM_RC_PRELOAD, default 1; 0 = read by the first user, as before) The file read on a thread of its own as soon as the
// game's cache folder is known (nvn_direct_rc_preload, from System::Load through Core::NvnHook::PreloadCaches), not by the first NVN call that
// needs it, inline on that guest thread with its core held (bench-bp1-1p: 'Prepare Thread' on core 0, the main thread 795 ms late). disk_open
// takes the tables once the read is done, waiting for the rest of it if it is not (never a half-read table); with another stamp (an older build's
// or another device's file) or another folder they are let go and the file handled as before. No file: nothing is read, nothing is kept.
static pthread_mutex_t g_pre_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pre_cv = PTHREAD_COND_INITIALIZER;
static int g_pre_state;             // 0 none, 1 reading, 2 done (under g_pre_mu)
static char g_pre_path[1024];
static rc_loaded g_pre;
static uint64_t g_pre_t0, g_pre_t1;
static void* rc_preload_main(void* arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "vk-rcpreload");
    rc_loaded L; rc_read_file(g_pre_path, NULL, &L);
    pthread_mutex_lock(&g_pre_mu);
    g_pre = L; g_pre_state = 2; g_pre_t1 = now_ns();
    pthread_cond_broadcast(&g_pre_cv);
    pthread_mutex_unlock(&g_pre_mu);
    return NULL;
}
void nvn_direct_rc_preload(const char* dir) {
    if (!dir || !*dir || VKA_ENV("DM_RC_PRELOAD", 1) <= 0 || VKA_ENV("DM_RC_DISK", 1) <= 0) return;
    pthread_mutex_lock(&g_pre_mu);
    if (g_pre_state == 0) {
        snprintf(g_pre_path, sizeof g_pre_path, "%s/vk_recompiled.bin", dir);
        FILE* probe = fopen(g_pre_path, "rb");   // (none yet, a cold start: no thread, nothing to wait for)
        if (probe) {
            fclose(probe);
            pthread_t th; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
            g_pre_t0 = now_ns();
            if (pthread_create(&th, &a, rc_preload_main, NULL) == 0) g_pre_state = 1;
            pthread_attr_destroy(&a);
        }
    }
    pthread_mutex_unlock(&g_pre_mu);
}
// The preloaded tables of path, once read (waited for meanwhile; *waited the time), else 0 (none started, or another file's: let go)
static int rc_preload_take(const char* path, rc_loaded* out, uint64_t* waited) {
    *waited = 0;
    pthread_mutex_lock(&g_pre_mu);
    if (g_pre_state == 0) { pthread_mutex_unlock(&g_pre_mu); return 0; }
    const uint64_t t = now_ns();
    while (g_pre_state == 1) pthread_cond_wait(&g_pre_cv, &g_pre_mu);
    *waited = now_ns() - t;
    rc_loaded L = g_pre; memset(&g_pre, 0, sizeof g_pre); g_pre_state = 3;   // (taken: a later call reads the file itself)
    const int same = strcmp(path, g_pre_path) == 0;
    pthread_mutex_unlock(&g_pre_mu);
    if (!same) { rc_loaded_free(&L); return 0; }
    *out = L;
    return 1;
}

static void disk_open(void) {
    if (g_disk_state) return;
    g_disk_state = -1;
    const uint64_t t_open = now_ns();   // (EglantinePS5, boot time: the open's time goes to its last line)
    const char* t = getenv("DM_TEMP");
    if (!t || !*t) return;
    // EglantinePS5 (DM_RC_DISK, read once, default 1; 0: the kept translations are neither read nor written, the file stays as it is). For cold runs: with the
    // pipeline caches off alone (DM_VK_PCACHE=0, MESA_SHADER_CACHE_DISABLE=1) run 388 still took 1572 translations of an earlier run, a state no player meets:
    // a shader kept that way is not translated speculatively, so nothing made its library or pipeline ahead either
    if (VKA_ENV("DM_RC_DISK", 1) <= 0) { VLOG("recompiler: kept translations off (DM_RC_DISK=0): every shader is translated in this run"); return; }
    // (and to the render scale, which RescalingPass bakes into the SPIR-V)
    // EglantinePS5: and to the switches that change translations (vk_nvn_direct_shaders.cpp), so a run with another setting
    // translates again instead of taking the kept ones (all unset: 0, the stamp as before)
    uint64_t sw = 0;
    {
        static const char *const names[] = {"EDEN_NX2_CS_WARP32", "EDEN_NX2_HMMA_STAGED", "EDEN_NX2_HMMA_UNROLL", "EDEN_NX2_HMMA_SPLIT", "EDEN_NX2_HMMA_F16", "EDEN_NX2_HMMA_BATCH",
                                            "EDEN_NX2_HMMA_QUAD", "EDEN_NX2_HMMA_BPAIR", "EDEN_NX2_HMMA_ASHARE", "EDEN_NX2_HMMA_WRAP", "EDEN_NX2_HMMA_KLOOP",
                                            "EDEN_NX2_HMMA_BPIN", "EDEN_NX2_HMMA_BLDS", "EDEN_NX2_HMMA_SPLITK", "EDEN_NX2_HMMA_SPLIT_PROGRAMS",
                                            "EDEN_NX2_HMMA_GROUP4", "EDEN_NX2_HMMA_GROUP2", "EDEN_NX2_HMMA_GROUPP", "EDEN_NVN_RAW_GLOBAL",
                                            "EDEN_NVN_GS_DEPTH", "EDEN_NVN_RAW_GLOBAL_NATIVE", "DM_VK_TEX_INT_FLOAT", "EDEN_NX2_PRED_SELECT", "EDEN_NX2_SPIRV_COMPACT"};
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
            const char *v = getenv(names[i]);
            if (!v || !*v) continue;
            // (the first six: a byte each, as before, so their stamps stay; past them there is no byte left for each, so
            // the later ones are mixed over the whole word)
            if (i < 6) sw ^= ((uint64_t)(unsigned char)v[0] + 1) << (8 * i);
            else {   // (the whole value: EDEN_NX2_HMMA_SPLIT_PROGRAMS is a list)
                uint64_t h = 0xcbf29ce484222325ull;
                for (const char *c = v; *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
                sw ^= h * (0x9E3779B97F4A7C15ull * (uint64_t)(i + 1));
            }
        }
    }
    const uint64_t stamp[2] = {NVN_RECOMPILE_STAMP, (uint64_t)V.props.vendorID << 48 ^ (uint64_t)V.props.deviceID << 32 ^ V.props.driverVersion ^
                                                    (vka_scale_on() ? ((uint64_t)vka_scale_up << 8 | vka_scale_shift) * 0x9E3779B97F4A7C15ull : 0) ^
                                                    sw * 0xC2B2AE3D27D4EB4Full};
    char path[1024]; snprintf(path, sizeof path, "%s/vk_recompiled.bin", t);
    snprintf(g_use_path, sizeof g_use_path, "%s/vk_recompiled.use", t);
    rc_loaded L; uint64_t waited = 0;
    const int preloaded = rc_preload_take(path, &L, &waited);
    if (preloaded && L.header_ok && (L.had[0] != stamp[0] || L.had[1] != stamp[1])) {   // (another build's or device's: as a file read with the stamp)
        rc_loaded_free(&L); L.opened = 1;
    }
    if (!preloaded) rc_read_file(path, stamp, &L);
    if (preloaded)
        VLOG("recompiler: %s preloaded (DM_RC_PRELOAD): started %.0f ms before the first use, read in %.0f ms on its own thread; the first use waited %.1f ms",
             path, (double)(int64_t)(t_open - g_pre_t0) / 1e6, L.ns_read / 1e6, waited / 1e6);
    unsigned n = !L.opened ? 0 : L.header_ok ? L.n : ~0u; const int f = L.opened; const int64_t good = L.good, end = L.end;
    uint8_t** rv = L.rv; uint64_t* rs = L.rs; const unsigned nrec = L.nrec; uint64_t* sk = L.sk; const unsigned nsk = L.nsk;
    const uint64_t t_records = L.ns_read;
    if (L.header_ok) g_disk_rfd = L.rfd - 1;
    else if (L.rfd) close(L.rfd - 1);
    // The tables taken (g_disk / g_spec_done are empty before the first disk_open: every user opens it first)
    if (L.header_ok) {
        if (g_disk.n == 0) { free(g_disk.e); g_disk = L.disk; L.disk = (rc_map){0}; }   // (the usual case: taken whole)
        else for (size_t i = 0; i < L.disk.cap; i++) if (L.disk.e[i].key) {
            if (!rc_find(&g_disk, L.disk.e[i].key)) { rc_put(&g_disk, L.disk.e[i].key, L.disk.e[i].val); continue; }
            for (unsigned k = 0; k < L.nrec; k++) if (L.rv[k] == L.disk.e[i].val) L.rv[k] = NULL;   // (one made already wins)
            free(L.disk.e[i].val);
        }
        for (size_t i = 0; i < L.spec.cap; i++) if (L.spec.e[i].key) rc_put(&g_spec_done, L.spec.e[i].key, (void*)1);
        if (L.ns) VLOG("recompiler: %u shaders translated speculatively in earlier runs (not done again)", L.ns);
    }
    free(L.disk.e); free(L.spec.e);
    if (f && n != ~0u && end > good) {
        VLOG("recompiler: %s ends in %lld bytes of a record not written whole (a run that ended while writing it): cut off", path, (long long)(end - good));
        if (truncate(path, good)) VRED("recompiler: %s not cut (errno %d): translations made now are not read back", path, errno);
    }
    use_load();
    if (n != ~0u && f && rv) {   // (EglantinePS5) the use table: a slot with no entry counts as used now; over the size, the long unused left out
        for (unsigned i = 0; i < nrec; i++) if (rv[i] && !rc_find(&g_use, rs[i])) rc_put(&g_use, rs[i], (void*)(uintptr_t)((uint64_t)g_run + 1));
        const int64_t cap = (int64_t)VKA_ENV("DM_RC_CACHE_MB", 160) << 20; const uint32_t keep = (uint32_t)VKA_ENV("DM_RC_KEEP_RUNS", 30);
        // EglantinePS5 (boot time, DM_RC_PRUNE_MIN_MB, default 24; 0 = as before): the prune left out whatever had aged past DM_RC_KEEP_RUNS, a few
        // translations most runs once the file was over the size, and wrote the whole file again for them at boot, before the game could start
        // (bench-nw-1p: 167 MiB written again for 3 translations of 0 MiB, the boot 10.3 s longer). Now the file is written again only once the
        // translations to leave out come to DM_RC_PRUNE_MIN_MB; until then they stay in it (and in memory) a few runs longer
        int64_t prune_min = (int64_t)VKA_ENV("DM_RC_PRUNE_MIN_MB", 24) << 20;
        if (prune_min > 0 && rc_cache_max() > 0 && prune_min < good / 4) prune_min = good / 4;
        uint64_t stale = 0; unsigned nstale = 0;
        if (cap > 0 && good > cap && prune_min > 0)
            for (unsigned i = 0; i < nrec; i++) if (rv[i]) { rc_ent* u = rc_find(&g_use, rs[i]); uint32_t last = u ? (uint32_t)((uintptr_t)u->val - 1) : g_run;
                if (g_run - last > keep) { stale += ((const rc_rec*)rv[i])->size; nstale++; } }
        if (cap > 0 && good > cap && prune_min > 0 && (int64_t)stale < prune_min && nstale)
            VLOG("recompiler: %s is %.0f MiB, over DM_RC_CACHE_MB: %u translations not drawn with for %u runs (%.1f MiB) kept until they come to %lld MiB (DM_RC_PRUNE_MIN_MB), "
                 "so the file is not written again at this boot", path, good / 1048576.0, nstale, keep, stale / 1048576.0, (long long)(prune_min >> 20));
        if (!L.cut_short && cap > 0 && good > cap && (prune_min <= 0 || (int64_t)stale >= prune_min)) {
            unsigned drop = 0; uint64_t dropped = 0;
            for (unsigned i = 0; i < nrec; i++) if (rv[i]) { rc_ent* u = rc_find(&g_use, rs[i]); uint32_t last = u ? (uint32_t)((uintptr_t)u->val - 1) : g_run;
                if (g_run - last > keep) { rc_ent* e = rc_find(&g_disk, rs[i]); if (e) e->val = NULL; dropped += ((const rc_rec*)rv[i])->size; drop++; free(rv[i]); rv[i] = NULL; u->val = (void*)(uintptr_t)1; } }
            if (drop) {
                // (the table keeps the slots of left-out records with a "never" value: dropped from it below, as rc_map has no delete)
                rc_map nu = {0}; for (size_t i = 0; i < g_use.cap; i++) if (g_use.e[i].key && (uintptr_t)g_use.e[i].val > 1) rc_put(&nu, g_use.e[i].key, g_use.e[i].val);
                free(g_use.e); g_use = nu;
                rc_map nd = {0}; for (size_t i = 0; i < g_disk.cap; i++) if (g_disk.e[i].key && g_disk.e[i].val) rc_put(&nd, g_disk.e[i].key, g_disk.e[i].val);
                free(g_disk.e); g_disk = nd; n -= drop;
                int64_t now_bytes = 0;
                if (disk_rewrite(path, stamp, rv, rs, nrec, sk, nsk, &now_bytes)) VLOG("recompiler: %s was %.0f MiB: %u translations not drawn with for %u runs left out (%.0f MiB), %.0f MiB now (DM_RC_CACHE_MB, DM_RC_KEEP_RUNS)",
                                                                                path, good / 1048576.0, drop, keep, dropped / 1048576.0, now_bytes / 1048576.0);
                else VRED("recompiler: %s not written again: the %u translations left out are in it still (read again next run)", path, drop);
            }
        }
    }
    free(rv); free(rs); free(sk);
    if (n == ~0u) { free(g_use.e); memset(&g_use, 0, sizeof g_use); }   // (another build's or device's file: started again, its uses too)
    use_save();
    if (n == ~0u || !f) {   // none yet, or another build's translations or device's: started again
        g_disk_f = fopen(path, "wb");
        if (g_disk_f) { uint32_t magic = RC_FILE_MAGIC; fwrite(&magic, 4, 1, g_disk_f); fwrite(stamp, 8, 2, g_disk_f); fflush(g_disk_f); }
        if (n == ~0u) VLOG("recompiler: %s holds another build's or device's translations: started again", path);
        n = 0;
    } else g_disk_f = fopen(path, "ab");
    if (!g_disk_f) { VRED("recompiler: %s not writable: translations are not kept", path); return; }
    g_disk_state = 1;
    fseeko(g_disk_f, 0, SEEK_END); g_disk_bytes = ftello(g_disk_f);
    int64_t mem = 0, left = 0; unsigned nl = 0;
    for (size_t i = 0; i < g_disk.cap; i++) if (g_disk.e[i].key && g_disk.e[i].val) { const rc_rec* r = g_disk.e[i].val; mem += rc_rec_mem(r); if (r->magic == RC_LEAN_MAGIC) { nl++; left += r->size; } }
    atomic_store(&g_rec_bytes, mem);
    VLOG("recompiler: of the kept translations %u (%.1f MiB) are left in the file until they are taken, %.1f MiB are in memory (DM_RC_LEAN_KB)", nl, left / 1048576.0, mem / 1048576.0);
    VLOG("recompiler: %u translations read from %s (stamp %016llx) in %.0f ms (the records %.0f ms; DM_RC_READ_BUF_KB)", n, path,
         (unsigned long long)stamp[0], (now_ns() - t_open) / 1e6, t_records / 1e6);
}
// The record of slot, whole, for a caller that holds g_make_mu: valid until the RC_HANDS-th call after this one (the mesh emulation holds three at a time);
// *control stays until the teardown. NULL: none kept, or not readable any more
enum { RC_HANDS = 4 };
static const rc_rec* disk_take(uint64_t slot, const rc_control** control) {
    static rc_rec* hand[RC_HANDS]; static unsigned at, npull; static uint64_t pull_ns, pull_max; static int64_t pulled;   // (under g_make_mu)
    ol_lock(&g_mu); disk_open();
    rc_ent* e = rc_find(&g_disk, slot); rc_rec *r = e ? e->val : NULL, *whole = NULL;
    if (r && r->magic != RC_LEAN_MAGIC && g_disk_rfd >= 0 && rc_lean_min() > 0) {   // (out of the table: a lean one in its place)
        rc_rec* l = rc_lean_of(r);
        if (l) { whole = r; e->val = r = l; atomic_fetch_sub(&g_rec_bytes, (int64_t)rc_rec_mem(whole) - (int64_t)rc_rec_mem(l)); }
    }
    ol_unlock(&g_mu);
    if (!r) return NULL;
    *control = rc_rec_control(r);
    if (r->magic != RC_LEAN_MAGIC) return r;   // (kept whole for the run)
    if (!whole) {
        const uint64_t t0 = now_ns();
        if (!(whole = rc_pull(g_disk_rfd, r))) return NULL;
        const uint64_t dt = now_ns() - t0; pull_ns += dt; pulled += r->size; npull++; if (dt > pull_max) pull_max = dt;
        if (!(npull & (npull - 1))) VLOG("recompiler: %u kept translations read from the file as their shaders were made (%.1f MiB): %.2f ms each, %.2f ms at most; %.1f MiB of the records in memory",
                                         npull, pulled / 1048576.0, pull_ns / 1e6 / npull, pull_max / 1e6, atomic_load(&g_rec_bytes) / 1048576.0);
    }
    free(hand[at]); hand[at] = whole; at = (at + 1) % RC_HANDS;
    return whole;
}
static int sa_take(uint64_t slot, nvn_direct_shader* o, uint64_t* vin_types, int* gl_depth, uint32_t* prim, const rc_control** control, const uint8_t** c1, uint32_t* c1_len);
// A kept translation as an nvn_direct_shader (its arrays point into the record, disk_take's: not to be freed, valid as long as
// it says), with the control section and c1 it was made from.
// (EglantinePS5, DM_VK_SHADER_AHEAD: none kept, a translation made ahead that the draw being made took, nvn_recompile_ahead.inc sa_take)
static int disk_get(uint64_t slot, nvn_direct_shader* o, uint64_t* vin_types, int* gl_depth, uint32_t* prim, const rc_control** control, const uint8_t** c1, uint32_t* c1_len) {
    const rc_rec* r = disk_take(slot, control); uint8_t* const m = (uint8_t*)r;
    if (!r) return sa_take(slot, o, vin_types, gl_depth, prim, control, c1, c1_len);
    memset(o, 0, sizeof *o);
    o->descs = (nvn_direct_shader_desc*)(m + sizeof *r); o->desc_count = r->desc_count;
    o->spirv = (uint32_t*)(m + sizeof *r + (size_t)r->desc_count * sizeof(nvn_direct_shader_desc)); o->spirv_words = r->spirv_words;
    memcpy(o->local, r->local, sizeof o->local); o->shared = r->shared; o->input_mask = r->input_mask; o->output_mask = r->output_mask; o->ssbo_align = r->ssbo_align; o->uses_render_area = r->uses_render_area;
    o->per_primitive_outputs = r->prim;
    *vin_types = r->vin_types; *gl_depth = r->gl_depth; *prim = r->prim;
    *c1 = (const uint8_t*)rc_rec_control(r) + r->ctl_len; *c1_len = r->c1_len;
    return 1;
}
static void disk_put(uint64_t slot, uint64_t key, uint32_t prim_inputs, const nvn_direct_shader* o, uint64_t vin_types, int gl_depth, const rc_control* control, const uint8_t* c1, uint32_t c1_len) {
    if (vka_words_ref(o->spirv, o->spirv_words)) return;   // (EglantinePS5: by reference, in vk_compute.bin)
    rc_rec r = {RC_REC_MAGIC, 0, slot, key, prim_inputs, gl_depth, o->per_primitive_outputs, vin_types, {o->local[0], o->local[1], o->local[2]}, o->shared, o->input_mask, o->output_mask, o->ssbo_align,
                o->uses_render_area, o->desc_count, (uint32_t)o->spirv_words, c1_len, (uint32_t)rc_control_bytes(control)};
    r.size = (uint32_t)(sizeof r + rc_rec_rest(&r));
    ol_lock(&g_mu); disk_open(); const int open = g_disk_f != NULL; const int64_t max = rc_cache_max();
    const int full = open && max > 0 && g_disk_bytes + (int64_t)r.size > max;
    if (open && !full) g_disk_bytes += r.size;
    ol_unlock(&g_mu);
    if (full) { static _Atomic unsigned k; const unsigned n = atomic_fetch_add(&k, 1) + 1;
        if (!(n & (n - 1))) VLOG("recompiler: %u translations of this run not kept: the file is at its bound (DM_RC_CACHE_MAX_MB)", n); }
    if (!open || full) return;
    // (EglantinePS5, claim-cost: the record copied outside g_mu and written by vk-rcwrite)
    rc_wjob* w = rc_wjob_new(r.size);
    if (!w) return;
    rc_wjob_add(w, &r, sizeof r); rc_wjob_add(w, o->descs, sizeof *o->descs * o->desc_count); rc_wjob_add(w, o->spirv, 4 * (size_t)o->spirv_words);
    rc_wjob_add(w, control, rc_control_bytes(control)); rc_wjob_add(w, c1, c1_len);
    if (rc_w_put(w)) return;
    ol_lock(&g_mu); rc_w_run(w); ol_unlock(&g_mu);   // (no writer: at once, under g_mu as before)
}
// A shader translated speculatively (made or not): marked in the file, so later runs leave it
static void disk_spec_done(uint64_t key) {
    rc_rec r; memset(&r, 0, sizeof r); r.magic = RC_SPEC_MAGIC; r.size = sizeof r; r.key = key;
    ol_lock(&g_mu); disk_open(); rc_put(&g_spec_done, rc_key(key), (void*)1);
    rc_wjob* w = g_disk_f ? rc_wjob_new(sizeof r) : NULL;
    if (w) { rc_wjob_add(w, &r, sizeof r); disk_append(w); }
    ol_unlock(&g_mu);
}
// Lichii: a speculative translation that made a stage library is marked in the file only once a pipeline cache save holds that library
// (vka_pso.c save_now: vka_rc_spec_pending before the copy, vka_rc_spec_commit after the file is written). The library is all it leaves, and it lives in the
// in-memory cache until a save (at start, every DM_VK_PCACHE_SAVE_S and at the end). Marked at once, as before, a run that ended without its last save
// (killed, or a hang the bench gave up on) kept the marks and lost the libraries: the next run skipped those shaders, and the ones it met first at a
// scene change (an adventure game's the first dungeon cutscene: 183 translated and compiled on the frame path, 2.1 s with the GPU's queues waiting) cost the
// whole compile there. A run whose translations were all made over (a new recompile stamp) reads such a file as "5496 translated speculatively in earlier
// runs" with only ~320 translations kept
static uint64_t* g_spec_pend; static size_t g_spec_pend_n, g_spec_pend_cap;   // keys made this run, not marked in the file yet (under g_mu)
static void spec_made(uint64_t key) {
    // (EglantinePS5, DM_VK_CS_STORE_MB: a compute pipeline kept there, whose file tells the next run)
    const int stored = vka_cs_store_known(key);
    ol_lock(&g_mu); rc_put(&g_spec_done, rc_key(key), (void*)1);   // (this run does not make it again)
    if (stored) { ol_unlock(&g_mu); return; }
    if (g_spec_pend_n == g_spec_pend_cap) { size_t nc = g_spec_pend_cap ? 2 * g_spec_pend_cap : 1024; uint64_t* n = realloc(g_spec_pend, nc * sizeof *n); if (n) { g_spec_pend = n; g_spec_pend_cap = nc; } }
    if (g_spec_pend_n < g_spec_pend_cap) g_spec_pend[g_spec_pend_n++] = key;   // (no room: not marked, a later run makes it again)
    ol_unlock(&g_mu);
}
// EglantinePS5: the saved pipeline cache was not taken in (over its size, another driver's, damaged, or its last write failed), so the libraries the
// marks speak of are gone: the marks are dropped, in the file by a record with key 0 (rc_read_file). They stayed, and those shaders were compiled when
// a draw first met them, run after run
void vka_rc_spec_void(void) {
    ol_lock(&g_mu); disk_open(); const size_t n = g_spec_done.n;
    rc_wjob* w = g_disk_f && n ? rc_wjob_new(sizeof(rc_rec)) : NULL;
    if (w) { rc_rec r; memset(&r, 0, sizeof r); r.magic = RC_SPEC_MAGIC; r.size = sizeof r; rc_wjob_add(w, &r, sizeof r); disk_append(w); }
    if (n) { free(g_spec_done.e); g_spec_done = (rc_map){0}; }
    ol_unlock(&g_mu);
    if (n) VLOG("recompiler: the pipeline cache is not there: %zu shaders prepared in earlier runs are prepared again", n);
}
size_t vka_rc_spec_pending(void) { ol_lock(&g_mu); size_t n = g_spec_pend_n; ol_unlock(&g_mu); return n; }
void vka_rc_spec_commit(size_t n) {   // the first n pending keys' libraries are in the saved pipeline cache: marked in the file
    ol_lock(&g_mu); disk_open();
    if (n > g_spec_pend_n) n = g_spec_pend_n;
    rc_wjob* w = g_disk_f && n ? rc_wjob_new(n * sizeof(rc_rec)) : NULL;
    if (w) {
        for (size_t i = 0; i < n; i++) { rc_rec r; memset(&r, 0, sizeof r); r.magic = RC_SPEC_MAGIC; r.size = sizeof r; r.key = g_spec_pend[i]; rc_wjob_add(w, &r, sizeof r); }
        disk_append(w);
    }
    memmove(g_spec_pend, g_spec_pend + n, (g_spec_pend_n - n) * sizeof *g_spec_pend); g_spec_pend_n -= n;
    ol_unlock(&g_mu);
}
// The kept translations' shader keys of NVN stage st (not the pixel shaders' per-primitive variants, valid only in mesh pipelines), malloc'd into *out: how many
// (vka_pso.c lib_ahead_start: their stage libraries are made ahead, so a pair the frame path has not met only needs the fast link)
// EglantinePS5: vin (may be NULL), malloc'd: the vertex input types each is made for, a part of its slot
unsigned vka_rc_stage_keys(int st, uint64_t** out, uint64_t** vin) {
    ol_lock(&g_mu); disk_open();
    unsigned n = 0; *out = malloc((g_disk.n ? g_disk.n : 1) * sizeof **out);
    if (vin) *vin = malloc((g_disk.n ? g_disk.n : 1) * sizeof **vin);
    for (size_t i = 0; *out && i < g_disk.cap; i++) {
        const rc_rec* r = g_disk.e[i].key ? g_disk.e[i].val : NULL;
        if (!r || r->prim_inputs) continue;
        if (rc_rec_control(r)->stage == (uint32_t)st) { if (vin && *vin) (*vin)[n] = r->vin_types; (*out)[n++] = r->key; }
    }
    ol_unlock(&g_mu);
    return n;
}

// (diagnosis, DM_VK_DRAW_TRACE_FULL: vka_draw.c draw_trace_full) the control section and the code (up to 64 KiB) of program p's stage of that key, in hex,
// 64 words a line with their offset: "full trace: guest control|code <key> <word> ..."
static void trace_guest_words(uint64_t key, const char* what, const uint8_t* b, size_t bytes) {
    for (size_t i = 0; i < bytes / 4; i += 64) {
        char ln[64 * 9 + 1]; int o = 0;
        for (size_t j = i; j < i + 64 && j < bytes / 4; j++) o += snprintf(ln + o, sizeof ln - (size_t)o, " %08x", rd32(b, j * 4));
        VLOG("full trace: guest %s %016llx %zu%s", what, (unsigned long long)key, i, ln);
    }
}
void vka_rc_trace_guest(const prog_t* p, uint64_t key) {
    const rc_control* c = rc_control_of(key); uint64_t data = 0;
    for (unsigned i = 0; p && i < p->nstage && i < 6; i++) { uint8_t md[8]; if (prog_key(p, i, md) && rc_key(vka_shlib_key(md)) == rc_key(key)) data = p->sd[i].data; }
    if (!c || !data) { VLOG("full trace: guest %016llx: %s", (unsigned long long)key, c ? "not a stage of the program bound" : "no control section kept"); return; }
    uint32_t nctl, ncode; nvn_ctl_lens(c->bytes, &nctl, &ncode);
    uint8_t* b = ncode && ncode <= 65536 ? malloc(ncode) : NULL;
    const int ok = b && rc_read_code(data, ncode, b, ncode);
    VLOG("full trace: guest %016llx: stage %u, control %u bytes, code %u bytes at %#llx%s", (unsigned long long)key, c->stage, c->size, ncode, (unsigned long long)data, ok ? "" : ": code not read (over 64 KiB, or not in a memory pool)");
    trace_guest_words(key, "control", c->bytes, c->size);
    if (ok) trace_guest_words(key, "code", b, ncode);
    free(b);
}

#include "nvn_recompile_texint.inc"   // (EglantinePS5, DM_VK_SPEC_TEXINT: what the translations made ahead take of integer textures)
#include "nvn_spec_limit.h"
#include "nvn_recompile_ahead.inc"   // (EglantinePS5: DM_VK_SHADER_AHEAD, translations made ahead of the draws; outside NVN_RECOMPILE_STAMP too)
