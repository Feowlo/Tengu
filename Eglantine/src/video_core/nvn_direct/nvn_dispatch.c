// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The dispatch boundary between a guest NVN call (its registers) and the front end's
// implementation: one constant offset turns the game's addresses into host pointers into
// Lichii's fastmem arena (object pointers, data pointers, buffer / texture addresses, command
// handles, and the addresses inside the arrays listed in gen_dispatch.py) and turns returned
// host pointers back. Objects and command records stay in place in the game's memory (nxnative's
// model). Values at or past the guest address space are host addresses the front end made itself
// (host-lent command segments, the shared empty recording, virtual pool ranges): they pass both
// ways unchanged.

#include <sys/mman.h>   // (Windows: bananative/shim/win32)
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "nvn_count.h"
#include "nvn_direct.h"
#include "nvn_direct_front.h"
#include "nvn_direct_nvrm.h"
#include "nvn_protos.h"
#include "nvn_obj.h"
#include "nvn_mtl.h"

typedef struct { NVNbufferAddress data; const void* control; uint64_t ext; } shader_data_ext;
typedef struct { NVNmemoryPool* phys; int64_t poff, voff; uint64_t size; int32_t storage_class, pad; } mapping_request;
_Static_assert(sizeof(mapping_request) == 0x28, "NVNmappingRequest");

static uintptr_t g_arena;
static uint64_t g_guest_size;
static nvn_direct_memory g_memory;

static inline uint64_t host_addr(uint64_t a) {
    return a != 0 && a < g_guest_size ? (uint64_t)g_arena + a : a;
}
static inline void* host_ptr(uint64_t a) { return (void*)(uintptr_t)host_addr(a); }
static inline uint64_t guest_addr(uint64_t h) {
    return h >= g_arena && h - g_arena < g_guest_size ? h - g_arena : h;
}
uint64_t nvn_direct_guest_of(uint64_t host) { return guest_addr(host); }
uint64_t nvn_direct_host_of(uint64_t guest) { return host_addr(guest); }
void* nvn_direct_map_view(uint64_t address, uint64_t size, uint64_t* unmapped) {
    *unmapped = 0;
    return g_memory.map_view ? g_memory.map_view(g_memory.context, address, size, unmapped) : NULL;
}
void nvn_direct_unmap_view(void* view, uint64_t size) { g_memory.unmap_view(g_memory.context, view, size); }
int nvn_direct_track_pages(uint64_t address, uint64_t size, int armed) {
    return g_memory.track_pages ? g_memory.track_pages(g_memory.context, address, size, armed) : 1;
}
int nvn_direct_native_image(uint64_t handle, uint64_t* address, uint64_t* size) {
    return g_memory.native_image ? g_memory.native_image(g_memory.context, handle, address, size) : 0;
}
int nvn_direct_backing_file(uint64_t address, uint64_t* offset) {
    if (g_memory.backing_fd < 0 || !g_memory.backing) return -1;
    const uint8_t* const backing = g_memory.backing(g_memory.context, address);
    if (!backing) return -1;
    *offset = (uint64_t)(backing - g_memory.backing_base);
    return g_memory.backing_fd;
}
#if defined(_WIN32) || defined(__PROSPERO__)
// Windows: the range is one of HostMemory's alias regions, and each run of pages that follow each
// other in the backing memory is one view of its section.
void* nvn_direct_alias_reserve(uint64_t size) { return g_memory.alias_reserve(g_memory.context, size); }
void nvn_direct_alias_unmap(void* at, uint64_t size) { g_memory.alias_unmap(g_memory.context, at, size); }
void nvn_direct_alias_release(void* range) { g_memory.alias_release(g_memory.context, range); }
uint64_t nvn_direct_alias_pages(void* to, uint64_t host, uint64_t size) {
    const int guest = host >= g_arena && host - g_arena < g_guest_size && g_memory.backing;
    uint64_t missing = 0;
    g_memory.alias_unmap(g_memory.context, to, size);
    for (uint64_t o = 0, n; o < size; o += n) {
        const uint8_t* const backing = guest ? g_memory.backing(g_memory.context, host - g_arena + o) : NULL;
        n = 0x1000;
        while (backing && o + n < size && g_memory.backing(g_memory.context, host - g_arena + o + n) == backing + n) {
            n += 0x1000;
        }
        if (!backing || !g_memory.alias_map(g_memory.context, (uint8_t*)to + o, (uint64_t)(backing - g_memory.backing_base), n)) {
            missing += n;
        }
    }
    return missing;
}
#else
uint64_t nvn_direct_alias_pages(void* to, uint64_t host, uint64_t size) {
    const int guest = host >= g_arena && host - g_arena < g_guest_size;
    uint64_t missing = 0;
    for (uint64_t o = 0, n; o < size; o += n) {
        uint64_t offset = 0, next = 0;
        const int fd = guest ? nvn_direct_backing_file(host - g_arena + o, &offset) : -1;
        n = 0x1000;
        while (fd >= 0 && o + n < size && nvn_direct_backing_file(host - g_arena + o + n, &next) == fd &&
               next == offset + n) {
            n += 0x1000;
        }
        uint8_t* const at = (uint8_t*)to + o;
        if (fd < 0 || mmap(at, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, offset) ==
                          MAP_FAILED) {
            mmap(at, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            missing += n;
        }
    }
    return missing;
}
#endif
void* nvn_direct_guest_backing(uint64_t host) {
    if (host < g_arena || host - g_arena >= g_guest_size || !g_memory.backing) return NULL;
    return g_memory.backing(g_memory.context, host - g_arena);
}

#if defined(__PROSPERO__)
int nvn_vpool_page_phys(uint64_t a, uint64_t* phys); // hle_nvn.c
#endif
void* nvn_direct_writable(uint64_t host) {
#if defined(__PROSPERO__)
    // PS5: a virtual pool's page is reached through its page table (see nvn_vpool_page_phys).
    uint64_t phys = 0;
    if ((host < g_arena || host - g_arena >= g_guest_size) && nvn_vpool_page_phys(host, &phys) && phys) host = phys;
#endif
    const uint64_t guest = guest_addr(host);
    if (guest >= g_guest_size || !g_memory.backing) return (void*)(uintptr_t)host_addr(host);
    void* const backing = g_memory.backing(g_memory.context, guest);
    return backing ? backing : (void*)(uintptr_t)host_addr(host);
}
int nvn_vpool_page_unmapped(uint64_t a); // hle_nvn.c
// EglantinePS5: the guest page at host address `host` (in the arena) released: its content cleared as a freed page's is, so the memory service gives the memory
// back (src/memory_pages.cpp eden_guest_discard_at; slots a GPU view pins are left). For pages nothing reads again: a sparse texture's, uploaded (nvn_sparse_discard)
size_t eden_guest_discard_at(const void* pointer, size_t bytes);
size_t nvn_direct_discard_page(uint64_t host) {
    static _Atomic uint64_t n_out, n_nob, n_zero, n_ok;
    size_t r = 0;
    if (host < g_arena || host - g_arena >= g_guest_size || !g_memory.backing || !g_memory.backing_base) atomic_fetch_add(&n_out, 1);
    else {
        const uint64_t guest = (host - g_arena) & ~0xFFFull;
        const uint8_t* const b = g_memory.backing(g_memory.context, guest);
        if (!b) atomic_fetch_add(&n_nob, 1);
        else if (!(r = eden_guest_discard_at(b, 0x1000))) atomic_fetch_add(&n_zero, 1);
        else atomic_fetch_add(&n_ok, 1);
    }
    const uint64_t all = atomic_load(&n_out) + atomic_load(&n_nob) + atomic_load(&n_zero) + atomic_load(&n_ok);
    if (all == 1 || all == 100 || all == 10000 || all % 1000000 == 0) {
        void eden_guest_discard_refusals(unsigned long long out[9]);
        unsigned long long f[9]; eden_guest_discard_refusals(f);
        LOG("[nvn] sparse discard: %llu pages: %llu outside the arena, %llu without backing, %llu not released (slot zero %llu own %llu shared %llu fine %llu packed %llu idle %llu clean %llu, pinned %llu, past %llu), %llu released",
            (unsigned long long)all, (unsigned long long)atomic_load(&n_out), (unsigned long long)atomic_load(&n_nob), (unsigned long long)atomic_load(&n_zero), f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8],
            (unsigned long long)atomic_load(&n_ok));
    }
    return r;
}
const void* nvn_direct_readable(uint64_t host) {
#if defined(__PROSPERO__)
    // PS5: a virtual pool's page is read through its page table, from the physical pool's page
    // (its range shows only the mappings that are in step with the console's 16 KiB pages).
    if (host < g_arena || host - g_arena >= g_guest_size) {
        uint64_t phys = 0;
        if (!nvn_vpool_page_phys(host, &phys)) return (const void*)(uintptr_t)host;
        if (!phys) return NULL;
        host = phys;
        if (host < g_arena || host - g_arena >= g_guest_size) return (const void*)(uintptr_t)host;
    }
#else
    if (host < g_arena || host - g_arena >= g_guest_size) {
        return nvn_vpool_page_unmapped(host) ? NULL : (const void*)(uintptr_t)host;
    }
#endif
    if (!g_memory.backing) return (const void*)(uintptr_t)host;
    return g_memory.backing(g_memory.context, host - g_arena);
}
static inline float F_float(uint64_t v) { uint32_t u = (uint32_t)v; float f; memcpy(&f, &u, 4); return f; }
static inline uint64_t R_float(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

// Host copies of the arrays a call passes, per thread: at most two arrays per call (gen_dispatch.py
// checks), each copy valid until the thread's next call.
static _Thread_local struct { void* p; size_t cap; } g_scratch[2];
static void* scratch(int k, size_t bytes) {
    if (g_scratch[k].cap < bytes) {
        free(g_scratch[k].p);
        g_scratch[k].cap = bytes < 256 ? 256 : bytes;
        g_scratch[k].p = malloc(g_scratch[k].cap);
    }
    return g_scratch[k].p;
}
static void* xl_pointers(uint64_t a, int n, int k) {
    if (!a || n <= 0) return host_ptr(a);
    const uint64_t* in = host_ptr(a);
    uint64_t* out = scratch(k, sizeof *out * (size_t)n);
    for (int i = 0; i < n; i++) out[i] = host_addr(in[i]);
    return out;
}
static void* xl_handles(uint64_t a, int n, int k) { return xl_pointers(a, n, k); }
static void* xl_buffer_ranges(uint64_t a, int n, int k) {
    if (!a || n <= 0) return host_ptr(a);
    const NVNbufferRange* in = host_ptr(a);
    NVNbufferRange* out = scratch(k, sizeof *out * (size_t)n);
    for (int i = 0; i < n; i++) out[i] = (NVNbufferRange){host_addr(in[i].address), in[i].size};
    return out;
}
static void* xl_shader_data(uint64_t a, int n, int k) {
    if (!a || n <= 0) return host_ptr(a);
    const NVNshaderData* in = host_ptr(a);
    NVNshaderData* out = scratch(k, sizeof *out * (size_t)n);
    for (int i = 0; i < n; i++) out[i] = (NVNshaderData){host_addr(in[i].data), host_ptr((uint64_t)(uintptr_t)in[i].control)};
    return out;
}
static void* xl_shader_data_ext(uint64_t a, int n, int k) {
    if (!a || n <= 0) return host_ptr(a);
    const shader_data_ext* in = host_ptr(a);
    shader_data_ext* out = scratch(k, sizeof *out * (size_t)n);
    for (int i = 0; i < n; i++) out[i] = (shader_data_ext){host_addr(in[i].data), host_ptr((uint64_t)(uintptr_t)in[i].control), in[i].ext};
    return out;
}
static void* xl_mapping_requests(uint64_t a, int n, int k) {
    if (!a || n <= 0) return host_ptr(a);
    const mapping_request* in = host_ptr(a);
    mapping_request* out = scratch(k, sizeof *out * (size_t)n);
    for (int i = 0; i < n; i++) {
        out[i] = in[i];
        out[i].phys = host_ptr((uint64_t)(uintptr_t)in[i].phys);
    }
    return out;
}

// s: the guest's stack at the call (its arguments past x7 / v7), as a host pointer.
typedef uint64_t (*dispatch_fn)(void* fn, const uint64_t* x, const uint64_t* v, const uint64_t* s, uint64_t* v0);
#define D(name, flags, body)                                                                       \
    static uint64_t d_##name(void* fn, const uint64_t* x, const uint64_t* v, const uint64_t* s,   \
                             uint64_t* v0) {                                                       \
        (void)x; (void)v; (void)s; (void)v0;                                                       \
        body                                                                                       \
    }
#include "nvn_dispatch.inc"
#undef D
typedef struct { const char* name; dispatch_fn d; int flags; } dispatch_entry;
#define D(name, flags, body) {#name, d_##name, flags},
static const dispatch_entry g_dispatch[] = {
#include "nvn_dispatch.inc"
};
#undef D

// The front end's slot table (hle_nvn.c)
typedef struct { _Atomic uint64_t cnt; void* fn; } nvn_slot_t;
extern nvn_slot_t nvn_slot[NVN_NFUNC];
extern void* nvn_big_real[NVN_NFUNC];
extern void* nvn_real[NVN_NFUNC];
extern const char* nvn_names[NVN_NFUNC];
void nvn_unimpl_entry(void);
void nvn_prof_entry(void);
void nvn_big_entry(void);
void nvn_nops_register(void);
void* nvn_nop_fn(void);

_Thread_local uint64_t nvn_direct_guest_lr;
static struct { void* fn; const dispatch_entry* d; int no_lr; } g_slot[NVN_NFUNC];
// EglantinePS5: the hottest calls (a racing game's main thread makes ~28,000 NVN calls a frame), none of which reads nvn_caller() (only copies, clears,
// dispatches, downsamples, render targets, DLSS and shading-rate images do): their call does not write the caller to thread-local storage, which is emulated
// on the console (a function call per access)
static const char* const g_no_lr[] = {
    "nvnCommandBufferBindTexture", "nvnCommandBufferBindTextures", "nvnCommandBufferBindUniformBuffer", "nvnCommandBufferBindUniformBuffers",
    "nvnCommandBufferCallCommands", "nvnCommandBufferCopyCommands", "nvnChannelMaskStateSetChannelMask", "nvnBufferGetAddress", "nvnBufferMap",
    "nvnCommandBufferBindProgram", "nvnCommandBufferBindBlendState", "nvnCommandBufferBindStorageBuffer", "nvnCommandBufferBindStorageBuffers",
    "nvnCommandBufferBindVertexBuffer", "nvnCommandBufferBindVertexBuffers", "nvnCommandBufferBindColorState", "nvnCommandBufferBindDepthStencilState",
    "nvnCommandBufferBindPolygonState", "nvnCommandBufferBindChannelMaskState", "nvnCommandBufferBindMultisampleState",
    "nvnCommandBufferBindVertexAttribState", "nvnCommandBufferBindVertexStreamState", "nvnCommandBufferDrawElements", "nvnCommandBufferDrawArrays",
    "nvnCommandBufferDrawElementsBaseVertex", "nvnCommandBufferDrawElementsInstanced", "nvnCommandBufferDrawArraysInstanced",
    "nvnCommandBufferSetScissor", "nvnCommandBufferSetScissors", "nvnCommandBufferSetViewport", "nvnCommandBufferSetViewports",
    "nvnCommandBufferBindImage", "nvnCommandBufferBindImages", "nvnTexturePoolRegisterTexture", "nvnSamplerPoolRegisterSampler",
};
// The empty implementations of names without a prototype (hle_nvn.c g_nops: the shading-rate calls):
// they take no arguments and return nothing.
static uint64_t d_empty(void* fn, const uint64_t* x, const uint64_t* v, const uint64_t* s, uint64_t* v0) {
    (void)x; (void)v; (void)s; (void)v0;
    ((void (*)(void))fn)();
    return 0;
}
static const dispatch_entry g_empty = {"(empty)", d_empty, 0};

// The game's NVN (nvn_direct_init): the front end and the replay choose NVN2's behaviour by
// dm_sdk_ounce and NVN1's API version by dm_sdk_major (upstream's loader.c reads both from the sdk).
static int g_switch2, g_sdk_major;
int dm_sdk_ounce(void) { return g_switch2; }
int dm_sdk_major(void) { return g_sdk_major; }

void nvn_direct_init(uint8_t* arena, uint64_t guest_size, const nvn_direct_memory* memory,
                     int switch2, int sdk_major) {
    g_arena = (uintptr_t)arena;
    g_guest_size = guest_size;
    g_memory = *memory;
    g_switch2 = switch2 != 0;
    g_sdk_major = sdk_major;
    nvn_nops_register();
    for (int i = 0; i < NVN_NFUNC; i++) {
        void* fn = nvn_slot[i].fn;
        if (fn == (void*)nvn_prof_entry) fn = nvn_real[i];
        if (fn == (void*)nvn_big_entry) fn = nvn_big_real[i];
        if (fn == (void*)nvn_unimpl_entry) fn = NULL;
        for (size_t k = 0; fn && k < sizeof g_dispatch / sizeof *g_dispatch; k++)
            if (!strcmp(g_dispatch[k].name, nvn_names[i])) g_slot[i].d = &g_dispatch[k];
        // Without a dispatch entry: an empty implementation, or a name the hook answers itself
        // (nvnBootstrapLoader, nvnDeviceGetProcAddress: gen_dispatch.py HOOK_OWN).
        if (fn && !g_slot[i].d && fn == nvn_nop_fn()) g_slot[i].d = &g_empty;
        g_slot[i].fn = g_slot[i].d ? fn : NULL;
        g_slot[i].no_lr = 0;
        for (size_t k = 0; k < sizeof g_no_lr / sizeof *g_no_lr; k++) if (!strcmp(nvn_names[i], g_no_lr[k])) g_slot[i].no_lr = 1;
    }
}

int nvn_direct_name_count(void) { return NVN_NFUNC; }
const char* nvn_direct_name(int slot) { return nvn_names[slot]; }
int nvn_direct_implemented(int slot) { return g_slot[slot].fn != NULL; }
int nvn_direct_float_args(int slot) {
    return g_slot[slot].d && (g_slot[slot].d->flags & (NVN_DISPATCH_FLOAT_ARGS | NVN_DISPATCH_FLOAT_RETURN));
}

int nvn_direct_call_blocks(int slot, const uint64_t x[8]) {
    const char* const name = nvn_direct_name(slot);
    if (!strcmp(name, "nvnSyncWait")) {
        const sync_t* const s = host_ptr(x[0]);
        if (s->fenced == NVN_SYNC_NVRM) return !nvn_nvrm_sync_reached(s);   // (EglantinePS5: a decoder's NvRm fences, host1x syncpoints)
        // (EglantinePS5, DM_VK_PIPELINE: nor one the pipeline answers early, mtl_pipe_reached, as nvnSyncWait itself then does)
        return s->fenced && !(s->fenced == 2 ? mtl_wait_acq : mtl_wait)(s->fence, 0) && !mtl_pipe_reached(s->fence);   // (one not fenced yet answers at once: hle_nvn.c)
    }
    if (!strcmp(name, "nvnQueueFinish")) return !mtl_wait(((const queue_t*)host_ptr(x[0]))->last_fence, 0);
    // The image the acquire hands out next (nvn_window.c), until Lichii's composite of it is done on the GPU
    if (!strcmp(name, "nvnWindowAcquireTexture") || !strcmp(name, "nvnQueueAcquireTexture")) {
        const win_t* const w = host_ptr(x[name[3] == 'W' ? 0 : 1]);
        const NVNtexture* const t = w->ntex ? w->tex[w->next % w->ntex] : NULL;
        return t && nvn_direct_present_composite_pending(((const tex_t*)t)->serial);
    }
    // A texture the GPU wrote is read back once everything submitted is done (the game waited for its own work; the replay may still be behind it)
    if (!strcmp(name, "nvnTextureReadTexels") || !strcmp(name, "nvnTextureReadTexelsStrided"))
        return mtl_tex_gpu_owned(((const tex_t*)host_ptr(x[0]))->serial) && !mtl_wait_acq(mtl_last_fence(), 0);
    return 0;
}
// EglantinePS5 (measurement): the game's nvnSyncWait calls that blocked (core/nvn_hook.cpp), their time split by where the fence was (mtl_fence_times):
// [0] not handed to the queue yet (the replay's job queue, its recording, the workers' parts and the encoder), [1] on the queue until the completion thread
// published it done (the GPU, the driver's signal and that thread's wake), [2] from then until the halted call saw it (the guest sleep between its checks),
// [3] not split (the fence unknown, or not done when the wait ended); [4] the window acquire syncs' share of the whole, [5] the waits
static _Atomic uint64_t g_sw[6];
uint64_t nvn_direct_now_ns(void) { return now_ns(); }
void (*nvn_direct_astc_view_help)(void);   // (EglantinePS5, DM_VK_ASTC_VIEW_HELP: nvn_direct.h)
void nvn_direct_sync_wait_note(const uint64_t x[8], uint64_t t0) {
    const uint64_t t1 = now_ns();
    const sync_t* const s = host_ptr(x[0]);
    const uint64_t all = t1 > t0 ? t1 - t0 : 0;
    atomic_fetch_add_explicit(&g_sw[5], 1, memory_order_relaxed);
    mtl_pipe_waited(all);   // (DM_VK_PIPELINE's line)
    if (s->fenced == NVN_SYNC_NVRM) { atomic_fetch_add_explicit(&g_sw[3], all, memory_order_relaxed); return; }   // (a decoder's fences: no replay fence to split by)
    if (s->fenced == 2) atomic_fetch_add_explicit(&g_sw[4], all, memory_order_relaxed);
    if (s->fenced) mtl_ftl_wait(s->fence, t0, t1, s->fenced == 2);   // (DM_VK_FTL: the frame timeline's split of the wait)
    uint64_t q = 0, d = 0;
    if (!s->fenced || !mtl_fence_times(s->fence, &q, &d) || !d || d > t1) { atomic_fetch_add_explicit(&g_sw[3], all, memory_order_relaxed); return; }
    if (d < t0) d = t0;
    if (!q || q > d) q = d;
    if (q < t0) q = t0;
    atomic_fetch_add_explicit(&g_sw[0], q - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_sw[1], d - q, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_sw[2], t1 - d, memory_order_relaxed);
}
void nvn_direct_sync_wait_take(uint64_t out[6]) {
    for (int i = 0; i < 6; i++) out[i] = atomic_exchange_explicit(&g_sw[i], 0, memory_order_relaxed);
}
static _Thread_local struct { int owed; nvn_direct_guest_call call; } g_guest_call;
// EglantinePS5: calls owed on any thread: the take after every NVN call reads the thread's own record only when one is (thread-local storage is emulated on
// the console: a function call per access)
static _Atomic int g_guest_calls_owed;
void nvn_direct_guest_call_owe(uint64_t function, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3) {
    if (g_guest_call.owed) return;
    g_guest_call.owed = 1;
    atomic_fetch_add_explicit(&g_guest_calls_owed, 1, memory_order_release);
    g_guest_call.call = (nvn_direct_guest_call){function, {x0, x1, x2, x3}};
}
int nvn_direct_guest_call_take(nvn_direct_guest_call* call) {
    if (!atomic_load_explicit(&g_guest_calls_owed, memory_order_acquire)) return 0;
    if (!g_guest_call.owed) return 0;
    g_guest_call.owed = 0;
    atomic_fetch_sub_explicit(&g_guest_calls_owed, 1, memory_order_release);
    *call = g_guest_call.call;
    return 1;
}
// EglantinePS5: NVIDIA's NvRm interop (nvn_direct_nvrm.h): Lichii's side, and the calls of the driver's own code a conversion owes, as the guest calls above
static nvn_direct_nvrm g_nvrm;
void nvn_direct_nvrm_init(const nvn_direct_nvrm* nvrm) { g_nvrm = *nvrm; }
uint32_t nvn_direct_nvmap_create(uint64_t address, uint64_t size) { return g_nvrm.nvmap_create ? g_nvrm.nvmap_create(g_nvrm.context, address, size) : 0; }
void nvn_direct_nvmap_drop(uint32_t handle) { if (handle && g_nvrm.nvmap_drop) g_nvrm.nvmap_drop(g_nvrm.context, handle); }
int nvn_direct_syncpoint_reached(uint32_t id, uint32_t value) { return g_nvrm.syncpoint_reached ? g_nvrm.syncpoint_reached(g_nvrm.context, id, value) : 1; }
uint64_t nvn_direct_driver_function(const char* name) { return g_nvrm.driver_function ? g_nvrm.driver_function(g_nvrm.context, name) : 0; }
static _Thread_local struct { int owed; nvn_direct_nvrm_call call; } g_nvrm_call;
static _Atomic int g_nvrm_calls_owed;
void nvn_direct_nvrm_call_owe(const nvn_direct_nvrm_call* call) {
    if (g_nvrm_call.owed) return;
    g_nvrm_call.owed = 1;
    atomic_fetch_add_explicit(&g_nvrm_calls_owed, 1, memory_order_release);
    g_nvrm_call.call = *call;
}
int nvn_direct_nvrm_call_take(nvn_direct_nvrm_call* call) {
    if (!atomic_load_explicit(&g_nvrm_calls_owed, memory_order_acquire)) return 0;
    if (!g_nvrm_call.owed) return 0;
    g_nvrm_call.owed = 0;
    atomic_fetch_sub_explicit(&g_nvrm_calls_owed, 1, memory_order_release);
    *call = g_nvrm_call.call;
    return 1;
}
uint64_t nvn_nvrm_done(uint32_t kind, uint64_t arg, uint64_t x0, const uint8_t* stack, uint32_t bytes);   // hle_nvn.c
uint64_t nvn_direct_nvrm_call_done(uint32_t kind, uint64_t arg, uint64_t x0, const uint8_t* stack, uint32_t bytes) {
    return nvn_nvrm_done(kind, arg, x0, stack, bytes);
}
// EDEN_VIDEO_TRACE=<n> (diagnosis): 900 lines from a film's nth picture on. W: VIC wrote a texture, U: the replay
// copies one VIC wrote, G: the game presents, R: the replay is at that present. Each with the time, a number and,
// for W and U, 64 bytes of the picture at fixed places: the same picture has the same ones
static _Atomic uint64_t g_vt_lo[4]; static _Atomic int g_vt_state; static _Atomic uint32_t g_vt_n;
void nvn_direct_video_trace(char what, const void* mem, uint64_t size, uint64_t number) {
    if (atomic_load_explicit(&g_vt_state, memory_order_relaxed) != 1) return;
    char hex[130] = ""; int known = !mem;
    for (int i = 0; i < 4 && mem; i++) known |= atomic_load(&g_vt_lo[i]) == (uint64_t)(uintptr_t)mem;
    if (!known) return;
    if (atomic_fetch_add(&g_vt_n, 1) >= 900) { atomic_store(&g_vt_state, 2); return; }
    for (int i = 0; i < 64 && mem; i++) snprintf(hex + 2 * i, 3, "%02x", ((const uint8_t*)mem)[size / 64 * (uint64_t)i + 4 * 97]);
    LOG("[nvn] VT %c %.3f %#llx %llu %s", what, (double)now_ns() / 1e6, (unsigned long long)(uintptr_t)mem, (unsigned long long)number, hex);
}
static void video_trace_written(uint64_t address, uint64_t size, uint64_t n) {
    static int64_t from = -1;
    if (from < 0) { const char* e = getenv("EDEN_VIDEO_TRACE"); from = e ? atoll(e) : 0; }
    if (!from) return;
    const uint64_t mem = nvn_direct_host_of(address);
    int i = 0;
    while (i < 4 && atomic_load(&g_vt_lo[i]) != mem) i++;
    if (i == 4) atomic_store(&g_vt_lo[n & 3], mem);
    if (n == (uint64_t)from) atomic_store(&g_vt_state, 1);
    nvn_direct_video_trace('W', (const void*)(uintptr_t)mem, size, n);
}
// The video chip's command lists (cdma_pusher.h): given to it, and done. The console's chip is done with a picture
// long before the GPU comes to a draw given after it, and a game's player may draw without a wait for it; here the
// picture is made by a host thread and came up to 1.3 ms after such a draw. With two textures by turns that
// lasted: every second frame showed its texture's picture before (2, 1, 4, 3, ..). So a submission's replay waits
// for the lists given before it, at most ms
static _Atomic uint64_t g_vw_given, g_vw_done;
void nvn_direct_video_work(int step) {
    if (step > 0) atomic_fetch_add(&g_vw_given, 1);
    else if (step < 0) atomic_fetch_add(&g_vw_done, 1);
    else atomic_store(&g_vw_done, atomic_load(&g_vw_given));
    nvn_direct_video_trace(step > 0 ? 'V' : 'X', NULL, 0, atomic_load(step > 0 ? &g_vw_given : &g_vw_done));
}
void nvn_direct_video_settle(int ms) {
    const uint64_t want = atomic_load(&g_vw_given);
    if (atomic_load(&g_vw_done) >= want) return;
    static uint64_t waits, late, all_ns, most_ns;
    const uint64_t t0 = now_ns();
    int there;
    while (!(there = atomic_load(&g_vw_done) >= want) && now_ns() - t0 < (uint64_t)ms * 1000000ull) { struct timespec ts = {0, 50000}; nanosleep(&ts, NULL); }
    const uint64_t took = now_ns() - t0;
    waits++; late += !there; all_ns += took; if (took > most_ns) most_ns = took;
    nvn_direct_video_trace(there ? 'Z' : 'z', NULL, 0, took / 1000);
    if (waits <= 2 || !(waits & 1023)) LOG("[nvn] a film's picture waited for before a draw %llu times, %.2f ms each, the longest %.2f, %llu not there in %d ms (DM_VK_VIDEO_WAIT)", (unsigned long long)waits,
        (double)all_ns / (double)waits / 1e6, (double)most_ns / 1e6, (unsigned long long)late, ms);
}
// VIC's writes, as a CPU write (nvn_tracking.c), with their own count for the interop's log line (hle_nvn.c)
static _Atomic uint64_t g_video_writes, g_video_bytes;
void nvn_direct_video_written(uint64_t address, uint64_t size) {
    const uint64_t n = atomic_fetch_add_explicit(&g_video_writes, 1, memory_order_relaxed) + 1;
    atomic_fetch_add_explicit(&g_video_bytes, size, memory_order_relaxed);
    video_trace_written(address, size, n);
    nvn_direct_cpu_written(address, size);
    if (n <= 2 || !(n & (n - 1)))
        LOG("[nvn] NvRm: VIC wrote texture memory %#llx+%#llx (%llu writes, %llu MiB so far): its textures are uploaded again", (unsigned long long)address,
            (unsigned long long)size, (unsigned long long)n, (unsigned long long)(atomic_load_explicit(&g_video_bytes, memory_order_relaxed) >> 20));
}
volatile int nvn_direct_guest_trace_pending;
static _Atomic(const char*) g_guest_trace_what; static _Atomic int g_guest_traces;
void nvn_direct_guest_trace(const char* what) {
    static int on = -1; if (on < 0) { const char* e = getenv("DM_NVN_GUEST_TRACE"); on = !(e && *e == '0'); }
    if (!on || atomic_fetch_add(&g_guest_traces, 1) >= 6) return;
    atomic_store(&g_guest_trace_what, what); nvn_direct_guest_trace_pending = 1;
}
const char* nvn_direct_guest_trace_take(void) {
    nvn_direct_guest_trace_pending = 0;
    return atomic_exchange(&g_guest_trace_what, NULL);
}
uint64_t nvn_direct_call(int slot, const uint64_t x[8], const uint64_t v[8], uint64_t sp, uint64_t lr, uint64_t* v0) {
    if (!g_slot[slot].no_lr) nvn_direct_guest_lr = lr;
    return g_slot[slot].d->d(g_slot[slot].fn, x, v, (const uint64_t*)host_ptr(sp), v0);
}

// nvnDeviceGetInteger: the game's own NVN2 driver's answers, as Lichii captured them or read the
// constants among them from its code (hle_nvn.c asks dm_sdk_nvn2_item before its table).
enum { DEVICE_ITEMS = 0x100 };
static int g_item_known[DEVICE_ITEMS], g_item_value[DEVICE_ITEMS];
void nvn_direct_set_device_integer(unsigned item, int value) {
    if (item >= DEVICE_ITEMS) return;
    g_item_value[item] = value;
    g_item_known[item] = 1;
}
int dm_sdk_nvn2_item(unsigned item, int* out) {
    if (item >= DEVICE_ITEMS || !g_item_known[item]) return 0;
    *out = g_item_value[item];
    return 1;
}
