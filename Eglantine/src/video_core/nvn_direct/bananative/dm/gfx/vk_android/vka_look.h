// SPDX-License-Identifier: GPL-3.0-or-later
// DM_VK_DISPATCH_LOOK=<file> (diagnostic, live, off): with DM_VK_DISPATCH_LOG=2, the bytes of the buffers a dispatch binds,
// as the CPU sees them when it is recorded (what an earlier frame left in them), are added to the file. Included by
// vka_draw.c only. One entry: frame, shader key, dispatch, binding, address, size bound (0: unknown), bytes that follow,
// written or not (8 bytes each), then the bytes.
// DM_VK_DISPATCH_LOOK_KEY=<key>[,<key>...] (diagnostic, live, off): only these shaders' buffers, up to 4 MiB of each.
#pragma once

enum { LOOK_UNSIZED = 0x50000, LOOK_MAX = 0x60000, LOOK_ENTRIES = 1500, LOOK_KEYED = 4 << 20 };

static void look_buffer(uint64_t frame, uint64_t key, uint64_t di, const vka_res *r) {
    static int entries;
    const char *path = getenv("DM_VK_DISPATCH_LOOK");
    if (!path || !*path || entries >= LOOK_ENTRIES || !r->addr) return;
    const char *only = getenv("DM_VK_DISPATCH_LOOK_KEY"); const int keyed = only && *only;
    char name[20]; snprintf(name, sizeof name, "%016llx", (unsigned long long)key);
    if (keyed && !strstr(only, name)) return;
    const size_t most = keyed ? LOOK_KEYED : LOOK_MAX;
    size_t n = r->size ? (size_t)r->size : keyed ? LOOK_KEYED : LOOK_UNSIZED;
    if (n > most) n = most;
    void *bytes = malloc(n);
    if (!bytes) return;
    while (n >= 0x10000 && !cpu_read(r->addr, bytes, n)) n /= 2;   // (the memory ends sooner)
    if (n < 0x10000 && !cpu_read(r->addr, bytes, n)) { free(bytes); return; }
    FILE *f = fopen(path, "ab");
    if (f) {
        const uint64_t head[8] = {frame, key, di, r->binding, r->addr, r->size, n, (r->flags & DMSH_VK_BF_RW) != 0};
        fwrite(head, sizeof head, 1, f);
        fwrite(bytes, n, 1, f);
        fclose(f);
        entries++;
    }
    free(bytes);
}

// DM_VK_DISPATCH_RING=<shader key> (diagnostic, live, off): the unsized buffers that shader writes are watched by a thread of
// their own for three seconds: a line at every change of a buffer's first words (who emptied it, when the GPU filled it),
// and one at every recording of a dispatch that writes it.
#include <pthread.h>
#include <unistd.h>
enum { RING_N = 4, RING_LINES = 1200, RING_US = 3000000 };
static struct { _Atomic uint64_t at[RING_N]; _Atomic int n, lines; } g_ring;
static double ring_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)(t.tv_sec % 10000) * 1e3 + (double)t.tv_nsec / 1e6; }
// A finished list, whole, 12 ms after its count came (long before the game reads it): added to DM_VK_DISPATCH_LOOK's file as
// one more entry of its form (binding 100 + the buffer's number).
static void ring_keep(int i, uint64_t at, uint32_t count, uint64_t frame) {
    const char *path = getenv("DM_VK_DISPATCH_LOOK");
    static int kept;
    if (!path || !*path || kept >= 24) return;
    const size_t n = 16 + 20000 * 16;
    void *bytes = malloc(n);
    if (bytes && cpu_read(at, bytes, n)) {
        FILE *f = fopen(path, "ab");
        if (f) {
            const uint64_t head[8] = {frame, 0, count, 100 + (uint64_t)i, at, 0, n, 1};
            fwrite(head, sizeof head, 1, f);
            fwrite(bytes, n, 1, f);
            fclose(f);
            kept++;
        }
    }
    free(bytes);
}
static void *ring_watch(void *none) {
    (void)none;
    uint32_t was[RING_N][8] = {{0}};
    double due[RING_N] = {0};
    const double end = ring_ms() + RING_US / 1e3;
    uint64_t vka_frame(void);
    while (ring_ms() < end && atomic_load(&g_ring.lines) < RING_LINES) {
        for (int i = 0, n = atomic_load(&g_ring.n); i < n && i < RING_N; i++) {
            uint32_t now[8], last[4] = {0};
            const uint64_t at = atomic_load(&g_ring.at[i]);
            if (at && due[i] > 0 && ring_ms() >= due[i]) { due[i] = 0; ring_keep(i, at, was[i][0], vka_frame()); }
            if (!at || !cpu_read(at, now, sizeof now) || !memcmp(now, was[i], sizeof now)) continue;
            memcpy(was[i], now, sizeof now);
            due[i] = now[0] && now[0] < 20000 ? ring_ms() + 12 : 0;
            if (now[0] && now[0] < 20000) cpu_read(at + 16 * (uint64_t)now[0], last, sizeof last);
            atomic_fetch_add(&g_ring.lines, 1);
            VLOG("ring %d %.3f ms frame %llu: %u %u %u %u | %08x %08x %08x %08x | last %08x %08x %08x %08x", i, ring_ms(), (unsigned long long)vka_frame(),
                 now[0], now[1], now[2], now[3], now[4], now[5], now[6], now[7], last[0], last[1], last[2], last[3]);
        }
        usleep(200);
    }
    VLOG("ring: watched");
    return NULL;
}
static void ring_note(uint64_t frame, uint64_t key, uint64_t di, const vka_res *r) {
    const char *want = getenv("DM_VK_DISPATCH_RING");
    if (!want || !*want || r->size || !(r->flags & DMSH_VK_BF_RW) || strtoull(want, NULL, 16) != key) return;
    int i = 0, n = atomic_load(&g_ring.n);
    while (i < n && atomic_load(&g_ring.at[i]) != r->addr) i++;
    if (i == RING_N) return;
    if (i == n) {
        atomic_store(&g_ring.at[i], r->addr);
        atomic_store(&g_ring.n, n + 1);
        pthread_t th;
        if (n == 0 && !pthread_create(&th, NULL, ring_watch, NULL)) pthread_detach(th);
    }
    if (atomic_fetch_add(&g_ring.lines, 1) < RING_LINES)
        VLOG("ring %d %.3f ms frame %llu: dispatch %llu recorded", i, ring_ms(), (unsigned long long)frame, (unsigned long long)di);
}
