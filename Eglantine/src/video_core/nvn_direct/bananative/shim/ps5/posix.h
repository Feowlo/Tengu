// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// PS5 (EglantinePS5): the Linux and Bionic calls Banana Native's code makes that the console's
// FreeBSD-like C library does not declare, included ahead of every C file of the target
// (CMakeLists.txt), so upstream's files stay as they are. What needs code is in
// dm/host/plat/plat_ps5.c; the thread names go through nvn_direct_log.cpp to the emulator.
#pragma once
#if defined(__PROSPERO__)
// The system's own declarations first: the stand-ins below are macros over some of their names.
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <unistd.h>

// ---- Thread names ----
// pthread_setname_np(pthread_self(), name), the one form the code uses: the emulator names the
// thread (Common::SetCurrentThreadName), which on the console also places it on the CPUs its
// kind of thread runs on (headless/performance.cpp RegisterWorker). Every caller names itself.
void nvn_direct_ps5_thread_name(const char *name);   // nvn_direct_log.cpp
static inline int nvn_direct_ps5_setname(pthread_t thread, const char *name) {
    (void)thread;
    nvn_direct_ps5_thread_name(name);
    return 0;
}
#define pthread_setname_np(thread, name) nvn_direct_ps5_setname((thread), (name))

// ---- New threads ----
// A thread takes its creator's scheduling on the console, and most of this code's threads are
// made from an NVN call, which runs on an emulated core: at the cores' priority, on the one CPU
// that core is pinned to. They start as the emulator's other threads do instead (default
// priority, the shared CPUs, a stack the shader recompiler fits in): nvn_direct_log.cpp.
int nvn_direct_ps5_pthread_create(pthread_t *out, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);
#define pthread_create(out, attr, fn, arg) nvn_direct_ps5_pthread_create((out), (attr), (fn), (arg))

// ---- Thread IDs ----
// Linux's gettid: the kernel's ID of the calling thread (libkernel's pthread_getthreadid_np,
// declared here because <pthread_np.h> brings <sys/cpuset.h> and its CPU_* macros).
int pthread_getthreadid_np(void);
static inline pid_t gettid(void) { return (pid_t)pthread_getthreadid_np(); }

// ---- Placement and priorities: the emulator's ----
// The port places a thread when it is named (above), so the replay's placement experiments
// (DM_VK_AFF_REPLAY, DM_VK_AFF_ALL: vka_worker.c) change nothing here.
typedef struct { uint64_t bits; } nvn_direct_ps5_cpu_set;
#define cpu_set_t nvn_direct_ps5_cpu_set
#define CPU_ZERO(set) ((set)->bits = 0)
#define CPU_SET(cpu, set) ((set)->bits |= 1ull << ((cpu) & 63))
static inline int sched_setaffinity(pid_t tid, size_t size, const cpu_set_t *set) {
    (void)tid; (void)size; (void)set;
    return 0;
}
// setpriority(PRIO_PROCESS, 0 or a thread ID, nice) sets one thread's nice value on Linux, which
// is what the code means (its compile threads at 10, its frame threads at -8). On FreeBSD the
// same call sets the whole process's: nothing is done instead, and every thread reads as 0.
// The calling thread's own value is given to the emulator (nvn_direct_ps5_thread_nice): a thread
// asked to be nice runs below the others, which is what keeps the compile threads from taking
// the CPUs the frame's threads and the emulator's own share.
void nvn_direct_ps5_thread_nice(int value);   // nvn_direct_log.cpp
static inline int nvn_direct_ps5_setpriority(int which, int who, int value) {
    (void)which;
    if (who == 0 || who == (int)pthread_getthreadid_np()) nvn_direct_ps5_thread_nice(value);
    return 0;
}
static inline int nvn_direct_ps5_getpriority(int which, int who) {
    (void)which; (void)who;
    return 0;
}
#define setpriority(which, who, value) nvn_direct_ps5_setpriority((which), (int)(who), (value))
#define getpriority(which, who) nvn_direct_ps5_getpriority((which), (int)(who))

// ---- Raising a thread another one waits for (vka_perf.c vka_boost) ----
// setpriority on another thread's ID does nothing here (above: the shim drops it, FreeBSD's call would set the whole process),
// so a frame path that waited for a nice thread's job (priority 767, below the game's 700) waited for a thread that got no
// CPU while the game's threads had work. A thread that asked to be nice is registered with its pthread_t (nvn_direct_log.cpp),
// and a waiter raises it to its own priority (pthread_setschedparam on that pthread_t) until it is done waiting; when the
// console refuses that, the raise is left to the thread itself, which takes it at its next nvn_direct_ps5_prio_poll.
// boost: 0 = not a registered nice thread, 1 = raised, 2 = left to its poll, 3 = it runs at the caller's priority or above already (nothing set;
// _unboost is still owed, as for 1 and 2)
int nvn_direct_ps5_boost(int tid);
void nvn_direct_ps5_unboost(int tid);
void nvn_direct_ps5_prio_poll(void);
#endif
