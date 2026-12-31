// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: the replay workers' command buffers, made when a submission first needs them (vka_exec.c, pw_ready1 and pw_loop_sh).
//
// Each worker had all of its 256 (32 for each of 8 slots) from its first segment, and the driver gives a command buffer 80 KiB for its words
// when it is made: 60 MiB of the heap for three workers, from the moment the first scene needed them until the game ended (an adventure game,
// a horror game and an older open-world game: cs_streams from 150 to over 900, cs_held from 20-30 to 84-102 MiB), most of it never written.
// Now a slot has 4 at first and one more each time a submission gives the worker more segments than any before.
//
// Only with the shared queue (DM_VK_PW_SHARE, the default): there the worker takes its command buffers itself, and a Vulkan command pool must
// not be used by two threads at once. DM_VK_PW_CB_LAZY=0: all of them at once, as before.
#pragma once
#include <time.h>
#include "vka.h"

static unsigned pw_cbs_first(int shared, unsigned all) {
    const unsigned first = 4;
    return shared && VKA_ENV("DM_VK_PW_CB_LAZY", 1) > 0 && first < all ? first : all;
}
static int pw_cbs_make(VkCommandPool pool, VkCommandBuffer *out, unsigned n) {
    const VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = n};
    return vk.vkAllocateCommandBuffers(V.dev, &ai, out) == VK_SUCCESS;
}
// The worker's thread. A refusal is waited out: the segment has no other place to go, and memory comes back within frames.
static VkCommandBuffer pw_cb_take(VkCommandPool pool, VkCommandBuffer *cb, _Atomic uint64_t *made) {
    for (unsigned tries = 0; !*cb; tries++) {
        if (pw_cbs_make(pool, cb, 1)) { atomic_fetch_add_explicit(made, 1, memory_order_relaxed); break; }
        *cb = VK_NULL_HANDLE;
        if (tries % 1000 == 0) VRED("parallel translation: no memory for a worker's command buffer (asked %u times)", tries + 1);
        const struct timespec pause = {0, 1000000};
        nanosleep(&pause, NULL);
    }
    return *cb;
}
