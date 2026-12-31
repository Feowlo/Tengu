// SPDX-License-Identifier: GPL-3.0-or-later
// Where the app's long-lived memory goes in the pool the CPU shares with the GPU.
//
// The system gives out direct memory from the bottom of the pool: the lowest room that fits.
// A game's own memory (4 GiB) and its graphics come and go with each session, while two kinds
// of blocks stay for good: the pieces the heap grows by (headless/heap_arenas.inc) and the
// stacks of threads (the Payload SDK takes 2 MiB of direct memory for each, and keeps freed
// ones for the next threads). Taken from the bottom like the rest, those landed between a
// running game's graphics memory, and when the game ended they were left spread over the
// middle of the pool. The next game's graphics get the largest free stretch, which was then
// much smaller than what was free in total, and smaller again after every game.
//
// So blocks that stay are taken from the top of the pool downwards, and everything a session
// takes and gives back is left to the system as before. The link wraps the calls
// (tools/link-headless-native.sh): the heap asks for the top itself (eden_direct_high), and
// the other blocks that stay are known by their size: a thread's stack is 2 MiB, and so is the
// one block the graphics driver keeps for good (its zero block, taken in the middle of a game
// and then left where it was). The driver's command ring and marker page are known by who
// asks. The app's own 2 MiB blocks, the slots of the guest page tables, go back when a game
// ends: they ask below the wrap (eden_direct_low) and stay where the system puts them.
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

int __real_sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int __real_sceKernelReleaseDirectMemory(int64_t, size_t);
int64_t sceKernelGetDirectMemorySize(void);

#define EDEN_DIRECT_STEP ((int64_t)2 << 20)       /* blocks at the top are placed in 2 MiB steps */
#define EDEN_DIRECT_SMALL ((size_t)2 << 20)       /* a thread's stack; the driver's zero block */

/* ---- Who took each page of the pool (EglantinePS5, measurement; EDEN_MEM_ROOM=1, headless/performance.cpp) ----
 * One byte for each 16 KiB page of the pool: 0 not taken through this file (the system's own libraries), 1 the pool
 * reserve, else 2 + the index of the place in the code that asked. Written at each allocation and release (a memset of
 * 4 KiB for a block of 64 MiB, beside a system call), read only by eden_direct_owners. A race between two threads can
 * at most miscount a block for one report: a page has one owner while it is taken, and is unmarked before it goes back. */
#define EDEN_OWNER_PAGE 16384
#define EDEN_OWNER_PAGES (1u << 20) /* 16 GiB */
#define EDEN_OWNER_PLACES 120u
static unsigned char eden_owner_of[EDEN_OWNER_PAGES];
static _Atomic uintptr_t eden_owner_place[EDEN_OWNER_PLACES];

static void eden_owner_set(int64_t start, size_t size, unsigned char owner) {
  if (start < 0) return;
  const uint64_t first = (uint64_t)start / EDEN_OWNER_PAGE;
  uint64_t end = ((uint64_t)start + size + EDEN_OWNER_PAGE - 1) / EDEN_OWNER_PAGE;
  if (end > EDEN_OWNER_PAGES) end = EDEN_OWNER_PAGES;
  if (first < end) memset(eden_owner_of + first, owner, end - first);
}
static void eden_owner_mark(int64_t start, size_t size, const void *caller) {
  const uintptr_t place = (uintptr_t)caller;
  for (unsigned i = 0; i < EDEN_OWNER_PLACES; ++i) {
    uintptr_t seen = atomic_load_explicit(&eden_owner_place[i], memory_order_relaxed);
    if (seen == place || (seen == 0 && (atomic_compare_exchange_strong(&eden_owner_place[i], &seen, place) || seen == place))) {
      eden_owner_set(start, size, (unsigned char)(2 + i));
      return;
    }
  }
  eden_owner_set(start, size, 255); /* more places than there is room for */
}

static atomic_flag eden_direct_lock = ATOMIC_FLAG_INIT;
static int64_t eden_direct_floor;                 /* the lowest block taken at the top; 0: none yet */
static int64_t eden_direct_holes[1024];           /* 2 MiB blocks given back above the floor */
static unsigned eden_direct_hole_count;

/* ---- This file's two locks, for threads of every priority ----
 * They were taken by a loop that never gave its CPU up. In run 398c2 (an adventure game, 463 s) that hung the game for good:
 * vk-imem, looking for a 2 MiB block at the top (up to 512 system calls with the lock held), lost its CPU, and vk-replay,
 * vk-scratch and vk-after spun for the lock on the three CPUs all secondary threads share in that game
 * (EDEN_PS5_ONE_CLUSTER). On the console a running thread keeps its CPU from the waiting ones of its own priority, and of
 * lower ones, until it sleeps: the holder never ran again, nor did any other thread of those CPUs. sched_yield is not
 * enough (it does not let a lower priority in). So a waiter sleeps after a short spin, as the heap's do (heap_arenas.inc).
 * Who holds each lock, since when, and how many wait: for the watchdog's report (eden_direct_lock_state). */
struct eden_direct_who { _Atomic unsigned long long thread, since; _Atomic unsigned waiters; };
static struct eden_direct_who eden_direct_whos[2]; /* the top's lock, the reserve's */
static _Atomic unsigned long long eden_direct_sleeps, eden_direct_wait_max;

static unsigned long long eden_direct_clock(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (unsigned long long)now.tv_sec * 1000000000ull + (unsigned long long)now.tv_nsec;
}
static __attribute__((noinline)) void eden_direct_wait(atomic_flag *lock, struct eden_direct_who *who) {
  const unsigned long long start = eden_direct_clock();
  atomic_fetch_add_explicit(&who->waiters, 1, memory_order_relaxed);
  for (unsigned spins = 0; atomic_flag_test_and_set_explicit(lock, memory_order_acquire); ++spins) {
    if (spins < 256) {
      __builtin_ia32_pause();
      continue;
    }
    const struct timespec nap = {0, 50000};
    nanosleep(&nap, NULL);
    atomic_fetch_add_explicit(&eden_direct_sleeps, 1, memory_order_relaxed);
  }
  atomic_fetch_sub_explicit(&who->waiters, 1, memory_order_relaxed);
  const unsigned long long took = eden_direct_clock() - start;
  unsigned long long most = atomic_load_explicit(&eden_direct_wait_max, memory_order_relaxed);
  while (took > most && !atomic_compare_exchange_weak(&eden_direct_wait_max, &most, took)) {}
}
static void eden_direct_enter(atomic_flag *lock, struct eden_direct_who *who) {
  if (atomic_flag_test_and_set_explicit(lock, memory_order_acquire)) eden_direct_wait(lock, who);
  atomic_store_explicit(&who->since, eden_direct_clock(), memory_order_relaxed);
  atomic_store_explicit(&who->thread, (unsigned long long)(uintptr_t)pthread_self(), memory_order_relaxed);
}
static void eden_direct_leave(atomic_flag *lock, struct eden_direct_who *who) {
  atomic_store_explicit(&who->thread, 0, memory_order_relaxed);
  atomic_flag_clear_explicit(lock, memory_order_release);
}
/* For each lock: the holder (pthread_t, 0: nobody), for how long (ns), how many wait; then sleeps of waiters so far and the
 * longest wait (ns). No lock taken. */
void eden_direct_lock_state(unsigned long long out[8]) {
  const unsigned long long now = eden_direct_clock();
  for (int i = 0; i < 2; ++i) {
    const unsigned long long since = atomic_load_explicit(&eden_direct_whos[i].since, memory_order_relaxed);
    out[i * 3] = atomic_load_explicit(&eden_direct_whos[i].thread, memory_order_relaxed);
    out[i * 3 + 1] = out[i * 3] != 0 && now > since ? now - since : 0;
    out[i * 3 + 2] = atomic_load_explicit(&eden_direct_whos[i].waiters, memory_order_relaxed);
  }
  out[6] = atomic_load_explicit(&eden_direct_sleeps, memory_order_relaxed);
  out[7] = atomic_load_explicit(&eden_direct_wait_max, memory_order_relaxed);
}

static void eden_direct_acquire(void) { eden_direct_enter(&eden_direct_lock, &eden_direct_whos[0]); }
static void eden_direct_release(void) { eden_direct_leave(&eden_direct_lock, &eden_direct_whos[0]); }

/* ---- Room above the floor (EDEN_DIRECT_GAPS; eden_direct_rescan) ----
 * The floor only went down. A game's heap pieces (32 MiB), arenas and thread stacks were placed below
 * one another, and when the game ended and most of them went back, the floor stayed where the lowest had
 * been: the next blocks that stay were placed below it again, under free room nobody used but 2 MiB blocks
 * (the holes above), and the pool's largest free stretch ended lower after every game (a creature game: 596 MiB
 * below where it ended at the app's start, 289 MiB of it free in holes between what stayed). After a game
 * eden_direct_rescan looks at the pool: the floor goes up to the start of what is taken above the largest
 * free stretch, and the free room above it (in whole 2 MiB steps) is listed here, the highest first, for
 * the next blocks that stay. Nothing is listed until a game has ended; with EDEN_DIRECT_GAPS=0 (read by
 * the caller) never. A listed stretch another taker used meanwhile refuses the request and leaves the list. */
#define EDEN_DIRECT_GAP_MAX 256u
static int64_t eden_direct_gap_from[EDEN_DIRECT_GAP_MAX], eden_direct_gap_to[EDEN_DIRECT_GAP_MAX]; /* by address */
static unsigned eden_direct_gap_count;
static _Atomic size_t eden_direct_gap_taken; /* bytes placed in listed room since the process began */

/* (Lock held.) */
static void eden_direct_gap_remove(unsigned at) {
  for (unsigned i = at + 1; i < eden_direct_gap_count; ++i) {
    eden_direct_gap_from[i - 1] = eden_direct_gap_from[i];
    eden_direct_gap_to[i - 1] = eden_direct_gap_to[i];
  }
  --eden_direct_gap_count;
}

/* ---- What the wrap placed at the top for other takers (the log after a game) ----
 * The 2 MiB blocks asked for anywhere (threads' stacks: the system's thread library may keep a stack
 * for its next thread; the driver's zero block) and the driver's ring and marker page, while taken:
 * the pool's blocks in headless/performance.cpp are named by these. Under eden_direct_lock. */
#define EDEN_DIRECT_TRACKED 1024u
static int64_t eden_tracked_start[EDEN_DIRECT_TRACKED];
static size_t eden_tracked_size[EDEN_DIRECT_TRACKED];
static unsigned char eden_tracked_kind[EDEN_DIRECT_TRACKED]; /* 1: 2 MiB asked anywhere, 2: the driver's */
static unsigned eden_tracked_count;

static void eden_direct_track(int64_t start, size_t size, unsigned char kind) {
  eden_direct_acquire();
  if (eden_tracked_count < EDEN_DIRECT_TRACKED) {
    eden_tracked_start[eden_tracked_count] = start;
    eden_tracked_size[eden_tracked_count] = size;
    eden_tracked_kind[eden_tracked_count] = kind;
    ++eden_tracked_count;
  }
  eden_direct_release();
}

/* The blocks above (start, size, kind), up to `max`; returns how many there are. */
unsigned eden_direct_tracked(int64_t *start, size_t *size, unsigned char *kind, unsigned max) {
  eden_direct_acquire();
  const unsigned count = eden_tracked_count;
  for (unsigned i = 0; i < count && i < max; ++i) {
    start[i] = eden_tracked_start[i];
    size[i] = eden_tracked_size[i];
    kind[i] = eden_tracked_kind[i];
  }
  eden_direct_release();
  return count;
}

/* ---- The pool reserve (EglantinePS5; EDEN_POOL_RESERVE_MIB, guest_memory_service.inc KeepPoolReserve) ----
 * a racing game was ended from outside twice in a soak (at 33 and 66 minutes), each time while a course loaded:
 * the game maps 5-7 GB of its memory again within ~10 s, and the pool's largest free block had been 2 MiB for most
 * of the run, the rest held by the guest's memory, the driver and the heap (a 48 MiB block of the heap's was refused
 * 2 s before the end). Memory merely free in the pool goes to whoever asks first. So the guest memory service's
 * keeper holds some here instead, as 2 MiB blocks of direct memory taken while the pool has room above its floor,
 * and gives them back
 *   - at once to an allocation the pool refused (eden_direct_anywhere below), which is then asked once more: the
 *     app's own takers that have no fallback (thread stacks, the heap's pieces and large blocks taken in pieces, the
 *     JIT's pieces, the tables' slots) may take all of it; the driver's buffers and the heap's large blocks asked for
 *     whole, which fall back to pieces or to eden_memory_recover, all but the hard part;
 *   - to a request for memory (eden_memory_recover / _try) before it packs guest memory or writes it to the swap
 *     store, down to the hard part (EDEN_POOL_RESERVE_HARD_MIB), which only a refused allocation may take;
 *   - to a write of the guest's memory that found no block, before it waits for one, down to
 *     EDEN_RECLAIM_WRITE_KEEP_MIB (guest_memory_service.inc WaitForBlock; EDEN_RECLAIM_EARLY);
 *   - to the pool when it has less than its floor free (EDEN_POOL_FLOOR_MIB), for takers that ask the system
 *     without this file.
 * Entries are kept sorted by address, so a refused request larger than a block can get a run of adjacent blocks.
 * A lock of this file (eden_direct_enter) and system calls only: this runs inside malloc, fault handlers and the driver. */
#define EDEN_RESERVE_BLOCK ((size_t)2 << 20)
#define EDEN_RESERVE_MAX 512u                     /* 1 GiB */
#define EDEN_RESERVE_RUN ((size_t)16 << 20)       /* the keeper takes runs up to this long */
enum { EDEN_RS_TAKEN, EDEN_RS_SOFT, EDEN_RS_URGENT, EDEN_RS_REFUSED, EDEN_RS_SAVED, EDEN_RS_FAILED, EDEN_RS_COUNT };
static int64_t eden_reserve[EDEN_RESERVE_MAX];
static unsigned eden_reserve_count;
static atomic_flag eden_reserve_lock = ATOMIC_FLAG_INIT;
static _Atomic unsigned long long eden_reserve_n[EDEN_RS_COUNT];
static _Atomic unsigned long long eden_reserve_hold_until; /* no fill before this (ns): what was given goes to its taker */
static _Atomic unsigned long long eden_reserve_refused_at; /* the last refused allocation (ns; 0: none yet) */
static _Atomic size_t eden_reserve_hard;                   /* bytes only the app's own takers may take (the keeper sets it) */

static void eden_reserve_acquire(void) { eden_direct_enter(&eden_reserve_lock, &eden_direct_whos[1]); }
static void eden_reserve_unlock(void) { eden_direct_leave(&eden_reserve_lock, &eden_direct_whos[1]); }
static unsigned long long eden_reserve_now(void) { return eden_direct_clock(); }
/* (Lock held.) */
static int eden_reserve_insert(int64_t block) {
  if (eden_reserve_count == EDEN_RESERVE_MAX) return 0;
  unsigned at = eden_reserve_count;
  while (at > 0 && eden_reserve[at - 1] > block) {
    eden_reserve[at] = eden_reserve[at - 1];
    --at;
  }
  eden_reserve[at] = block;
  ++eden_reserve_count;
  return 1;
}
/* (Lock held.) Entries [at, at + n) back to the pool. */
static void eden_reserve_drop(unsigned at, unsigned n) {
  for (unsigned i = 0; i < n; ++i) {
    eden_owner_set(eden_reserve[at + i], EDEN_RESERVE_BLOCK, 0);
    (void)__real_sceKernelReleaseDirectMemory(eden_reserve[at + i], EDEN_RESERVE_BLOCK);
  }
  for (unsigned i = at + n; i < eden_reserve_count; ++i) eden_reserve[i - n] = eden_reserve[i];
  eden_reserve_count -= n;
}

/* The reserve's blocks (2 MiB each), up to `max`; returns how many there are (the log after a game). */
unsigned eden_pool_reserve_blocks(int64_t *out, unsigned max) {
  eden_reserve_acquire();
  const unsigned count = eden_reserve_count;
  for (unsigned i = 0; i < count && i < max; ++i) out[i] = eden_reserve[i];
  eden_reserve_unlock();
  return count;
}

/* What the reserve holds (bytes). */
size_t eden_pool_reserve_held(void) {
  eden_reserve_acquire();
  const size_t held = (size_t)eden_reserve_count * EDEN_RESERVE_BLOCK;
  eden_reserve_unlock();
  return held;
}

/* The keeper's: up to `want` bytes from the pool into the reserve, in runs as long as the pool has. */
size_t eden_pool_reserve_fill(size_t want) {
  if (eden_reserve_now() < atomic_load_explicit(&eden_reserve_hold_until, memory_order_relaxed)) return 0;
  const int64_t total = sceKernelGetDirectMemorySize();
  want = want / EDEN_RESERVE_BLOCK * EDEN_RESERVE_BLOCK;
  size_t run = want < EDEN_RESERVE_RUN ? want : EDEN_RESERVE_RUN, taken = 0;
  while (total > 0 && taken < want && run >= EDEN_RESERVE_BLOCK) {
    if (run > want - taken) run = want - taken;
    int64_t at = -1;
    if (__real_sceKernelAllocateDirectMemory(0, total, run, EDEN_RESERVE_BLOCK, 12, &at) != 0) {
      run = run / 2 / EDEN_RESERVE_BLOCK * EDEN_RESERVE_BLOCK;
      continue;
    }
    size_t kept = 0;
    eden_owner_set(at, run, 1);
    eden_reserve_acquire();
    while (kept < run && eden_reserve_insert(at + (int64_t)kept)) kept += EDEN_RESERVE_BLOCK;
    eden_reserve_unlock();
    if (kept < run) {
      eden_owner_set(at + (int64_t)kept, run - kept, 0);
      (void)__real_sceKernelReleaseDirectMemory(at + (int64_t)kept, run - kept);
    }
    taken += kept;
    if (kept < run) break;
  }
  if (taken != 0) atomic_fetch_add_explicit(&eden_reserve_n[EDEN_RS_TAKEN], taken, memory_order_relaxed);
  return taken;
}

/* Up to `bytes` back to the pool, keeping `keep` (the highest blocks first). Returns what went back. */
size_t eden_pool_reserve_give(size_t bytes, size_t keep) {
  size_t given = 0;
  eden_reserve_acquire();
  while (given < bytes && eden_reserve_count != 0 && (size_t)eden_reserve_count * EDEN_RESERVE_BLOCK > keep) {
    eden_reserve_drop(eden_reserve_count - 1, 1);
    given += EDEN_RESERVE_BLOCK;
  }
  eden_reserve_unlock();
  if (given != 0) {
    atomic_fetch_add_explicit(&eden_reserve_n[EDEN_RS_SOFT], given, memory_order_relaxed);
    atomic_store_explicit(&eden_reserve_hold_until, eden_reserve_now() + 1000000000ull, memory_order_relaxed);
  }
  return given;
}

/* The keeper's: the reserve's part (bytes) that only the app's own takers may have (EDEN_POOL_RESERVE_HARD_MIB). */
void eden_pool_reserve_set_hard(size_t bytes) { atomic_store_explicit(&eden_reserve_hard, bytes, memory_order_relaxed); }

/* The pool refused `size` bytes asked for anywhere: blocks of the reserve go back for it (one for a request of a
 * block or less; a run of adjacent blocks, aligned as asked, for a larger one, or nothing: such takers fall back to
 * pieces of a block, which then find their blocks here), all of them for the app's own takers (`all`), else down to
 * the hard part. 1 when something went back. */
static int eden_reserve_rescue(size_t size, size_t alignment, int all) {
  const unsigned long long now = eden_reserve_now();
  atomic_store_explicit(&eden_reserve_refused_at, now, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_reserve_n[EDEN_RS_REFUSED], 1, memory_order_relaxed);
  const size_t need = size <= EDEN_RESERVE_BLOCK ? 1 : (size + EDEN_RESERVE_BLOCK - 1) / EDEN_RESERVE_BLOCK;
  const int64_t align = (int64_t)(alignment > EDEN_RESERVE_BLOCK ? alignment : EDEN_RESERVE_BLOCK);
  const size_t keep = all ? 0 : atomic_load_explicit(&eden_reserve_hard, memory_order_relaxed) / EDEN_RESERVE_BLOCK;
  size_t given = 0;
  eden_reserve_acquire();
  const size_t spare = eden_reserve_count > keep ? eden_reserve_count - keep : 0;
  if (need == 1 && spare != 0) {
    eden_reserve_drop(eden_reserve_count - 1, 1);
    given = EDEN_RESERVE_BLOCK;
  } else if (need > 1 && need <= spare) {
    const int64_t span = (int64_t)((need - 1) * EDEN_RESERVE_BLOCK);
    for (unsigned at = 0; at + need <= eden_reserve_count; ++at)
      if (eden_reserve[at] % align == 0 && eden_reserve[at + need - 1] - eden_reserve[at] == span) {
        eden_reserve_drop(at, (unsigned)need);
        given = need * EDEN_RESERVE_BLOCK;
        break;
      }
  }
  eden_reserve_unlock();
  if (given == 0) return 0;
  atomic_fetch_add_explicit(&eden_reserve_n[EDEN_RS_URGENT], given, memory_order_relaxed);
  atomic_store_explicit(&eden_reserve_hold_until, now + 1000000000ull, memory_order_relaxed);
  return 1;
}

/* From anywhere in the pool; when the pool says no, from the reserve's blocks (above; `all`: the hard part too), asked
 * once more. */
static int eden_direct_anywhere(size_t size, size_t alignment, int type, int64_t *start, int all) {
  const int64_t total = sceKernelGetDirectMemorySize();
  int result = __real_sceKernelAllocateDirectMemory(0, total, size, alignment, type, start);
  if (result == 0 || !eden_reserve_rescue(size, alignment, all)) return result;
  result = __real_sceKernelAllocateDirectMemory(0, total, size, alignment, type, start);
  atomic_fetch_add_explicit(&eden_reserve_n[result == 0 ? EDEN_RS_SAVED : EDEN_RS_FAILED], 1, memory_order_relaxed);
  return result;
}
/* As eden_direct_low, for takers that have no other fallback worth the name (the heap's large blocks taken in
 * pieces, the JIT's pieces, the tables' slots): the reserve's blocks when the pool says no. */
int eden_direct_urgent(size_t size, size_t alignment, int type, int64_t *start) {
  const int result = eden_direct_anywhere(size, alignment, type, start, 1);
  if (result == 0) eden_owner_mark(*start, size, __builtin_return_address(0));
  return result;
}
/* For the log (guest_memory_service.inc): held, taken, given to requests and the floor, given to refused
 * allocations (bytes), allocations refused, of them served on the second ask, not served, the last refusal (ns). */
void eden_pool_reserve_stats(unsigned long long out[8]) {
  out[0] = eden_pool_reserve_held();
  for (int i = 0; i < EDEN_RS_COUNT; ++i) out[1 + i] = atomic_load_explicit(&eden_reserve_n[i], memory_order_relaxed);
  out[7] = atomic_load_explicit(&eden_reserve_refused_at, memory_order_relaxed);
}
unsigned long long eden_pool_reserve_refused_at(void) {
  return atomic_load_explicit(&eden_reserve_refused_at, memory_order_relaxed);
}

/* Memory from as high in the pool as there is room; from anywhere when the top has none. */
static int eden_direct_high_take(size_t size, size_t alignment, int type, int64_t *start) {
  const int64_t total = sceKernelGetDirectMemorySize();
  const int64_t bytes = (int64_t)size;
  if (bytes <= 0 || total <= 0) return __real_sceKernelAllocateDirectMemory(0, total, size, alignment, type, start);
  eden_direct_acquire();
  /* A block given back earlier left a hole of its size. */
  while (size == EDEN_DIRECT_SMALL && eden_direct_hole_count != 0) {
    const int64_t hole = eden_direct_holes[--eden_direct_hole_count];
    if (__real_sceKernelAllocateDirectMemory(hole, hole + bytes, size, alignment, type, start) == 0) {
      eden_direct_release();
      return 0;
    }
  }
  /* Room above the floor a game left (eden_direct_rescan), the highest first. */
  for (unsigned g = eden_direct_gap_count; g-- > 0;) {
    if (eden_direct_gap_to[g] - eden_direct_gap_from[g] < bytes) continue;
    int64_t at = (eden_direct_gap_to[g] - bytes) / EDEN_DIRECT_STEP * EDEN_DIRECT_STEP;
    if ((int64_t)alignment > EDEN_DIRECT_STEP) at = at / (int64_t)alignment * (int64_t)alignment;
    if (at < eden_direct_gap_from[g]) continue;
    if (__real_sceKernelAllocateDirectMemory(at, at + bytes, size, alignment, type, start) == 0) {
      if (at - eden_direct_gap_from[g] >= EDEN_DIRECT_STEP)
        eden_direct_gap_to[g] = at;
      else
        eden_direct_gap_remove(g);
      eden_direct_release();
      atomic_fetch_add_explicit(&eden_direct_gap_taken, size, memory_order_relaxed);
      return 0;
    }
    eden_direct_gap_remove(g); /* another taker is there now */
  }
  /* Below what is at the top already; past what something else has put there, for a while. */
  int64_t next = eden_direct_floor != 0 ? eden_direct_floor : total;
  for (unsigned tries = 0; tries < 512 && next >= bytes; ++tries) {
    const int64_t at = (next - bytes) / EDEN_DIRECT_STEP * EDEN_DIRECT_STEP;
    next = at;
    if (__real_sceKernelAllocateDirectMemory(at, at + bytes, size, alignment, type, start) == 0) {
      eden_direct_floor = at;
      eden_direct_release();
      return 0;
    }
  }
  eden_direct_release();
  return eden_direct_anywhere(size, alignment, type, start, 1);
}

int eden_direct_high(size_t size, size_t alignment, int type, int64_t *start) {
  const int result = eden_direct_high_take(size, alignment, type, start);
  if (result == 0) eden_owner_mark(*start, size, __builtin_return_address(0));
  return result;
}

/* As the system places it: for what a session takes and gives back. */
int eden_direct_low(size_t size, size_t alignment, int type, int64_t *start) {
  const int result = __real_sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, alignment, type, start);
  if (result == 0) eden_owner_mark(*start, size, __builtin_return_address(0));
  return result;
}

/* The Vulkan driver makes its command ring (16 MiB) and, right after it, the ring's marker page
 * once, with the first device, and keeps them until the app ends. Taken from the bottom like a
 * session's memory they landed above the first game's (the ring at 4.6 GiB), and every later
 * game found the pool's largest free stretch cut from 10.3 GiB to 5.7. They are known by who
 * asks (the driver's allocator; no such symbol in a build without that driver), by their sizes
 * and by being the first of those sizes in that order. */
extern void eden_radv_private_radv_ps5_memory_alloc(void) __attribute__((weak));
#define EDEN_DIRECT_RING ((size_t)16 << 20)
#define EDEN_DIRECT_PAGE ((size_t)16 << 10)
static atomic_int eden_direct_driver_kept; /* 0: neither yet; 1: the ring; 2: the marker page too */

static int eden_direct_driver_keeps(size_t size, const void *caller) {
  const char *const allocator = (const char *)(uintptr_t)&eden_radv_private_radv_ps5_memory_alloc;
  if (!allocator || (const char *)caller < allocator || (const char *)caller >= allocator + 2048) return 0;
  int kept = atomic_load_explicit(&eden_direct_driver_kept, memory_order_relaxed);
  if (kept == 0 && size == EDEN_DIRECT_RING)
    return atomic_compare_exchange_strong(&eden_direct_driver_kept, &kept, 1);
  if (kept == 1 && size == EDEN_DIRECT_PAGE)
    return atomic_compare_exchange_strong(&eden_direct_driver_kept, &kept, 2);
  return 0;
}

static int eden_direct_wrapped(int64_t from, int64_t to, size_t size, size_t alignment, int type, int64_t *start,
                               const void *caller) {
  /* A thread's stack or the driver's zero block, asked for anywhere in the pool; and the
   * driver's command ring and marker page. */
  if (from == 0 && start && to >= sceKernelGetDirectMemorySize()) {
    const int small = size == EDEN_DIRECT_SMALL;
    if (small || eden_direct_driver_keeps(size, caller)) {
      const int result = eden_direct_high_take(size, alignment, type, start);
      if (result == 0) eden_direct_track(*start, size, small ? 1 : 2);
      return result;
    }
  }
  /* (EglantinePS5) Anywhere: the pool reserve's blocks but its hard part when the pool says no (the driver's buffers,
   * the heap's large blocks asked for whole: both have fallbacks). */
  if (from == 0 && start && to >= sceKernelGetDirectMemorySize())
    return eden_direct_anywhere(size, alignment, type, start, 0);
  return __real_sceKernelAllocateDirectMemory(from, to, size, alignment, type, start);
}

/* Memory for a stack that grows, asked for in a fault handler (headless/fiber_stack.h): the system call alone, no lock and
 * no look for more memory. Not in the counts of who took what. */
int eden_direct_raw(size_t bytes, int64_t *physical) {
  return __real_sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), bytes, 16384, 12, physical);
}
int __wrap_sceKernelAllocateDirectMemory(int64_t from, int64_t to, size_t size, size_t alignment, int type,
                                         int64_t *start) {
  const int result = eden_direct_wrapped(from, to, size, alignment, type, start, __builtin_return_address(0));
  if (result == 0 && start) eden_owner_mark(*start, size, __builtin_return_address(0));
  return result;
}

int __wrap_sceKernelReleaseDirectMemory(int64_t start, size_t size) {
  /* (Unmarked first: once it is back, the next taker may have it, and mark it, at once.) */
  const uint64_t owner_page = start >= 0 ? (uint64_t)start / EDEN_OWNER_PAGE : EDEN_OWNER_PAGES;
  const unsigned char owner = owner_page < EDEN_OWNER_PAGES ? eden_owner_of[owner_page] : 0;
  eden_owner_set(start, size, 0);
  const int result = __real_sceKernelReleaseDirectMemory(start, size);
  if (result != 0) {
    eden_owner_set(start, size, owner);
    return result;
  }
  eden_direct_acquire();
  if (size == EDEN_DIRECT_SMALL && eden_direct_floor != 0 && start >= eden_direct_floor &&
      eden_direct_hole_count < sizeof(eden_direct_holes) / sizeof(eden_direct_holes[0]))
    eden_direct_holes[eden_direct_hole_count++] = start;
  /* A block of the list above (only the sizes it holds are looked for). */
  if (eden_tracked_count != 0 && (size == EDEN_DIRECT_SMALL || size == EDEN_DIRECT_RING || size == EDEN_DIRECT_PAGE))
    for (unsigned i = 0; i < eden_tracked_count; ++i)
      if (eden_tracked_start[i] == start && eden_tracked_size[i] == size) {
        eden_tracked_start[i] = eden_tracked_start[eden_tracked_count - 1];
        eden_tracked_size[i] = eden_tracked_size[eden_tracked_count - 1];
        eden_tracked_kind[i] = eden_tracked_kind[eden_tracked_count - 1];
        --eden_tracked_count;
        break;
      }
  eden_direct_release();
  return result;
}

/* ---- After a game: the floor and the room above it as the pool is now (headless/performance.cpp
 * SessionCleanup; see "Room above the floor") ----
 * The pool's taken stretches are read first (system calls, without the lock: a block taken or given
 * back meanwhile only makes a listed stretch refuse its first request), then the floor and the list
 * are set under the lock. The floor goes to the start of what is taken above the pool's largest free
 * stretch (0, "none", when nothing is). `out`: [0] the floor before, [1] after, [2] stretches listed,
 * [3] their bytes, [4] the pool's taken stretches, [5] bytes placed in listed room since the process
 * began. Returns 0, or -1 when the pool could not be read (nothing changed). */
struct eden_direct_region { int64_t start, end; int type; };
int sceKernelDirectMemoryQuery(int64_t offset, int flags, void *info, size_t size);

/* (EglantinePS5, measurement) The pool's taken memory by who took it (eden_owner_of above). A walk of the taken regions
 * (a system call each), for one report thread. bytes[owner] for the 256 owners; place[owner]: the address in the code
 * (0: none); out: [0] taken, [1] taken regions, [2] 0 the walk ended early, 1 whole. The largest stretches nobody
 * marked, the largest first: bare_start, bare_size, bare_type (up to `most`, which come zeroed). */
void eden_direct_owners(size_t bytes[256], uintptr_t place[256], int64_t out[3], int64_t *bare_start, size_t *bare_size,
                        int *bare_type, unsigned most) {
  memset(bytes, 0, 256 * sizeof bytes[0]);
  memset(place, 0, 256 * sizeof place[0]);
  out[0] = out[1] = 0;
  out[2] = 1;
  for (unsigned i = 0; i < EDEN_OWNER_PLACES; ++i)
    place[2 + i] = atomic_load_explicit(&eden_owner_place[i], memory_order_relaxed);
  const int64_t total = sceKernelGetDirectMemorySize();
  struct eden_direct_region region;
  int64_t offset = 0, run = -1;
  while (offset < total) {
    if (sceKernelDirectMemoryQuery(offset, 1, &region, sizeof(region)) != 0 || region.end <= offset) break; /* (none above) */
    if (out[1] >= 65536) {
      out[2] = 0;
      break;
    }
    const int64_t from = region.start > offset ? region.start : offset;
    out[0] += region.end - from;
    ++out[1];
    run = -1;
    for (int64_t at = from; at <= region.end; at += EDEN_OWNER_PAGE) {
      const uint64_t page = (uint64_t)at / EDEN_OWNER_PAGE;
      const int inside = at < region.end;
      const unsigned char owner = inside && page < EDEN_OWNER_PAGES ? eden_owner_of[page] : 0;
      if (inside) bytes[owner] += EDEN_OWNER_PAGE;
      if (inside && owner == 0) {
        if (run < 0) run = at;
      } else if (run >= 0) {
        const size_t size = (size_t)(at - run);
        for (unsigned i = 0; i < most; ++i)
          if (size > bare_size[i]) {
            for (unsigned k = most - 1; k > i; --k) {
              bare_start[k] = bare_start[k - 1];
              bare_size[k] = bare_size[k - 1];
              bare_type[k] = bare_type[k - 1];
            }
            bare_start[i] = run;
            bare_size[i] = size;
            bare_type[i] = region.type;
            break;
          }
        run = -1;
      }
    }
    offset = region.end;
  }
}
#define EDEN_RESCAN_MAX 4096u
static int64_t eden_rescan_start[EDEN_RESCAN_MAX], eden_rescan_end[EDEN_RESCAN_MAX];
static atomic_flag eden_rescan_busy = ATOMIC_FLAG_INIT;

int eden_direct_rescan(int64_t out[6]) {
  for (int i = 0; i < 6; ++i) out[i] = 0;
  out[0] = out[1] = eden_direct_floor;
  out[5] = (int64_t)atomic_load_explicit(&eden_direct_gap_taken, memory_order_relaxed);
  const int64_t total = sceKernelGetDirectMemorySize();
  if (total <= 0 || atomic_flag_test_and_set_explicit(&eden_rescan_busy, memory_order_acquire)) return -1;
  unsigned count = 0;
  int64_t offset = 0;
  struct eden_direct_region region;
  int whole = 1;
  while (offset < total) {
    if (sceKernelDirectMemoryQuery(offset, 1, &region, sizeof(region)) != 0 || region.end <= offset) break;
    if (count == EDEN_RESCAN_MAX) {
      whole = 0;
      break;
    }
    eden_rescan_start[count] = region.start;
    eden_rescan_end[count] = region.end;
    ++count;
    offset = region.end;
  }
  out[4] = count;
  if (!whole || count == 0) {
    atomic_flag_clear_explicit(&eden_rescan_busy, memory_order_release);
    return whole ? 0 : -1;
  }
  /* The largest free stretch, and the floor above it. */
  int64_t best_from = 0, best_to = eden_rescan_start[0], before = eden_rescan_end[0];
  for (unsigned i = 1; i <= count; ++i) {
    const int64_t to = i < count ? eden_rescan_start[i] : total;
    if (to - before > best_to - best_from) {
      best_from = before;
      best_to = to;
    }
    if (i < count) before = eden_rescan_end[i];
  }
  const int64_t floor = best_to < total ? best_to : 0;
  /* The room between what is taken above it, in whole steps, the highest EDEN_DIRECT_GAP_MAX. */
  int64_t from_list[EDEN_DIRECT_GAP_MAX], to_list[EDEN_DIRECT_GAP_MAX];
  unsigned gaps = 0;
  int64_t gap_bytes = 0;
  if (floor != 0) {
    for (unsigned i = count; i-- > 0 && gaps < EDEN_DIRECT_GAP_MAX;) {
      if (eden_rescan_start[i] < floor) break;
      const int64_t to_raw = i + 1 < count ? eden_rescan_start[i + 1] : total;
      const int64_t from = (eden_rescan_end[i] + EDEN_DIRECT_STEP - 1) / EDEN_DIRECT_STEP * EDEN_DIRECT_STEP;
      const int64_t to = to_raw / EDEN_DIRECT_STEP * EDEN_DIRECT_STEP;
      if (to - from < EDEN_DIRECT_STEP) continue;
      from_list[gaps] = from; /* the highest first here; turned around below */
      to_list[gaps] = to;
      gap_bytes += to - from;
      ++gaps;
    }
  }
  atomic_flag_clear_explicit(&eden_rescan_busy, memory_order_release);
  eden_direct_acquire();
  out[0] = eden_direct_floor;
  eden_direct_floor = floor;
  eden_direct_gap_count = gaps;
  for (unsigned i = 0; i < gaps; ++i) {
    eden_direct_gap_from[i] = from_list[gaps - 1 - i];
    eden_direct_gap_to[i] = to_list[gaps - 1 - i];
  }
  /* The 2 MiB holes lie in that room, or were taken since. */
  eden_direct_hole_count = 0;
  eden_direct_release();
  out[1] = floor;
  out[2] = gaps;
  out[3] = gap_bytes;
  return 0;
}
