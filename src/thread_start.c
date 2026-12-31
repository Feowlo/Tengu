// SPDX-License-Identifier: GPL-3.0-or-later
// Every thread the app starts (pthread_create, std::thread, FFmpeg's, Mesa's) goes through here.
//
// A thread needs a stack, and that is what ran out, not the number of threads. The platform library
// (libps5platform, threads.c) gives a thread that asks for less than 2 MiB a stack of 2 MiB of direct
// memory, and when the pool refuses it, one of libkernel's, from flexible memory; a thread that asks for
// 2 MiB or more gets libkernel's at once. The guest threads' fiber stacks (headless/fiber_stack.h) had
// taken all the flexible memory there was to map 3 s into every game, so in the moments when the pool and
// its reserve were empty as well (a game's loading), no thread could start: EAGAIN. A sports game's
// intro video never opened (run 440), and it played without sound (run 422).
//   - The fiber stacks and the threads that ask for 2 MiB leave EDEN_FIBER_FLEX_KEEP_MIB (default 32) of the
//     mappable flexible memory alone (eden_flex_room): what the platform library falls back to.
//   - A refused thread is tried again for ~0.2 s (EDEN_THREAD_RETRY=0: not), each refusal is logged with
//     what was short (EDEN_THREAD_REFUSED), and threads are counted (EDEN_THREADS, headless/performance.cpp).
// The link calls this file instead of the platform library's wrap, which keeps the name
// ps5_stack_pthread_create in the copy tools/radv-link-eden.sh makes; its join and detach stay as they are.
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>

int ps5_stack_pthread_create(pthread_t *thread, const pthread_attr_t *attributes, void *(*start)(void *), void *argument);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t from, int64_t to, size_t alignment, int64_t *start, size_t *size);
size_t eden_pool_reserve_held(void);           /* src/direct_memory.c */
const char *eden_current_thread_name(void);    /* headless/performance.cpp */
extern const char __eden_text_start[] __attribute__((weak));

#define EDEN_STACK_BYTES ((size_t)2 << 20) /* the platform library's stacks */

static _Atomic unsigned eden_threads_live, eden_threads_peak, eden_threads_made, eden_threads_refused, eden_threads_late,
    eden_threads_failed;

/* The live threads, their peak, all started so far, refused starts, those that started on a later try, those that never did. */
void eden_thread_counts(unsigned out[6]) {
  out[0] = atomic_load_explicit(&eden_threads_live, memory_order_relaxed);
  out[1] = atomic_load_explicit(&eden_threads_peak, memory_order_relaxed);
  out[2] = atomic_load_explicit(&eden_threads_made, memory_order_relaxed);
  out[3] = atomic_load_explicit(&eden_threads_refused, memory_order_relaxed);
  out[4] = atomic_load_explicit(&eden_threads_late, memory_order_relaxed);
  out[5] = atomic_load_explicit(&eden_threads_failed, memory_order_relaxed);
}

/* Can `bytes` of flexible memory still be mapped? Asked of the kernel by mapping them: sceKernelAvailableFlexibleMemorySize
 * counts only pages in use (it said 204 MiB while 2 MiB could not be mapped). Nothing is touched, so no page is taken. */
int eden_flex_room(size_t bytes) {
  const int saved = errno;
  void *const at = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (at != MAP_FAILED) munmap(at, bytes);
  errno = saved;
  return at != MAP_FAILED;
}
/* What the fiber stacks and the threads with stacks of 2 MiB leave (0: they take all, as before). */
size_t eden_flex_keep(void) {
  static _Atomic long keep = -1;
  long mib = atomic_load_explicit(&keep, memory_order_relaxed);
  if (mib < 0) {
    const char *const value = getenv("EDEN_FIBER_FLEX_KEEP_MIB");
    mib = value != NULL && *value != 0 ? strtol(value, NULL, 10) : 32;
    if (mib < 0) mib = 0;
    atomic_store_explicit(&keep, mib, memory_order_relaxed);
  }
  return (size_t)mib << 20;
}

struct eden_thread_begin {
  void *(*start)(void *);
  void *argument;
};
static void eden_thread_ended(void *unused) {
  (void)unused;
  atomic_fetch_sub_explicit(&eden_threads_live, 1, memory_order_relaxed);
}
static void *eden_thread_run(void *opaque) {
  const struct eden_thread_begin begin = *(const struct eden_thread_begin *)opaque;
  void *result;
  free(opaque);
  pthread_cleanup_push(eden_thread_ended, NULL); /* (pthread_exit too) */
  result = begin.start(begin.argument);
  pthread_cleanup_pop(1);
  return result;
}

/* Attributes that ask for exactly the platform library's stack size and place none: the same thread can have its stack
 * from the pool instead (attributes without a size). */
static int eden_asks_for_own_size(const pthread_attr_t *attributes) {
  void *address = NULL;
  size_t size = 0;
  if (attributes == NULL) return 0;
  if (pthread_attr_getstackaddr(attributes, &address) == 0 && address != NULL) return 0;
  return pthread_attr_getstacksize(attributes, &size) == 0 && size == EDEN_STACK_BYTES;
}
static int eden_without_size(const pthread_attr_t *attributes, pthread_attr_t *copy) {
  int value;
  struct sched_param parameter;
  if (pthread_attr_init(copy) != 0) return 0;
  if (pthread_attr_getdetachstate(attributes, &value) == 0) pthread_attr_setdetachstate(copy, value);
  if (pthread_attr_getinheritsched(attributes, &value) == 0) pthread_attr_setinheritsched(copy, value);
  if (pthread_attr_getschedpolicy(attributes, &value) == 0) pthread_attr_setschedpolicy(copy, value);
  if (pthread_attr_getschedparam(attributes, &parameter) == 0) pthread_attr_setschedparam(copy, &parameter);
  return 1;
}

/* (EglantinePS5) EDEN_THREAD_FLEX_KEEP_MIB (default 96; 0: as before): a thread that leaves its stack's size to the platform
 * library, or asks for less than 2 MiB, gets libkernel's 2 MiB from flexible memory instead of 2 MiB of the pool, while that
 * much flexible memory can still be mapped after it. The app has 111-123 threads: 232 MiB of the pool. The flexible memory
 * was the fiber stacks', which take ~41 MiB of it since EDEN_FIBER_STACK_KIB; with that at 0 this is 0
 * too, unless it is set.
 * The threads start first, so what is kept is the fibers' stacks, their growth and eden_flex_keep's. */
static _Atomic unsigned eden_threads_flex, eden_threads_flex_refused;
void eden_thread_flex_counts(unsigned out[2]) { /* stacks of that kind so far; refused, then from the pool */
  out[0] = atomic_load_explicit(&eden_threads_flex, memory_order_relaxed);
  out[1] = atomic_load_explicit(&eden_threads_flex_refused, memory_order_relaxed);
}
static size_t eden_thread_flex_keep(void) { /* (asked each time: the first threads start before env.txt is read) */
  const char *const value = getenv("EDEN_THREAD_FLEX_KEEP_MIB"), *const fibers = getenv("EDEN_FIBER_STACK_KIB");
  const long mib = value != NULL && *value != 0 ? strtol(value, NULL, 10)
                   : fibers != NULL && *fibers != 0 && strtol(fibers, NULL, 10) <= 0 ? 0 : 96;
  return mib > 0 ? (size_t)mib << 20 : 0;
}
/* Attributes that leave the stack to the platform library (none placed, no size of 2 MiB or more). */
static int eden_leaves_size(const pthread_attr_t *attributes) {
  void *address = NULL;
  size_t size = 0;
  if (attributes == NULL) return 1;
  if (pthread_attr_getstackaddr(attributes, &address) == 0 && address != NULL) return 0;
  return pthread_attr_getstacksize(attributes, &size) == 0 && size < EDEN_STACK_BYTES;
}
static int eden_with_size(const pthread_attr_t *attributes, pthread_attr_t *copy) {
  if (attributes == NULL ? pthread_attr_init(copy) != 0 : !eden_without_size(attributes, copy)) return 0;
  if (pthread_attr_setstacksize(copy, EDEN_STACK_BYTES) == 0) return 1;
  pthread_attr_destroy(copy);
  return 0;
}

static void eden_thread_told(const char *what, int result, unsigned tries, void *(*start)(void *), const void *caller) {
  static _Atomic unsigned lines;
  if (atomic_fetch_add_explicit(&lines, 1, memory_order_relaxed) >= 64) return;
  int64_t at = 0;
  size_t largest = 0;
  const int64_t total = sceKernelGetDirectMemorySize();
  if (total > 0) sceKernelAvailableDirectMemorySize(0, total, 0x4000, &at, &largest);
  const int flexible = eden_flex_room(EDEN_STACK_BYTES + 0x8000);
  const uintptr_t text = (uintptr_t)__eden_text_start;
  /* (With room for a stack in either memory now, it was the moment, or, if it goes on, the kernel's own limit.) */
  fprintf(stderr,
          "EDEN_THREAD_REFUSED %s error=%d tries=%u by=\"%s\" start=eboot+0x%lx caller=eboot+0x%lx threads=%u peak=%u "
          "pool_largest_mib=%zu pool_reserve_mib=%zu flexible_stack=%d short_of=%s\n",
          what, result, tries, eden_current_thread_name(), (unsigned long)((uintptr_t)start - text),
          (unsigned long)((uintptr_t)caller - text), atomic_load(&eden_threads_live), atomic_load(&eden_threads_peak),
          largest >> 20, eden_pool_reserve_held() >> 20, flexible,
          flexible || largest >= EDEN_STACK_BYTES ? "nothing_now" : "stack_memory");
}

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attributes, void *(*start)(void *), void *argument) {
  static const long waits_ms[] = {2, 8, 20, 50, 100};
  static _Atomic int retry = -1;
  const void *const caller = __builtin_return_address(0);
  struct eden_thread_begin *const begin = malloc(sizeof *begin);
  if (begin == NULL) return EAGAIN;
  begin->start = start;
  begin->argument = argument;
  if (atomic_load_explicit(&retry, memory_order_relaxed) < 0) {
    const char *const value = getenv("EDEN_THREAD_RETRY");
    atomic_store_explicit(&retry, value != NULL && value[0] == '0' ? 0 : 1, memory_order_relaxed);
  }
  pthread_attr_t copy;
  int copied = 0;
  const int own_size = eden_asks_for_own_size(attributes);
  const size_t keep = eden_flex_keep();
  if (own_size && keep != 0 && !eden_flex_room(EDEN_STACK_BYTES + 0x8000 + keep)) copied = eden_without_size(attributes, &copy);
  const size_t flex_keep = eden_thread_flex_keep();
  int flex = 0;
  if (flex_keep != 0 && !own_size && eden_leaves_size(attributes) && eden_flex_room(EDEN_STACK_BYTES + 0x8000 + flex_keep))
    flex = copied = eden_with_size(attributes, &copy);
  /* Counted before it runs: it may end before pthread_create returns. */
  const unsigned live = atomic_fetch_add_explicit(&eden_threads_live, 1, memory_order_relaxed) + 1;
  int result;
  unsigned tries = 0;
  for (;;) {
    result = ps5_stack_pthread_create(thread, copied ? &copy : attributes, eden_thread_run, begin);
    if (flex && result != 0) { /* as it was asked for, at once */
      flex = copied = 0;
      pthread_attr_destroy(&copy);
      atomic_fetch_add_explicit(&eden_threads_flex_refused, 1, memory_order_relaxed);
      continue;
    }
    ++tries;
    if (result != EAGAIN && result != ENOMEM) break;
    if (tries == 1) {
      atomic_fetch_add_explicit(&eden_threads_refused, 1, memory_order_relaxed);
      eden_thread_told("first", result, tries, start, caller);
    }
    if (!atomic_load_explicit(&retry, memory_order_relaxed) || tries > sizeof waits_ms / sizeof waits_ms[0]) break;
    if (own_size && !copied && (copied = eden_without_size(attributes, &copy)) != 0) continue; /* the pool's, at once */
    const struct timespec wait = {0, waits_ms[tries - 1] * 1000000L};
    nanosleep(&wait, NULL);
  }
  if (copied) pthread_attr_destroy(&copy);
  if (result != 0) {
    atomic_fetch_sub_explicit(&eden_threads_live, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&eden_threads_failed, 1, memory_order_relaxed);
    eden_thread_told("given_up", result, tries, start, caller);
    free(begin);
    return result;
  }
  if (flex) atomic_fetch_add_explicit(&eden_threads_flex, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_threads_made, 1, memory_order_relaxed);
  unsigned peak = atomic_load_explicit(&eden_threads_peak, memory_order_relaxed);
  while (live > peak && !atomic_compare_exchange_weak(&eden_threads_peak, &peak, live)) {}
  if (tries > 1) {
    atomic_fetch_add_explicit(&eden_threads_late, 1, memory_order_relaxed);
    eden_thread_told("started_late", 0, tries, start, caller);
  }
  return 0;
}
