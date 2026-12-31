// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_STALL_GUEST, live, default 1; 0: not): the guest cores' CPUs too for the compile threads while a draw waits (DM_VK_STALL_WIDE). Included
// by vka_perf.c alone.
//
// How many of a frame's new programs are compiled at once in a cold race (kb593, 25 frames of 26.9 s that waited 23.4 s for pipelines): 3-5 worker jobs. A
// frame of 2893 ms with 41 programs had 5.0 jobs and 4.9 CPUs' time (14.3 s of CPU): every CPU the gate may give out, on five cores, two of them shared by two
// jobs. Every guest core was idle for 2321 ms of the same frame: the game waits for it. So the CPUs of guest cores 0-2, 4 and 5 count as others' (not core 3's:
// the system's services), and there are more shader-ahead workers on the PS5 to use them (DM_VK_SHADER_AHEAD_THREADS, 10; the gate keeps them waiting outside a
// stall). The compile threads keep the lowest priority there, so a guest thread that wakes takes its CPU at once; the one the replay thread waits for
// is raised, as on every CPU. Not while the memory pool is under its target (vka_pool_low): each large compile takes up to ~100 MiB
unsigned long long eden_compile_guest_cpus(void) __attribute__((weak));   // headless/performance.cpp
static uint64_t stall_guest_cpus(int wide) {
    return wide == 1 && eden_compile_guest_cpus && VKA_ENV("DM_VK_STALL_GUEST", 1) > 0 && !vka_pool_low() ? eden_compile_guest_cpus() : 0;
}
