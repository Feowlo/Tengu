// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// Sparse residency images: a large texture of a sparse virtual pool (hle_nvn.c) gets memory only behind the 64 KB tiles the game maps (docs/reference/nvn-objects.md
// "Sparse texture arrays made at their full size").
// Before, such a texture was a dense image of every level with a mapped page: a racing game's (1.8.0) 8192x8192 x68 ASTC 8x8 arrays with a few mapped tiles in level 0 took
// 1.45 GB each with 128 MiB mapped, and its 6 GB array was refused (-2), at 147 MB of free memory before the first frame.
// NVN's sparse tile is the standard 64 KB block shape (nvn_tex.c sparse_tile_h: 256x256 / 256x128 / 128x128 / 128x64 / 64x64 blocks for 1 / 2 / 4 / 8 / 16 bytes a block), which
// is Vulkan's residencyStandard2DBlockShape: one NVN page of a tiled level is one Vulkan tile. The image is made with VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT (vka_tex.c img_create);
// per tile of its tiled levels a 64 KiB slot of a 64 MiB tile block is bound while the page table has any page of the tile mapped, and unbound when it has none (strict
// non-resident reads: an unbound tile reads 0, as an unmapped page reads on the original console). Levels Vulkan tiles but NVN packs into its mip tail are bound whole, and the mip tail too.
// Order: binds are queued here and go to the queue with vkQueueBindSparse right before the next submission of the replay or of an upload batch (vks_queue_locked, under V.qmu).
// A bind batch waits for every submission handed to the host's queue (V.q) before it (none still reads a tile it unbinds or rebinds): an empty vkQueueSubmit first signals
// the sparse timeline at a value of its own, which by queue order covers everything submitted there before (with one queue: every replay part, upload batch and framegen),
// after the batch before it; the bind waits for that value only and signals the next. Every later submission of the replay and of the upload batches waits for the bind's
// value, so the tiles are bound before the copies that fill them and the draws that read them. A batch that fails keeps its binds (and the slots its unbinds free) for the
// next one. A slot unbound is reused only by a later batch; a tile block is freed once empty and the batch that emptied it has run. No aliasing (a slot is one tile of one
// image): the phone has no sparseResidencyAliased.
// Lichii: with the NVN queues as Vulkan queues (V.multi) a batch does not wait for the replay's earlier submissions on those queues. nvnMemoryPoolMapVirtual takes effect at
// once on the CPU, and the replay binds what the page table holds when it prepares the next submission that uses the texture. A game may only remap a page once it knows
// the GPU work that reads it is done, and what it can know that from is published only after the host GPU ran that work: a fence reads as done once its queue's timeline
// got there and its CPU-side effects ran (vka_dev.c multi_pass), and GPU event signals and counter reports are written by those effects. Exceptions, which break more than
// this anyway: a report's counter word written at replay (vka_exec.c rc_counter), and the [RED] let-throughs (a gate signalled by the host at a stall or as the shared-queue
// stopgap, every fence done after a GPU hang or at shutdown). Waiting would instead deadlock what the console allows: queue B waits for event E and then samples sparse
// texture X, the CPU maps new tiles of X, and queue A uploads and signals E: the batch would wait for B's work, A's next part waits for the batch, and E never comes.
// Vulkan lets other ranges of a sparse image be used while a bind runs
// DM_VK_SPARSE_RES=0: dense images as before (read once)
#if defined(__ANDROID__)
#include "vka.h"
#include <stdlib.h>

#define TILE 65536u
#if defined(__PROSPERO__)
// PS5 (EglantinePS5): 2 MiB tile blocks. The console's driver makes a 64 MiB allocation from 2 MiB pieces when the pool has no run that long, and a sparse bind into
// such memory fails, which the driver takes for a lost device (a racing game, entering its menus). A 2 MiB block is always one piece
#define BLOCK_TILES 32u
#else
#define BLOCK_TILES 1024u                     // 64 MiB tile blocks
#endif
#define BLOCK_WORDS ((BLOCK_TILES + 63u) / 64u)
// refs: (EglantinePS5, aliasing below) the tiles that share the slot, 0 for a slot of one tile
typedef struct { VkDeviceMemory dm; uint32_t type, used; uint64_t bits[BLOCK_WORDS]; uint64_t free_at; uint32_t refs[BLOCK_TILES]; } tblock;   // free_at: the sparse value after which, empty, it may be freed
typedef struct { uint64_t k; uint32_t id; } akey;   // (EglantinePS5) a shared slot by the physical memory behind it: k = first page's address | sub-tile, id = slot id + 1
struct vks_img {
    VkImage img; uint32_t type, w, h, levels, layers, tiled, mtfl, tw, th;   // tw, th: the driver's tile (texels); NVN's tile is sx x sy of them
    uint32_t sx, sy;
    uint32_t lofs[16], ntx[16], nty[16], per_layer;   // levels < mtfl: first tile of the level in a layer's run of slot[], tiles across and down; tiles a layer
    uint32_t *slot;                            // per tile of levels < mtfl, layer-major: slot id + 1, 0 = unbound
    uint32_t ntail, tail_each, *tail;          // mip tails (one, or one a layer) of tail_each slots each
    VkSparseImageMemoryRequirements sr;
    uint64_t last;                             // the last sparse value whose batch binds into it (under g_ks)
    uint32_t bound;                            // slots bound (tiles and tails)
    // EglantinePS5 (aliasing, vks_tile_key): made with VK_IMAGE_CREATE_SPARSE_ALIASED_BIT (vks_set_alias); per tile the key of the shared slot it is bound to (0: a slot
    // of its own); the image's shared slots by key (open addressing, k 0 = empty)
    int alias, keyed; uint64_t *key; akey *amap; uint32_t acap, an;   // keyed: vks_alias_first answered
};
static pthread_mutex_t g_ks = PTHREAD_MUTEX_INITIALIZER;
static tblock **g_tb; static uint32_t g_ntb, g_ctb;
static VkSemaphore g_stl; static uint64_t g_sval, g_sig;   // the sparse timeline: g_sval = the last bind batch's value handed to the queue, g_sig = the last value anything signals
                                                             // (the empty submissions before each batch take values too: a value >= a batch's means it has run)
typedef struct { vks_img *s; uint64_t seq; VkSparseImageMemoryBind b; } pimg;   // pending binds, with the image they bind into and their order
typedef struct { vks_img *s; uint64_t seq; VkSparseMemoryBind b; } popq;
static uint64_t g_seq;
static pimg *g_pi; static uint32_t g_npi, g_cpi;
static popq *g_po; static uint32_t g_npo, g_cpo;
static uint32_t *g_rel; static uint32_t g_nrel, g_crel;   // slots that pending binds unbind: given back once their batch is queued
static uint64_t g_bytes, g_va, g_nbatch, g_nbinds, g_nimg;
static uint64_t g_bind_ns, g_bind_max_ns;   // (EglantinePS5) the batches' time on the queue lock (the empty submission and vkQueueBindSparse), in all and the longest
static uint64_t g_nranges, g_nnodrain;      // (EglantinePS5) binds handed to the driver after coalescing; batches bound without the wait for the queue (DM_VK_SPARSE_NODRAIN)
static uint64_t g_ashared, g_aslots, g_ajoin, g_aadopt;   // (EglantinePS5, aliasing) tiles bound to a shared slot now, shared slots now; binds that found one, private slots taken over
static int grow(void **p, uint32_t *cap, uint32_t n, size_t sz) {
    if (n < *cap) return 1;
    uint32_t c = *cap ? *cap * 2 : 256; void *q = realloc(*p, (size_t)c * sz); if (!q) return 0; *p = q; *cap = c; return 1;
}

// Lichii: on by default on NVIDIA's driver only (DM_VK_SPARSE_RES=0/1 overrides). An early run on Lichii's device (nd-pic-0, before most of the replay's
// fixes) lost the device within the first menus after the driver's "can't alloc VA space for mapping" (Xid 31); with them off, a racing game's sparse arrays were dense images from a
// coarser level, which left out the levels the game samples up close. Other drivers keep the dense images until measured there
int vks_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_VK_SPARSE_RES"); 
#if defined(__PROSPERO__)
                  on = V.sparse_res && (e && *e ? atoi(e) != 0 : 1); }   // (EglantinePS5: on by default; DM_VK_SPARSE_RES=0 makes dense images)
#else
                  on = V.sparse_res && (e && *e ? atoi(e) != 0 : V.driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY); }
#endif
    return on;
}

// Sparse address space (sparseAddressSpaceSize: 4095 MiB on the Adreno 840, less than a racing game's arrays span at full size), taken by each image's virtual size
int vks_va_take(uint64_t n) {
    uint64_t lim = V.props.limits.sparseAddressSpaceSize, margin = 64ull << 20;
    pthread_mutex_lock(&g_ks); int ok = lim > margin && g_va + n <= lim - margin; if (ok) g_va += n; pthread_mutex_unlock(&g_ks); return ok;
}
void vks_va_give(uint64_t n) { pthread_mutex_lock(&g_ks); g_va -= n < g_va ? n : g_va; pthread_mutex_unlock(&g_ks); }
uint64_t vks_va_free(void) {
    uint64_t lim = V.props.limits.sparseAddressSpaceSize, margin = 64ull << 20;
    pthread_mutex_lock(&g_ks); uint64_t f = lim > margin + g_va ? lim - margin - g_va : 0; pthread_mutex_unlock(&g_ks); return f;
}

static uint64_t stl_now(void) { uint64_t v = 0; if (vka_hung()) return UINT64_MAX; if (g_stl) vk.vkGetSemaphoreCounterValue(V.dev, g_stl, &v); return v; }
// Empty blocks whose last unbind has run are freed while another block of their type has room (caller holds g_ks)
static void blocks_trim(void) {
    uint64_t now = 0; int got = 0;
    for (uint32_t i = 0; i < g_ntb; i++) {
        tblock *b = g_tb[i]; if (!b || b->used) continue;
        int other = 0; for (uint32_t j = 0; j < g_ntb && !other; j++) other = j != i && g_tb[j] && g_tb[j]->type == b->type && g_tb[j]->used < BLOCK_TILES;
        if (!other) continue;
        if (!got) { now = stl_now(); got = 1; }
        if (b->free_at > now) continue;
        vk.vkFreeMemory(V.dev, b->dm, NULL); free(b); g_tb[i] = NULL; g_bytes -= (uint64_t)BLOCK_TILES * TILE;
    }
}
// A free 64 KiB slot of memory type type: its id + 1, 0 = none (caller holds g_ks)
static uint32_t slot_take(uint32_t type) {
    tblock *b = NULL; uint32_t bi = 0;
    for (uint32_t i = 0; i < g_ntb && !b; i++) if (g_tb[i] && g_tb[i]->type == type && g_tb[i]->used < BLOCK_TILES) { b = g_tb[i]; bi = i; }
    if (!b) {
        for (bi = 0; bi < g_ntb && g_tb[bi]; bi++) {}
        if (bi == g_ntb && !grow((void **)&g_tb, &g_ctb, g_ntb, sizeof *g_tb)) return 0;
        if (!(b = calloc(1, sizeof *b))) return 0;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = (uint64_t)BLOCK_TILES * TILE, .memoryTypeIndex = type};
        const vka_ostep os = vka_o_begin(VKA_A_SPARSE); VkResult r = vk.vkAllocateMemory(V.dev, &ai, NULL, &b->dm); vka_o_end(VKA_A_SPARSE, os);   // (EglantinePS5: "other" by part)
        if (r) { free(b); static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("sparse tile block of %u MiB not allocated (%d; %.0f MiB of tiles): its tiles stay unbound (read 0)", (unsigned)(BLOCK_TILES * TILE >> 20), r, g_bytes / 1048576.0); return 0; }
        b->type = type; g_tb[bi] = b; if (bi == g_ntb) g_ntb++;
        if (BLOCK_TILES % 64) b->bits[BLOCK_WORDS - 1] = ~0ull << (BLOCK_TILES % 64);   // (no tiles past the block's end)
        g_bytes += (uint64_t)BLOCK_TILES * TILE; vka_mem_grew((uint64_t)BLOCK_TILES * TILE);
    }
    for (uint32_t w = 0; w < BLOCK_WORDS; w++) if (~b->bits[w]) {
        uint32_t k = (uint32_t)__builtin_ctzll(~b->bits[w]); b->bits[w] |= 1ull << k; b->used++;
        return bi * BLOCK_TILES + w * 64 + k + 1;
    }
    return 0;
}
static void slot_give(uint32_t id, uint64_t at) {   // caller holds g_ks; at: the sparse value after which no binding uses it
    id--; tblock *b = id / BLOCK_TILES < g_ntb ? g_tb[id / BLOCK_TILES] : NULL; uint32_t k = id % BLOCK_TILES;
    if (!b || !(b->bits[k / 64] >> (k % 64) & 1)) { VRED_ONCE("sparse tile slot %u given back twice", id); return; }
    b->bits[k / 64] &= ~(1ull << (k % 64)); b->used--; b->refs[k] = 0; if (at > b->free_at) b->free_at = at;
}
static VkDeviceMemory slot_mem(uint32_t id, VkDeviceSize *off) { id--; *off = (VkDeviceSize)(id % BLOCK_TILES) * TILE; return g_tb[id / BLOCK_TILES]->dm; }
// (EglantinePS5) Slot id (id + 1 form) of memory type type taken if it is free: id, 0 = not free (caller holds g_ks)
static uint32_t slot_take_id(uint32_t type, uint32_t id) {
    if (!id) return 0;
    const uint32_t i = id - 1, k = i % BLOCK_TILES; tblock *b = i / BLOCK_TILES < g_ntb ? g_tb[i / BLOCK_TILES] : NULL;
    if (!b || b->type != type || (b->bits[k / 64] >> (k % 64) & 1)) return 0;
    b->bits[k / 64] |= 1ull << (k % 64); b->used++; return id;
}

// One tile's bind (id 0: unbind) queued (caller holds g_ks)
static int push_tile(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty, uint32_t id) {
    if (!grow((void **)&g_pi, &g_cpi, g_npi, sizeof *g_pi)) return 0;
    uint32_t lw = s->w >> lv ? s->w >> lv : 1, lh = s->h >> lv ? s->h >> lv : 1, x = tx * s->tw, y = ty * s->th;
    pimg *p = &g_pi[g_npi++]; memset(p, 0, sizeof *p); p->s = s; p->seq = g_seq++;
    p->b.subresource = (VkImageSubresource){VK_IMAGE_ASPECT_COLOR_BIT, lv, ly};
    p->b.offset = (VkOffset3D){(int32_t)x, (int32_t)y, 0};
    p->b.extent = (VkExtent3D){x + s->tw <= lw ? s->tw : lw - x, y + s->th <= lh ? s->th : lh - y, 1};   // a tile at the level's edge ends there
    if (id) p->b.memory = slot_mem(id, &p->b.memoryOffset);
    return 1;
}
static int push_opaque(vks_img *s, VkDeviceSize at, VkDeviceSize n, uint32_t id) {   // caller holds g_ks
    if (!grow((void **)&g_po, &g_cpo, g_npo, sizeof *g_po)) return 0;
    popq *p = &g_po[g_npo++]; memset(p, 0, sizeof *p); p->s = s; p->seq = g_seq++; p->b.resourceOffset = at; p->b.size = n;
    if (id) p->b.memory = slot_mem(id, &p->b.memoryOffset);
    return 1;
}
static uint32_t *tile_at(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty) { return &s->slot[(size_t)ly * s->per_layer + s->lofs[lv] + (size_t)ty * s->ntx[lv] + tx]; }
// A new slot for tile t (caller holds g_ks): id + 1, 0 = none
static uint32_t new_slot(vks_img *s, const uint32_t *t, uint32_t lv, uint32_t tx) {
    // (EglantinePS5) DM_VK_SPARSE_NEAR (default 1; 0: the first free slot as before): the slot after the left neighbour's (or before the right one's) when it is free in
    // the same block, so a row's tiles get contiguous memory and its binds go to the driver as one range (vks_queue_locked, DM_VK_SPARSE_COALESCE)
    uint32_t id = 0;
    if (VKA_ENV("DM_VK_SPARSE_NEAR", 1)) {
        const uint32_t l = tx ? t[-1] : 0, r = tx + 1 < s->ntx[lv] ? t[1] : 0;
        if (l && l % BLOCK_TILES) id = slot_take_id(s->type, l + 1);   // (l % BLOCK_TILES: slot l - 1 is not its block's last)
        if (!id && r && (r - 1) % BLOCK_TILES) id = slot_take_id(s->type, r - 1);
    }
    if (!id) id = slot_take(s->type);
    return id;
}
static int bind_tile(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty) {   // caller holds g_ks: 1 = bound
    uint32_t *t = tile_at(s, lv, ly, tx, ty);
    if (*t) return 1;
    uint32_t id = new_slot(s, t, lv, tx);
    if (!id) return 0;
    if (!push_tile(s, lv, ly, tx, ty, id)) { slot_give(id, 0); return 0; }
    *t = id; s->bound++; return 1;
}

// ---------- (EglantinePS5) Aliasing: the tiles of one physical memory share their memory ----------
// a racing game's 8192x8192x68 terrain arrays (sampled, filled by the GPU's copies: their content is the GPU's) held 0.5 GiB of tiles at boot and 2.1 GiB 19 minutes and
// six races later (soakprobe2: the pool ran out, "image memory not allocated", then the system stopped the app); each array's bound tiles only grew, in steps, course after course
// (a 9-minute race: 94 -> 494 MiB in one of them), while the game's memory held stayed flat. The game puts the pages of its physical pools behind new tiles without unmapping
// the tiles they were behind before (or maps the tiles it lets go of to one page): on the original console such tiles share one page of memory, here each had 64 KiB of its own.
// With the device's sparseResidencyAliased (the image made with VK_IMAGE_CREATE_SPARSE_ALIASED_BIT, vka_tex.c), a residency image whose content is the GPU's (sparse_bind)
// binds each tile to the slot of the physical memory behind it (vks_tile_key): every tile of the image whose 64 KiB the page table maps to the same run of 16 consecutive
// 4 KiB pages shares one slot (the driver's tiles of one NVN tile by their place in it). As on the original console, what the GPU writes through one is read through the others, and the
// image's memory is bounded by the physical pages behind it. A tile partly mapped or over scattered pages keeps a slot of its own. A tile whose slot no other shares, mapped
// to new pages that have none, keeps its slot (and its content) as theirs. DM_VK_SPARSE_ALIAS=0: every tile a slot of its own (as before)
static int g_alias_dev = -1;
void vks_set_aliased(int dev) { g_alias_dev = dev; }
int vks_alias_on(void) { static int env = -1; if (env < 0) env = VKA_ENV("DM_VK_SPARSE_ALIAS", 1) != 0; return g_alias_dev > 0 && env; }
static uint32_t *slot_refs(uint32_t id) { id--; return &g_tb[id / BLOCK_TILES]->refs[id % BLOCK_TILES]; }
static uint32_t amap_home(uint64_t k, uint32_t cap) { return (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 32) & (cap - 1); }
static uint32_t *amap_find(vks_img *s, uint64_t k) {   // caller holds g_ks
    if (!s->acap) return NULL;
    for (uint32_t i = amap_home(k, s->acap);; i = (i + 1) & (s->acap - 1)) { if (!s->amap[i].k) return NULL; if (s->amap[i].k == k) return &s->amap[i].id; }
}
static int amap_put(vks_img *s, uint64_t k, uint32_t id) {   // caller holds g_ks, k not in the table: 0 = no memory
    if ((s->an + 1) * 2 > s->acap) {
        const uint32_t cap = s->acap ? s->acap * 2 : 1024; akey *n = calloc(cap, sizeof *n);
        if (!n) return 0;
        for (uint32_t i = 0; i < s->acap; i++) if (s->amap[i].k) { uint32_t j = amap_home(s->amap[i].k, cap); while (n[j].k) j = (j + 1) & (cap - 1); n[j] = s->amap[i]; }
        free(s->amap); s->amap = n; s->acap = cap;
    }
    uint32_t j = amap_home(k, s->acap); while (s->amap[j].k) j = (j + 1) & (s->acap - 1);
    s->amap[j] = (akey){k, id}; s->an++; return 1;
}
static void amap_del(vks_img *s, uint64_t k) {   // caller holds g_ks (linear probing: the entries after the hole moved back into it)
    if (!s->acap) return;
    const uint32_t m = s->acap - 1; uint32_t i = amap_home(k, s->acap);
    while (s->amap[i].k && s->amap[i].k != k) i = (i + 1) & m;
    if (!s->amap[i].k) return;
    s->amap[i].k = 0; s->an--;
    for (uint32_t j = (i + 1) & m; s->amap[j].k; j = (j + 1) & m) {
        const uint32_t h = amap_home(s->amap[j].k, s->acap);
        const int stays = i < j ? (h > i && h <= j) : (h > i || h <= j);   // (its home cyclically in (i, j]: it cannot move into the hole)
        if (!stays) { s->amap[i] = s->amap[j]; s->amap[j].k = 0; i = j; }
    }
}
// Tile ti lets go of its slot id (caller holds g_ks): 1 = no tile holds the slot any more (the caller gives it back once the unbind's batch is queued), 0 = others share it
static int tile_unref(vks_img *s, size_t ti, uint32_t id) {
    const uint64_t k = s->key ? s->key[ti] : 0;
    if (!k) return 1;
    s->key[ti] = 0; g_ashared--;
    uint32_t *r = slot_refs(id);
    if (*r > 1) { (*r)--; return 0; }
    *r = 0; amap_del(s, k); g_aslots--; return 1;
}
// One driver tile bound to the slot of key k (the physical memory behind it, k > 1), caller holds g_ks: 1 = bound
static int bind_tile_key(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty, uint64_t k) {
    uint32_t *t = tile_at(s, lv, ly, tx, ty); const size_t ti = (size_t)(t - s->slot); uint64_t *tk = &s->key[ti];
    if (*t && *tk == k) return 1;
    uint32_t *have = amap_find(s, k);
    if (*t && !have && (!*tk || *slot_refs(*t) == 1)) {   // its slot, held by it alone, becomes the key's: no bind, the content stays
        if (*tk) { amap_del(s, *tk); *slot_refs(*t) = 0; *tk = 0; g_ashared--; g_aslots--; }
        if (!amap_put(s, k, *t)) return 1;   // (no memory for the table: a slot of its own)
        *slot_refs(*t) = 1; *tk = k; g_ashared++; g_aslots++; g_aadopt++; return 1;
    }
    uint32_t id = have ? *have : 0;
    if (!id) {   // a new slot, the key's from now on
        if (!(id = new_slot(s, t, lv, tx))) return *t != 0;
        if (!amap_put(s, k, id)) { slot_give(id, 0); return *t != 0; }
        g_aslots++;
    }
    if ((*t && !grow((void **)&g_rel, &g_crel, g_nrel, sizeof *g_rel)) || !push_tile(s, lv, ly, tx, ty, id)) {
        if (!have) { amap_del(s, k); slot_give(id, 0); g_aslots--; }
        return *t != 0;
    }
    if (have) g_ajoin++;
    if (*t) { if (tile_unref(s, ti, *t)) g_rel[g_nrel++] = *t; } else s->bound++;   // (its old slot, when no other tile holds it, is given back once this batch is queued)
    (*slot_refs(id))++; *t = id; *tk = k; g_ashared++;
    return 1;
}
// One driver tile bound to a slot of its own (mapped, but not over one run of physical memory), caller holds g_ks: 1 = bound. A tile on a shared slot leaves it (the slot
// becomes its own when no other tile holds it, else it gets a new one): what the GPU writes into it is not seen through the tiles of its old memory any more
static int bind_tile_own(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty) {
    uint32_t *t = tile_at(s, lv, ly, tx, ty); const size_t ti = (size_t)(t - s->slot); uint64_t *tk = &s->key[ti];
    if (!*t) return bind_tile(s, lv, ly, tx, ty);
    if (!*tk) return 1;
    uint32_t *r = slot_refs(*t);
    if (*r == 1) { amap_del(s, *tk); *r = 0; *tk = 0; g_ashared--; g_aslots--; return 1; }
    const uint32_t id = new_slot(s, t, lv, tx);
    if (!id) return 1;   // (no memory: it stays on the shared slot)
    if (!push_tile(s, lv, ly, tx, ty, id)) { slot_give(id, 0); return 1; }
    (*r)--; *tk = 0; g_ashared--; *t = id; return 1;
}
// (vka_tex.c, after vks_new) The image was made with VK_IMAGE_CREATE_SPARSE_ALIASED_BIT: its tiles may share slots (vks_tile_key)
void vks_set_alias(vks_img *s, int on) {
    if (!s || !on || !vks_alias_on()) return;
    uint64_t *key = calloc((size_t)s->per_layer * s->layers + 1, sizeof *key);
    if (!key) return;
    pthread_mutex_lock(&g_ks); s->key = key; s->alias = 1; pthread_mutex_unlock(&g_ks);
}
// (vka_tex.c reup_written) 1 once for an image made for aliasing: its first binds-only pass goes over all its tiles, so the ones bound while its content was uploaded
// (a slot of their own each) are keyed by their memory too: they take over their slot, or share the slot of a tile of the same memory
int vks_alias_first(vks_img *s) {
    if (!s) return 0;
    pthread_mutex_lock(&g_ks); const int r = s->key && !s->keyed; s->keyed = 1; pthread_mutex_unlock(&g_ks);
    return r;
}

// The residency of a new sparse image: its tile shape (texels, the format's granularity), the levels bound tile by tile (tiled: NVN's tiled levels that Vulkan tiles too).
// Levels from tiled to the mip tail and the mip tail are bound now. NULL: the image cannot be one (the caller makes a dense image)
vks_img *vks_new(VkImage img, uint32_t type, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, uint32_t tw, uint32_t th, uint32_t tiled) {
    uint32_t n = 0; vk.vkGetImageSparseMemoryRequirements(V.dev, img, &n, NULL);
    VkSparseImageMemoryRequirements sr[4];
    if (n > 4) { VRED_ONCE("sparse image: %u sparse memory requirements (at most 4 handled): dense images instead", n); return NULL; }
    vk.vkGetImageSparseMemoryRequirements(V.dev, img, &n, sr);
    int k = -1; for (uint32_t i = 0; i < n; i++) {
        // Metadata (an aspect the driver keeps beside the texels, e.g. for compression) would need its own binds (VK_SPARSE_MEMORY_BIND_METADATA_BIT); none are made: refused
        if (sr[i].formatProperties.aspectMask & VK_IMAGE_ASPECT_METADATA_BIT) { VRED_ONCE("sparse image: the driver asks for a metadata aspect (%llu bytes): dense images instead", (unsigned long long)sr[i].imageMipTailSize); return NULL; }
        if (sr[i].formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) k = (int)i;
    }
    // EglantinePS5: the driver's tile may be a part of NVN's when the image's format is not the texture's (ASTC 8x8, 16 bytes a block, stored as BC1, 8 bytes a block:
    // NVN's 64 KiB tile is 512x512 texels, the driver's 512x256): an NVN tile is then bound as the driver's tiles it covers, each in a slot of its own
    const uint32_t gw = k < 0 ? 0 : sr[k].formatProperties.imageGranularity.width, gh = k < 0 ? 0 : sr[k].formatProperties.imageGranularity.height;
    if (k < 0 || !gw || !gh || tw % gw || th % gh || (sr[k].formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_NONSTANDARD_BLOCK_SIZE_BIT)) {
        VRED_ONCE("sparse image: the driver's tile (%ux%u, flags %#x) is not NVN's %ux%u: dense images instead", k < 0 ? 0 : sr[k].formatProperties.imageGranularity.width,
                  k < 0 ? 0 : sr[k].formatProperties.imageGranularity.height, k < 0 ? 0 : sr[k].formatProperties.flags, tw, th);
        return NULL;
    }
    vks_img *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->img = img; s->type = type; s->w = w; s->h = h; s->levels = levels; s->layers = layers; s->tw = gw; s->th = gh; s->sx = tw / gw; s->sy = th / gh; s->sr = sr[k];
    if (s->sx * s->sy > 1) { static _Atomic int nlog; if (atomic_fetch_add(&nlog, 1) < 4) VLOG("sparse image %ux%u x%u: NVN's %ux%u tile bound as %ux%u of the driver's %ux%u", w, h, layers, tw, th, s->sx, s->sy, gw, gh); }
    s->mtfl = sr[k].imageMipTailFirstLod < levels ? sr[k].imageMipTailFirstLod : levels;
    if (s->mtfl > 16) { free(s); return NULL; }
    s->tiled = tiled < s->mtfl ? tiled : s->mtfl;
    for (uint32_t lv = 0; lv < s->mtfl; lv++) {
        uint32_t lw = w >> lv ? w >> lv : 1, lh = h >> lv ? h >> lv : 1;
        s->ntx[lv] = (lw + gw - 1) / gw; s->nty[lv] = (lh + gh - 1) / gh; s->lofs[lv] = s->per_layer; s->per_layer += s->ntx[lv] * s->nty[lv];
    }
    int single = (sr[k].formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) != 0;
    s->ntail = s->mtfl < levels && sr[k].imageMipTailSize ? (single ? 1 : layers) : 0;
    s->tail_each = (uint32_t)((sr[k].imageMipTailSize + TILE - 1) / TILE);
    s->slot = calloc((size_t)s->per_layer * layers + 1, sizeof *s->slot);
    s->tail = calloc((size_t)s->ntail * s->tail_each + 1, sizeof *s->tail);
    if (!s->slot || !s->tail) { free(s->slot); free(s->tail); free(s); return NULL; }
    int ok = 1;
    pthread_mutex_lock(&g_ks);
    if (!g_stl) {
        VkSemaphoreTypeCreateInfo st = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
        VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
        if (vk.vkCreateSemaphore(V.dev, &sci, NULL, &g_stl)) { g_stl = VK_NULL_HANDLE; ok = 0; VRED("sparse timeline not made: dense images instead"); }
    }
    for (uint32_t ly = 0; ly < layers && ok; ly++)   // levels NVN keeps in its mip tail but Vulkan tiles: bound whole
        for (uint32_t lv = s->tiled; lv < s->mtfl && ok; lv++)
            for (uint32_t ty = 0; ty < s->nty[lv] && ok; ty++) for (uint32_t tx = 0; tx < s->ntx[lv] && ok; tx++) ok = bind_tile(s, lv, ly, tx, ty);
    for (uint32_t t = 0; t < s->ntail && ok; t++)
        for (uint32_t j = 0; j < s->tail_each && ok; j++) {
            uint32_t id = slot_take(type); VkDeviceSize at = sr[k].imageMipTailOffset + t * sr[k].imageMipTailStride + (VkDeviceSize)j * TILE;
            VkDeviceSize len = sr[k].imageMipTailSize - (VkDeviceSize)j * TILE; if (len > TILE) len = TILE;
            ok = id && push_opaque(s, at, len, id);
            if (ok) { s->tail[t * s->tail_each + j] = id; s->bound++; } else if (id) slot_give(id, 0);
        }
    g_nimg++;   // (vks_free counts it out)
    pthread_mutex_unlock(&g_ks);
    if (!ok) { vks_free(s); return NULL; }   // (its pending binds dropped, its slots back)
    return s;
}

// The tile of level lv, layer ly at (tx, ty) bound (want) or unbound, as the page table has it: 1 = bound now. Levels at or past the tiled ones are always bound
// One driver tile (tx, ty in the driver's tiles) bound or unbound, caller holds g_ks: 1 = bound now
static int tile_set(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty, int want) {
    uint32_t *t = tile_at(s, lv, ly, tx, ty);
    if (want) return bind_tile(s, lv, ly, tx, ty);
    if (*t && grow((void **)&g_rel, &g_crel, g_nrel, sizeof *g_rel) && push_tile(s, lv, ly, tx, ty, 0)) {
        if (tile_unref(s, (size_t)(t - s->slot), *t)) g_rel[g_nrel++] = *t;   // (EglantinePS5: a shared slot stays while another tile holds it)
        *t = 0; s->bound--;
    }
    return *t != 0;
}
// (EglantinePS5) vks_tile with the physical memory behind the NVN tile (nvn_sparse_tile_phys): phys > 1, the address of its first page (16 consecutive pages): on an image made
// for aliasing its driver tiles are bound to the slots of that memory (bind_tile_key); 1 (mapped otherwise): slots of their own (bind_tile_own); an image without aliasing:
// as vks_tile
int vks_tile_key(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty, int want, uint64_t phys) {
    if (!want || !phys || !s->key) return vks_tile(s, lv, ly, tx, ty, want);
    if (lv >= s->tiled) return 1;
    const uint32_t x0 = tx * s->sx, y0 = ty * s->sy;
    if (ly >= s->layers || x0 >= s->ntx[lv] || y0 >= s->nty[lv]) return 0;
    pthread_mutex_lock(&g_ks);
    int r = 1;
    for (uint32_t y = y0; y < y0 + s->sy && y < s->nty[lv]; y++)
        for (uint32_t x = x0; x < x0 + s->sx && x < s->ntx[lv]; x++) {
            const int b = phys > 1 ? bind_tile_key(s, lv, ly, x, y, (phys & ~0xFFFull) | (uint64_t)((y - y0) * s->sx + (x - x0))) : bind_tile_own(s, lv, ly, x, y);
            r = r && b;
        }
    pthread_mutex_unlock(&g_ks);
    return r;
}
int vks_tile(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty, int want) {   // (tx, ty: NVN's tiles)
    if (lv >= s->tiled) return 1;
    const uint32_t x0 = tx * s->sx, y0 = ty * s->sy;
    if (ly >= s->layers || x0 >= s->ntx[lv] || y0 >= s->nty[lv]) return 0;
    pthread_mutex_lock(&g_ks);
    int r = want ? 1 : 0;
    for (uint32_t y = y0; y < y0 + s->sy && y < s->nty[lv]; y++)
        for (uint32_t x = x0; x < x0 + s->sx && x < s->ntx[lv]; x++) {
            const int b = tile_set(s, lv, ly, x, y, want);
            r = want ? r && b : r || b;
        }
    pthread_mutex_unlock(&g_ks);
    return r;
}
int vks_tile_bound(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty) {   // (tx, ty: NVN's tiles) every driver tile of it bound
    if (lv >= s->tiled) return 1;
    const uint32_t x0 = tx * s->sx, y0 = ty * s->sy;
    if (ly >= s->layers || x0 >= s->ntx[lv] || y0 >= s->nty[lv]) return 0;
    pthread_mutex_lock(&g_ks);
    int r = 1;
    for (uint32_t y = y0; y < y0 + s->sy && y < s->nty[lv] && r; y++)
        for (uint32_t x = x0; x < x0 + s->sx && x < s->ntx[lv] && r; x++) r = *tile_at(s, lv, ly, x, y) != 0;
    pthread_mutex_unlock(&g_ks);
    return r;
}
uint32_t vks_tiled(const vks_img *s) { return s->tiled; }
uint64_t vks_img_bytes(vks_img *s) { pthread_mutex_lock(&g_ks); uint64_t b = (uint64_t)s->bound * TILE; pthread_mutex_unlock(&g_ks); return b; }

// The image goes (img_destroy, the GPU done with it, before vkDestroyImage): its pending binds are dropped, the batches that bound into it waited for, its slots given back
void vks_free(vks_img *s) {
    if (!s) return;
    pthread_mutex_lock(&g_ks);
    uint32_t j = 0; for (uint32_t i = 0; i < g_npi; i++) if (g_pi[i].s != s) g_pi[j++] = g_pi[i]; g_npi = j;
    j = 0; for (uint32_t i = 0; i < g_npo; i++) if (g_po[i].s != s) g_po[j++] = g_po[i]; g_npo = j;
    if (!g_npi && !g_npo) { for (uint32_t i = 0; i < g_nrel; i++) slot_give(g_rel[i], g_sval); g_nrel = 0; }   // (unbinds of its own tiles only: no batch would give them back)
    uint64_t last = s->last; VkSemaphore sem = g_stl;
    pthread_mutex_unlock(&g_ks);
    if (last && sem && !vka_hung() && !vka_stopping()) {   // (Lichii: after the stop a batch may never go to the queue; the teardown runs with the device idle)
        VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &sem, .pValues = &last};
        if (vk.vkWaitSemaphores(V.dev, &wi, vka_hang_ns())) VRED("sparse image: bind batch %llu not done in %.1f s: its slots are given back anyway", (unsigned long long)last, vka_hang_ns() / 1e9);
    }
    pthread_mutex_lock(&g_ks);
    uint64_t at = g_sval;   // (an unbind of one of its tiles may still be queued behind: a slot freed by the image's end is not reused before the next batch)
    for (size_t i = 0; i < (size_t)s->per_layer * s->layers; i++) if (s->slot[i] && tile_unref(s, i, s->slot[i])) slot_give(s->slot[i], at);   // (a shared slot once, by its last tile)
    for (size_t i = 0; i < (size_t)s->ntail * s->tail_each; i++) if (s->tail[i]) slot_give(s->tail[i], at);
    if (g_nimg) g_nimg--;
    blocks_trim();
    pthread_mutex_unlock(&g_ks);
    free(s->slot); free(s->tail); free(s->key); free(s->amap); free(s);
}

// Before a submission of the replay or of an upload batch (caller holds V.qmu): the pending binds to the queue, and the wait the submission adds for the last bind batch
// (*nw grows by one when there was any batch: ws / wv / wst have room for one more)
// By image, then tile (subresource and offset), then the order they were made: of several binds of one tile in a batch only the last is kept (an unbind then a bind, or the reverse)
#define CMPK(x, y) do { if ((x) != (y)) return (x) < (y) ? -1 : 1; } while (0)
static int cmp_img(const void *a, const void *b) {
    const pimg *p = a, *q = b;
    CMPK((uintptr_t)p->s, (uintptr_t)q->s); CMPK(p->b.subresource.arrayLayer, q->b.subresource.arrayLayer); CMPK(p->b.subresource.mipLevel, q->b.subresource.mipLevel);
    CMPK(p->b.offset.y, q->b.offset.y); CMPK(p->b.offset.x, q->b.offset.x); CMPK(p->seq, q->seq); return 0;
}
static int cmp_opq(const void *a, const void *b) { const popq *p = a, *q = b; CMPK((uintptr_t)p->s, (uintptr_t)q->s); CMPK(p->seq, q->seq); return 0; }
// (EglantinePS5) Each VkSparseImageMemoryBind is one mapping call of the console's driver (radv_sparse_image_bind_memory -> radv_ps5_buffer_virtual_bind ->
// sceKernelMapDirectMemory MAP_FIXED, or the zero block mapped there for an unbind): 15-35 us each, so the warm 2P race intro's batches of 160-640 tiles held the queue
// lock 6-25 ms. DM_VK_SPARSE_COALESCE (default 1 on RADV, 0 elsewhere; 0/1 overrides): a run of tiles side by side in one tile row of a level, all unbinds or all bound to
// contiguous memory of one tile block, goes as one bind of their extent, one driver call. RADV maps a one-tile-high extent as one range: the image's tiles of a row are
// contiguous (tile x at x * 64 KiB from the row's start, radv_sparse_image_bind_memory) and the memory is taken in the same order from memoryOffset, so tile x of the run
// gets memoryOffset + (x - x0) * 64 KiB, the slot this file has for it (and a later unbind of one of them frees just that slot). Other drivers' layout of a
// multi-tile extent in memory is their own: off there
static int coalesce_on(void) {
    const int d = VKA_ENV("DM_VK_SPARSE_COALESCE", -1);
    return d >= 0 ? d != 0 : V.driver_id == VK_DRIVER_ID_MESA_RADV;
}
static int run_join(const vks_img *s, const VkSparseImageMemoryBind *a, const VkSparseImageMemoryBind *b) {   // b continues run a (same image s)
    if (a->subresource.mipLevel != b->subresource.mipLevel || a->subresource.arrayLayer != b->subresource.arrayLayer || a->subresource.aspectMask != b->subresource.aspectMask
        || a->offset.y != b->offset.y || a->offset.z != b->offset.z || a->extent.height != b->extent.height || a->extent.depth != b->extent.depth || a->flags != b->flags
        || a->extent.width % s->tw || b->offset.x != a->offset.x + (int32_t)a->extent.width || a->memory != b->memory) return 0;
    return !a->memory || b->memoryOffset == a->memoryOffset + (VkDeviceSize)(a->extent.width / s->tw) * TILE;
}
void vks_queue_locked(uint32_t *nw, VkSemaphore *ws, uint64_t *wv, VkPipelineStageFlags *wst) {
    pthread_mutex_lock(&g_ks);
    if (!g_stl) { pthread_mutex_unlock(&g_ks); return; }   // no sparse image yet
    if (vka_hung()) { g_npi = g_npo = g_nrel = 0; pthread_mutex_unlock(&g_ks); return; }   // nothing runs any more: the binds dropped (their slots are not reused either)
    if (g_npi || g_npo) {
        qsort(g_pi, g_npi, sizeof *g_pi, cmp_img); qsort(g_po, g_npo, sizeof *g_po, cmp_opq);
        { uint32_t j = 0; for (uint32_t i = 0; i < g_npi; i++) {
              const pimg *p = &g_pi[i], *q = i + 1 < g_npi ? &g_pi[i + 1] : NULL;
              if (q && q->s == p->s && q->b.subresource.arrayLayer == p->b.subresource.arrayLayer && q->b.subresource.mipLevel == p->b.subresource.mipLevel
                  && q->b.offset.x == p->b.offset.x && q->b.offset.y == p->b.offset.y) continue;   // a later bind of the same tile
              g_pi[j++] = *p; }
          g_npi = j; }
        uint32_t ni = 0, no = 0;
        for (uint32_t i = 0; i < g_npi; i++) ni += !i || g_pi[i].s != g_pi[i - 1].s;
        for (uint32_t i = 0; i < g_npo; i++) no += !i || g_po[i].s != g_po[i - 1].s;
        VkSparseImageMemoryBindInfo *ii = calloc(ni + 1, sizeof *ii); VkSparseImageOpaqueMemoryBindInfo *oi = calloc(no + 1, sizeof *oi);
        VkSparseImageMemoryBind *ib = malloc(((size_t)g_npi + 1) * sizeof *ib); VkSparseMemoryBind *ob = malloc(((size_t)g_npo + 1) * sizeof *ob);
        if (ii && oi && ib && ob) {
            // Everything handed to the queue before: an empty submission signals g_sig + 1 once all of it (and the batch before, which it waits for: a timeline's values are
            // signalled in order) is done. vkQueueBindSparse does not wait for earlier submissions by itself, and replay parts and upload batches do not all signal V.tl
            // (EglantinePS5) On the console's driver (has_sparse_cpu_binds) the binds are made on the CPU inside vkQueueBindSparse after it waited, on the CPU, for the
            // batch's waits: the wait for that empty submission is a wait for the GPU to finish everything queued, under the queue lock (the 5-17 ms of the batches of 32
            // tiles at the warm 2P race intro). DM_VK_SPARSE_NODRAIN=1 (default 1): a batch that only binds (no tile unbound, no slot freed by it) does not wait for the queue.
            // Work still in flight never had those tiles (unbound: the game maps a page before it submits work that reads it) nor those slots (a slot freed by an unbind is
            // reused only by a later batch, after the one that unbound it waited for everything queued before it; an image's slots come back once the GPU is done with it);
            // the batch still signals the next sparse value (the driver signals it after the binds, in queue order) and every later submission waits for it.
            // DM_VK_SPARSE_NODRAIN=0 waits for every batch, as before
            uint32_t nun = 0; for (uint32_t i = 0; i < g_npi; i++) nun += !g_pi[i].b.memory;
            for (uint32_t i = 0; i < g_npo; i++) nun += !g_po[i].b.memory;
            const int nodrain = !nun && !g_nrel && VKA_ENV("DM_VK_SPARSE_NODRAIN", 1) > 0;   // (default 1 since pgo-use206: warm 2P 98.6 / 98.4, 0 suspicious views)
            uint64_t pre = g_sig + 1, n = nodrain ? pre : pre + 1;
            VkPipelineStageFlags pst = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkTimelineSemaphoreSubmitInfo pti = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = g_sig ? 1 : 0, .pWaitSemaphoreValues = &g_sig,
                                                 .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &pre};
            VkSubmitInfo psi = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &pti, .waitSemaphoreCount = g_sig ? 1 : 0, .pWaitSemaphores = &g_stl, .pWaitDstStageMask = &pst,
                                .signalSemaphoreCount = 1, .pSignalSemaphores = &g_stl};
            const uint64_t b0 = now_ns();
            VkResult r = nodrain ? VK_SUCCESS : vk.vkQueueSubmit(V.q, 1, &psi, VK_NULL_HANDLE);
            const uint64_t b1 = now_ns();
            uint64_t b_wait = b1; int at_bind = 0; uint32_t nib = 0;   // (nib: the tile binds handed to the driver, after coalescing)
            if (!r) {
                if (!nodrain) g_sig = pre;
                at_bind = 1;
                const int co = coalesce_on();
                ni = 0; for (uint32_t i = 0; i < g_npi; i++) {
                    const pimg *p = &g_pi[i]; const int first = !i || p->s != g_pi[i - 1].s;
                    if (!first && co && run_join(p->s, &ib[nib - 1], &p->b)) { ib[nib - 1].extent.width += p->b.extent.width; continue; }
                    ib[nib] = p->b;
                    if (first) { ii[ni].image = p->s->img; ii[ni].pBinds = &ib[nib]; ni++; }
                    ii[ni - 1].bindCount++; nib++;
                }
                no = 0; for (uint32_t i = 0; i < g_npo; i++) { ob[i] = g_po[i].b; if (!i || g_po[i].s != g_po[i - 1].s) { oi[no].image = g_po[i].s->img; oi[no].pBinds = &ob[i]; no++; } oi[no - 1].bindCount++; }
                VkTimelineSemaphoreSubmitInfo ti = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = nodrain ? 0 : 1, .pWaitSemaphoreValues = &pre,
                                                    .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &n};
                VkBindSparseInfo bi = {VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .pNext = &ti, .waitSemaphoreCount = nodrain ? 0 : 1, .pWaitSemaphores = &g_stl, .imageOpaqueBindCount = no,
                                       .pImageOpaqueBinds = oi, .imageBindCount = ni, .pImageBinds = ii, .signalSemaphoreCount = 1, .pSignalSemaphores = &g_stl};
#if defined(__PROSPERO__)
                // (the console's driver waits for the empty submission on the CPU before it binds: waited for here first, the same wait, so the log can tell it from the binds)
                if (!nodrain && !vka_hung()) {
                    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_stl, .pValues = &pre};
                    (void)vk.vkWaitSemaphores(V.dev, &wi, vka_hang_ns());
                }
#endif
                b_wait = now_ns();
                r = vk.vkQueueBindSparse(V.q, 1, &bi, VK_NULL_HANDLE);
            }
            // (EglantinePS5) Each bind is a mapping call of the console's driver (radv_ps5_vrange_bind), made under the queue lock every submission of
            // the replay and of the upload batches takes: the warm 2P race intro has upload batches waiting 15-23 ms for that lock once a run.
            // DM_VK_SPARSE_SLOW_MS (default 2; 0: no lines): a batch that took longer is logged (the first 96), with its unbinds, the binds the driver got after coalescing,
            // and whether it waited for the queue
            {
                const uint64_t b2 = now_ns(), d = b2 - b0;
                g_bind_ns += d; if (d > g_bind_max_ns) g_bind_max_ns = d;
                const int slow = VKA_ENV("DM_VK_SPARSE_SLOW_MS", 2);
                if (slow > 0 && d > (uint64_t)slow * 1000000ull) {
                    static _Atomic int nlog;
                    if (atomic_fetch_add(&nlog, 1) < 96)
                        VLOG("sparse bind batch of %u tile and %u tail binds (%u and %u images) took %.1f ms under the queue lock (the empty submission before it %.1f ms, "
                             "the wait for the queue %.1f, the binds %.1f; %u of them unbinds; %u tile binds to the driver%s)",
                             g_npi, g_npo, ni, no, d / 1e6, (b1 - b0) / 1e6, (b_wait - b1) / 1e6, (b2 - b_wait) / 1e6, nun, nib, nodrain ? "; no wait for the queue" : "");
                }
            }
            if (r) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("sparse bind batch of %u tile and %u tail binds: %s %d (kept for the next submission; what is uploaded into those tiles until then is lost until the game writes them again)",
                                                                                  g_npi, g_npo, at_bind ? "vkQueueBindSparse" : "the submission before it", r); }
            else {
                g_sig = g_sval = n; g_nbatch++; g_nbinds += g_npi + g_npo; g_nranges += nib + g_npo; g_nnodrain += nodrain;
                for (uint32_t i = 0; i < g_npi; i++) g_pi[i].s->last = n;
                for (uint32_t i = 0; i < g_npo; i++) g_po[i].s->last = n;
                for (uint32_t i = 0; i < g_nrel; i++) slot_give(g_rel[i], n);   // reused only by a later batch, which runs after this one
                g_npi = g_npo = g_nrel = 0;
                blocks_trim();
            }
        } else VRED_ONCE("sparse bind batch not built (no memory): the binds wait for the next submission");
        free(ii); free(oi); free(ib); free(ob);
    }
    if (g_sval) { ws[*nw] = g_stl; wv[*nw] = g_sval; wst[*nw] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; (*nw)++; }
    pthread_mutex_unlock(&g_ks);
}

VkSemaphore vks_timeline(uint64_t *last) { pthread_mutex_lock(&g_ks); VkSemaphore s = g_stl; *last = g_sig; pthread_mutex_unlock(&g_ks); return s; }   // Lichii (vka_queue_idle)

void vks_stats(char *o, size_t n) {
    pthread_mutex_lock(&g_ks);
    uint64_t used = 0; uint32_t nb = 0; for (uint32_t i = 0; i < g_ntb; i++) if (g_tb[i]) { nb++; used += g_tb[i]->used; }
    snprintf(o, n, "sparse images: %llu, %.0f MiB of address space; tiles %.1f MiB bound in %u blocks (%.0f MiB); %llu bind batches, %llu binds (%.1f ms on the queue, longest %.1f; "
             "%llu driver binds, %llu batches no-wait)",
             (unsigned long long)g_nimg, g_va / 1048576.0, used * (double)TILE / 1048576.0, nb, g_bytes / 1048576.0, (unsigned long long)g_nbatch, (unsigned long long)g_nbinds,
             g_bind_ns / 1e6, g_bind_max_ns / 1e6, (unsigned long long)g_nranges, (unsigned long long)g_nnodrain);
    {   // (EglantinePS5) aliasing: the tiles that share slots now and those slots (the memory they would hold apart, less what they hold), binds that found a slot, slots taken over
        const size_t k = strlen(o);
        if (k < n) snprintf(o + k, n - k, "; aliasing %s: %llu tiles share %llu slots (%.0f MiB saved), %llu binds into a shared slot, %llu taken over", vks_alias_on() ? "on" : "off",
                            (unsigned long long)g_ashared, (unsigned long long)g_aslots, (g_ashared - g_aslots) * (double)TILE / 1048576.0, (unsigned long long)g_ajoin,
                            (unsigned long long)g_aadopt);
    }
    pthread_mutex_unlock(&g_ks);
}
uint64_t vks_bytes_nolock(void) { return g_bytes; }
// (EglantinePS5, the periodic memory line) tile blocks' bytes, the slots' in use, the tiles bound (shared ones counted each), and what sharing saves
void vks_mem(uint64_t *blocks, uint64_t *used, uint64_t *tiles, uint64_t *saved) {
    pthread_mutex_lock(&g_ks);
    uint64_t u = 0; for (uint32_t i = 0; i < g_ntb; i++) if (g_tb[i]) u += g_tb[i]->used;
    *blocks = g_bytes; *used = u * TILE; *saved = (g_ashared - g_aslots) * (uint64_t)TILE; *tiles = *used + *saved;
    pthread_mutex_unlock(&g_ks);
}

// Lichii: the teardown (vka_dev.c vka_destroy, after every image went): the tile blocks, the timeline and the tables
void vks_destroy(void) {
    for (uint32_t i = 0; i < g_ntb; i++) if (g_tb[i]) { vk.vkFreeMemory(V.dev, g_tb[i]->dm, NULL); free(g_tb[i]); }
    if (g_stl) vk.vkDestroySemaphore(V.dev, g_stl, NULL);
    free(g_tb); free(g_pi); free(g_po); free(g_rel);
}
#endif
