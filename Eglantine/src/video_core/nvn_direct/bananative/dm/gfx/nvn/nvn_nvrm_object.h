// SPDX-FileCopyrightText: Copyright 2026 Tengu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Part of hle_nvn.c.
#pragma once

// EglantinePS5: NVN2's driver has no code for the two conversions below, so they read and write the NvRm library's
// sync object here (the game's system library's code reads it so): the count of fences at 0x0c, room for how many
// in the object at 0x10, and from 0x24 a fence (syncpoint, value) every 0x18 bytes.
enum { NVRM_OBJ_COUNT = 0x0c, NVRM_OBJ_ROOM = 0x10, NVRM_OBJ_FENCES = 0x24, NVRM_OBJ_STEP = 0x18, NVRM_DECODER_SYNCPOINT = 1 };
// The game's video player takes the first fence out of it and stops the program when there is none. The replay's
// GPU work has no syncpoint: it is waited for here (the copy of one video frame), and the fence is one long
// reached, on the decoder's syncpoint.
static void nvrm_wait_drawn(const nvrm_sync_t *o);
static int nvrm_object_from_sync(const nvrm_sync_t *o, uint64_t nvrm) {
    uint8_t *const obj = (uint8_t *)(uintptr_t)nvn_direct_host_of(nvrm);
    uint32_t room = 0;
    if (!obj) return 0;
    memcpy(&room, obj + NVRM_OBJ_ROOM, 4);
    nvrm_wait_drawn(o);
    const int given = o->fenced == NVN_SYNC_NVRM && o->nrm;
    const uint32_t fence[2] = {given ? o->rm[0][0] : NVRM_DECODER_SYNCPOINT, given ? o->rm[0][1] : 0};
    const uint32_t count = room ? 1 : 0;
    nvn_dirty_object_written(obj, NVRM_OBJ_FENCES + 8);
    memcpy(obj + NVRM_OBJ_COUNT, &count, 4);
    if (count) memcpy(obj + NVRM_OBJ_FENCES, fence, 8);
    return 1;
}
// The GPU work a game gives a video's next picture to wait for: the frame that samples the texture it is written
// over. The replay copies the texture when it records that frame, so a picture written before is shown in its
// place, and the frames come 1, 4, 3, 6, 5, .. (two textures by turns). Waited for here, as VIC would.
// DM_NVN_NVRM_DRAWN_WAIT=0: not (as before 2026-12-31).
static void nvrm_wait_drawn(const nvrm_sync_t *o) {
    static _Atomic uint64_t calls, unfenced, early, waited_ns;
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_NVN_NVRM_DRAWN_WAIT"); on = !e || !*e || atoi(e); }
    const uint64_t n = atomic_fetch_add(&calls, 1) + 1;
    if (o->fenced == NVN_SYNC_NVRM) return;
    if (!o->fenced) atomic_fetch_add(&unfenced, 1);
    else if (!mtl_wait(o->fence, 0)) {
        atomic_fetch_add(&early, 1);
        const uint64_t t0 = now_ns();
        if (on && !mtl_wait(o->fence, 100000000ull)) {
            static int late;
            if (!late++) LOG("[RED] NvRm: a video frame's copy was not done in 100 ms: not waited for");
        }
        atomic_fetch_add(&waited_ns, now_ns() - t0);
    }
    if (n <= 2 || !(n & 511)) LOG("[nvn] NvRm: %llu video pictures asked for, %llu of them before the frame sampling the texture was drawn (%.2f ms waited each%s), %llu with no fence", (unsigned long long)n,
        (unsigned long long)early, early ? (double)waited_ns / (double)early / 1e6 : 0.0, on ? "" : ": DM_NVN_NVRM_DRAWN_WAIT=0", (unsigned long long)unfenced);
}
static void nvrm_object_to_sync(uint64_t nvrm, nvrm_sync_t *o) {
    const uint8_t *const obj = (const uint8_t *)(uintptr_t)nvn_direct_host_of(nvrm);
    uint32_t count = 0, room = 0;
    if (!obj) return;
    memcpy(&count, obj + NVRM_OBJ_COUNT, 4); memcpy(&room, obj + NVRM_OBJ_ROOM, 4);
    for (uint32_t i = 0; i < count && i < room && room <= 1 && i < NVN_NVRM_FENCES; i++) {
        memcpy(o->rm[i], obj + NVRM_OBJ_FENCES + i * NVRM_OBJ_STEP, 8);
        o->nrm = i + 1;
    }
}
