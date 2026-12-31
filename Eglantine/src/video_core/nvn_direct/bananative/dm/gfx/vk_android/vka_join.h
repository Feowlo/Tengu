// SPDX-License-Identifier: GPL-3.0-or-later
// DM_VK_SSBO_JOIN_KB (live, default 1024; 0 = as before): a storage buffer the game gives by its address alone (its size is
// not known) whose placed segment ends soon after that address. Included by vka_exec.c only
// (vka_draw.c, which binds, is built once per recording thread).
//
// Such a buffer is bound as far as its segment goes. A pool lies in several segments, placed at different times, and a range
// the game gives with its size is made one of them (vka_mem.c span_merge); without a size nobody asked for that. The GPU then
// drops what a shader writes past the segment's end and reads zeros there: of three lists a game fills in turn, two ended
// 8 KiB in, and what was scattered from them was there in one frame of three.
//
// The bytes after the address, as far as its pool goes and at most this many, are now asked for as a range with a size is:
// placed, and made one segment. Not while a submission is recorded (its commands may name the segments that are replaced):
// noted at the bind, done before the next submission begins. The bind itself takes what is there.
#pragma once

enum { JOIN_N = 64, JOIN_REST = 600 };
uint64_t vka_frame(void);
void mtl_pool_need(const void *addr, uint64_t len, const char *why);
static struct { uint64_t addr; uint64_t run; } g_join[JOIN_N];
static int g_njoin;
static struct { uint64_t addr, run, frame; } g_join_done[256];   // asked for already, and how far it went: not again for JOIN_REST frames until that changes
static pthread_mutex_t g_join_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_join_waits;
static uint64_t join_reach(void) { const int kb = VKA_ENV("DM_VK_SSBO_JOIN_KB", 1024); return kb > 0 ? (uint64_t)kb << 10 : 0; }

void vka_join_note(uint64_t addr, uint64_t run) {   // (vka_draw.c ssbo_desc, any recording thread)
    if (run >= join_reach()) return;
    const unsigned at = (unsigned)((addr >> 4) * 0x9E3779B97F4A7C15ull >> 56);
    pthread_mutex_lock(&g_join_mu);
    int known = g_join_done[at].addr == addr && g_join_done[at].run == run && vka_frame() - g_join_done[at].frame < JOIN_REST;
    for (int i = 0; i < g_njoin && !known; i++) known = g_join[i].addr == addr;
    if (!known && g_njoin < JOIN_N) {
        g_join[g_njoin].addr = addr;
        g_join[g_njoin++].run = run;
        atomic_store(&g_join_waits, 1);
    }
    pthread_mutex_unlock(&g_join_mu);
}

// Before a submission is recorded (vka_ctl_sub)
void vka_join_run(void) {
    if (!atomic_load_explicit(&g_join_waits, memory_order_relaxed)) return;
    __typeof__(g_join[0]) list[JOIN_N];
    pthread_mutex_lock(&g_join_mu);
    const int n = g_njoin;
    memcpy(list, g_join, sizeof list);
    g_njoin = 0;
    atomic_store(&g_join_waits, 0);
    pthread_mutex_unlock(&g_join_mu);
    for (int i = 0; i < n; i++) {
        const uint64_t addr = list[i].addr, reach = join_reach();
        uint64_t in = 0;   // of the bytes after addr, how many are its pool's (whole KiB)
        for (uint64_t step = reach; step >= 1024; step >>= 1)
            while (in + step <= reach && vka_pool_has(addr, in + step)) in += step;
        if (in > list[i].run) mtl_pool_need((const void *)(uintptr_t)nvn_direct_host_of(addr), in, "a storage buffer of unknown size");
        VkBuffer b;
        VkDeviceSize o;
        const uint64_t run = vka_addr_run(addr, reach ? reach : 1, &b, &o);
        const unsigned at = (unsigned)((addr >> 4) * 0x9E3779B97F4A7C15ull >> 56);
        pthread_mutex_lock(&g_join_mu);
        g_join_done[at].addr = addr;
        g_join_done[at].run = run;
        g_join_done[at].frame = vka_frame();
        pthread_mutex_unlock(&g_join_mu);
        static _Atomic int said;
        if (in > list[i].run && atomic_fetch_add(&said, 1) < 24)
            VLOG("storage buffer at %#llx, size not known: %#llx bytes lay in its segment, %#llx in its pool; %#llx now (DM_VK_SSBO_JOIN_KB)", (unsigned long long)addr,
                 (unsigned long long)list[i].run, (unsigned long long)in, (unsigned long long)run);
    }
}
