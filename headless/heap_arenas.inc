/* Eden PS5 port: a heap that takes its memory as it grows, with per-thread arenas.
 *
 * Memory. PS5 direct memory is real from the first byte, and the CPU shares one 12 GiB pool with
 * the GPU. The heap used to take its whole 3 GiB at start; the largest game measured used
 * 1.16 GiB of it, and the rest was graphics memory that game then ran out of. So the heap now
 * reserves its range (6 GiB, PS5_OPENGL_HEAP_SIZE) as address space only and commits it a piece
 * (32 MiB) at a time, from the start of the range, when an allocation finds no room. Where no
 * range can be reserved, it takes 3 GiB at once, as it did before it grew. Every piece (or run of pieces, for one
 * request larger than a piece) is a Sony mspace of its own; an address tells its piece, and
 * the piece its mspace. Memory is not given back: a piece stays for the next game.
 *
 * Large blocks. A request of 32 MiB or more gets memory of its own, outside the range, and gives
 * it back when it is freed: a game file read whole, or a buffer that doubles as it grows, would
 * otherwise leave the heap larger for good and its pieces full of holes no other large block fits.
 *
 * Arenas. One Sony mspace serialised every allocation in the process. Its lock collapses
 * under contention: a malloc/free pair costs 225 ns alone but 33/67/138 us with
 * 2/4/8 contending threads (EDEN_PERF_ALLOC),
 * which made allocation-heavy shader compilation ~100-250x slower than on a
 * Zen 2 host. A fixed split of the heap into arenas (run 220741) exhausted a
 * partition at level load, so capacity is not partitioned here: each allocating thread (up to
 * EDEN_HEAP_FIRST_ARENAS) gets a lazily created 8 MiB arena allocated *from* the heap, aligned to
 * its own 8 MiB slot. Small requests use the thread's arena and fall back to the heap's own
 * spaces; frees and reallocs find the owner in O(1) from the address.
 *
 * More than one arena a thread. A thread that keeps more than 8 MiB of small blocks filled its
 * arena, and from then on every small request it made went to the heap's own spaces, under the
 * lock that collapses. The threads that build a game's shader cache keep what they build (a
 * pipeline and the driver's copy of its shaders, tens of KiB each): fifteen builders fill their
 * arenas after a few thousand pipelines, which is where an open-world game's build of 16,000
 * fell from about 200 to 60 a second at every start, and where more CPUs stopped helping (that
 * this is the cause is read from the logs, not yet measured: EDEN_SHADER_START_HEAP counts it). A
 * thread whose arena is full now
 * moves to another of its own arenas with room, and makes a new one when none has (up to
 * EDEN_HEAP_THREAD_ARENAS, for requests under EDEN_HEAP_ARENA_GROW_REQUEST); a thread that
 * shares an arena because the first ones were taken makes one of its own the same way. A thread's
 * first arena is still one of EDEN_HEAP_FIRST_ARENAS: the many threads that allocate little do
 * not each take 8 MiB of the heap. Its arenas stay with
 * its record, so the next thread that takes the record uses them: they are made once for the
 * most a thread ever held, not again for each session. The small requests that still reach the
 * heap's own spaces, and the frees of blocks there, are counted with the time they took
 * (eden_heap_spill_stats; EDEN_SHADER_START_HEAP in stderr.log).
 *
 * Memory given back. The heap only grew: an open-world game session held 2.69 GB of pieces at
 * its end with 0.16 GB of them in use, and the next session grew from there. A space (the mspace
 * over one piece, or a run of pieces for a larger request) that holds no block is now given back
 * by eden_heap_trim: retired so no request uses it, its memory released to the system, its
 * address space kept, and its pieces made again (and the slot used again) by a later growth. A
 * space counts the blocks taken from it, and the threads inside it at the moment (so it is
 * retired only when none is); the first space, where the arenas are, stays. The app trims at the
 * end of a shader cache build, at the end of a session, when the pool the CPU shares with the GPU
 * is short, and before an allocation is refused (headless/performance.cpp TrimHeap).
 *
 * Large blocks the pool has no room for in one piece. A block of its own is one piece of direct
 * memory, and a growth of the heap was too: in a fragmented pool both failed for a 486 MiB request
 * with a gigabyte free in smaller pieces, and the session ended. A large block that finds no one
 * piece is now address space with memory behind it in pieces of whatever size the pool has
 * (eden_heap_split_pages), and a growth takes its pieces' memory the same way (src/memory_pages.cpp).
 *
 * Memory given back in whole 2 MiB blocks. The pool's other takers (the guest's memory, the driver,
 * the pool reserve) take 2 MiB blocks, and what the heap gave back was often not one. A released
 * arena was a block of a space: its last 16 KiB hold the space's record of the next block, so
 * 2 MiB less 16 KiB went back, a hole no 2 MiB taker can use, and the block kept its space from
 * ever going back whole. And an arena that found no aligned 2 MiB in the spaces made the heap grow
 * by a 32 MiB piece. At the end of a four-hour racing game run the heap held 2,567 MiB for
 * 2,052 MiB in use: 1,242 MiB of arenas (621) spread over 77 pieces, about 16 MiB of arenas in
 * every piece, and 242 MiB free between them and the spaces' other blocks that could not go back.
 *  - An arena now has memory of its own (EDEN_HEAP_ARENA_OWN, "Arenas with memory of their own"
 *    below): one 2 MiB slot at the top of the heap's range, committed when the arena is made and
 *    given back whole when it is released. The spaces hold no arenas, so one empties and goes back
 *    when its other blocks are freed, and the heap grows by 2 MiB for an arena, not by a piece.
 *  - The 2 MiB slots that lie wholly inside free room of a space go back while the space stays
 *    (EDEN_HEAP_PARK, "Free runs of the spaces" below). Sony's mspace does not say where its free
 *    room is, so the heap asks for it: a block the space gives is the heap's until it is freed, and
 *    nothing of the space's own lies inside it.
 * What cannot go back this way is free room in pieces smaller than a slot: the room between the
 * small blocks of an arena (the arenas were 79-85% full in that run) and between the blocks of a
 * space. EDEN_HEAP_GIVEBACK in stderr.log counts what went back and how (headless/performance.cpp).
 */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define EDEN_HEAP_ARENA_SHIFT 21u /* 2 MiB arenas and slots */
#define EDEN_HEAP_ARENA_SIZE (1u << EDEN_HEAP_ARENA_SHIFT)
/* Leave room for the parent mspace's chunk metadata before the next aligned slot.
 * A full-slot payload forces the next aligned allocation to skip a whole slot. */
#define EDEN_HEAP_ARENA_PAYLOAD (EDEN_HEAP_ARENA_SIZE - 16384u)
/* Absolute 8 MiB slots covering the heap (+1: the base need not be slot aligned). */
#define EDEN_HEAP_SLOTS ((PS5_OPENGL_HEAP_SIZE >> EDEN_HEAP_ARENA_SHIFT) + 1u)
/* Threads that get an arena of their own at their first small request; later ones share them. */
#define EDEN_HEAP_FIRST_ARENAS 32u
/* Every arena, with those made because a thread's were full: at most 2 GiB of the heap's 6 GiB. An
 * arena stays with its thread's record when its blocks are freed (the next thread on the record
 * uses it), so this is also the most the heap keeps for small blocks alone. */
#define EDEN_HEAP_MAX_ARENAS 1024u
/* One thread's arenas: at most 256 MiB of small blocks before they go to the heap's spaces. */
#define EDEN_HEAP_THREAD_ARENAS 128u
/* A request this large or larger that finds no room in the thread's arenas makes no new one. */
#define EDEN_HEAP_ARENA_GROW_REQUEST (64u * 1024u)
/* After a thread found all its arenas full and could make no other, the requests it makes before
 * it looks through them again (they take room in the heap's spaces meanwhile). */
#define EDEN_HEAP_ARENA_RETRY 256u
/* Larger requests (and all over-aligned ones) always use the heap's own spaces. */
#define EDEN_HEAP_SMALL_REQUEST (256u * 1024u)
/* The heap grows by pieces of this size. */
#define EDEN_HEAP_PIECE_SHIFT 25u /* 32 MiB: share remaining memory with graphics in smaller steps */
#define EDEN_HEAP_PIECE_SIZE ((size_t)1 << EDEN_HEAP_PIECE_SHIFT)
#define EDEN_HEAP_PIECES (PS5_OPENGL_HEAP_SIZE >> EDEN_HEAP_PIECE_SHIFT)

void *eden_heap_reserve(size_t size);             /* address space only; NULL when refused */
int eden_heap_commit(void *address, size_t size); /* zeroed memory for a part of it; 0 when done (asked once) */
/* (EglantinePS5) One round of waiting for `size` bytes of memory, the `tries`th since `start` (ns): 1: ask again, 0:
 * enough waited. It may allocate and take a second: never under a lock of the heap's. (Absent in the host check.) */
int eden_heap_wait_memory(size_t size, unsigned tries, unsigned long long start) __attribute__((weak));
/* Its memory back to the system, the address space kept: 1 done, 0 nothing done, -1 in part. */
int eden_heap_decommit(void *address, size_t size);
void *eden_heap_split_pages(size_t size);         /* a large block in pieces of memory; NULL: none */
void eden_heap_split_pages_free(void *address, size_t size);

static void *_Atomic eden_heap_slots[EDEN_HEAP_SLOTS]; /* arena mspace owning each slot */
/* Bytes of live blocks in each slot's arena (usable sizes; a measurement: EDEN_HEAP_SLACK). */
static atomic_long eden_heap_slot_live[EDEN_HEAP_SLOTS];
static uintptr_t eden_heap_slot(const void *address);
static int eden_heap_arena_retired(const void *arena);
static void eden_heap_slot_count(const void *address, long sign);
static void *eden_heap_emptiest_arena(const void *except, int scratch);
static void *_Atomic eden_heap_arena_list[EDEN_HEAP_MAX_ARENAS]; /* atomic: released places are reused */
/* Empty arenas given back (eden_heap_release_arenas). A thread counts itself in an arena's slot
 * around every call into its mspace (allocation, free, resize); a released arena's slot is retired
 * so no request uses it, until a new arena is made there. Arenas were never given back: after
 * a racing game freed its shader modules, 483 arenas held 966 MiB for 374 MiB of live blocks,
 * 102 of them empty, and the spaces holding them could not be trimmed. */
static atomic_uint eden_heap_slot_users[EDEN_HEAP_SLOTS];
/* (EglantinePS5) Living threads that allocate from the slot's arena at the moment (their record's `arena`).
 * A thread whose arenas are full goes on in an arena under half full; it took the emptiest one, in use or
 * not, so two threads that filled theirs in the same burst could both land in one and wait for each other at
 * every allocation (33 us a pair with two threads, see "Arenas" above). A racing game's replay and its
 * vk-bview made 21,400 image views at 37 us each in one frame (run 389, frame 482: 383 ms), 1-2 us
 * otherwise. Now an arena no thread uses comes first, then the one with the fewest users: no arena more is
 * made for it. EDEN_HEAP_ARENA_UNSHARED=0: the emptiest one, as before. */
static atomic_int eden_heap_slot_current[EDEN_HEAP_SLOTS];
static atomic_uint eden_heap_taken_free, eden_heap_taken_shared; /* arenas taken over: no thread's, another's */
static atomic_int eden_heap_slot_retired[EDEN_HEAP_SLOTS];
/* 1: the slot's arena holds scratch blocks (see "Scratch arenas" below), 0: ordinary blocks. */
static atomic_uchar eden_heap_slot_scratch[EDEN_HEAP_SLOTS];
static atomic_size_t eden_heap_arenas_released;
int sceLibcMspaceDestroy(void *mspace);
/* A released arena's block stays the heap's (the 16 KiB at its slot's end hold the heap's record of
 * the next block), its payload's memory goes back to the system (eden_heap_page_out), and the block
 * waits here for the next arena (eden_heap_page_in). Both under the creation lock. */
int eden_heap_page_out(void *address, size_t size); /* 1 given back, 0 kept as it was */
int eden_heap_page_in(void *address, size_t size);  /* 1 memory again, 0 none */
static void *eden_heap_parked[EDEN_HEAP_MAX_ARENAS];
static unsigned eden_heap_parked_count;
static void *_Atomic eden_heap_arena_blocks_probe[EDEN_HEAP_MAX_ARENAS];
static atomic_size_t eden_heap_arena_backing_probe;
static atomic_uint eden_heap_arena_count;
static unsigned eden_heap_first_arenas; /* first arenas made (under the creation lock) */
static atomic_uint eden_heap_next_shared;
static pthread_key_t eden_heap_arena_key;
static int eden_heap_arena_key_valid;
static atomic_flag eden_heap_arena_create_lock = ATOMIC_FLAG_INIT;
/* Who holds the creation lock and how many threads wait for it (read by the development stall
 * watchdog, headless/stall_watchdog.h). */
static _Atomic unsigned long eden_heap_create_holder;
static atomic_uint eden_heap_create_waiters;

/* The heap's own mspaces, a slot each; each spans one or more pieces in a row. Slot 0 is the
 * first space and stays. A slot whose space was given back (eden_heap_trim) is retired, and a
 * later growth may use it again. */
static void *_Atomic eden_heap_spaces[EDEN_HEAP_PIECES];
static atomic_uint eden_heap_space_count;                    /* slots in use, retired ones too */
static atomic_uint eden_heap_space_users[EDEN_HEAP_PIECES];  /* threads in the slot's space now */
static atomic_int eden_heap_space_retired[EDEN_HEAP_PIECES]; /* 1: no request uses it */
static atomic_long eden_heap_space_blocks[EDEN_HEAP_PIECES]; /* blocks taken from it, not freed */
/* A slot's pieces, [first, first + span); span 0: given back (both under the growth lock). */
static unsigned eden_heap_space_first[EDEN_HEAP_PIECES], eden_heap_space_span[EDEN_HEAP_PIECES];
/* Bumped by every growth: a request that found no room tries again before growing itself. */
static atomic_uint eden_heap_space_generation;
/* The mspace each piece belongs to, and its slot. */
static void *_Atomic eden_heap_piece_space[EDEN_HEAP_PIECES];
static atomic_uint eden_heap_piece_slot[EDEN_HEAP_PIECES];
/* A piece below `used`: 0 in a space, 1 given back (a growth may take it again), 2 given back in
 * part (never used again; not the heap's to free into). */
static atomic_uchar eden_heap_piece_state[EDEN_HEAP_PIECES];
/* What the pieces hold now, and what was given back since the process began. */
static atomic_size_t eden_heap_committed_bytes, eden_heap_returned_bytes;
/* Where no range can be reserved, the heap takes this much at once. Its 6 GiB taken whole would
 * leave graphics too little of the 12 GiB pool. */
#define EDEN_HEAP_WHOLE_SIZE ((size_t)3072 << 20)
/* Pieces committed so far: [0, used). All of them when the heap could not be reserved to grow. */
static atomic_uint eden_heap_pieces_used;
static int eden_heap_grows;
/* The heap's range: PS5_OPENGL_HEAP_SIZE when it grows, EDEN_HEAP_WHOLE_SIZE when taken whole. */
static size_t eden_heap_range_size;
static atomic_uint eden_heap_space_hint; /* where the last allocation from the spaces succeeded */
static atomic_uint eden_heap_low_first, eden_heap_low_first_turn; /* EDEN_HEAP_LOW_FIRST (eden_heap_main), the requests counted */
static atomic_flag eden_heap_grow_lock = ATOMIC_FLAG_INIT;

/* ---- Arenas with memory of their own (EDEN_HEAP_ARENA_OWN; eden_heap_own_take) ----
 * The pieces at the top of the heap's range hold no space: each of their 2 MiB slots is one arena's
 * memory, committed alone and given back alone. The spaces grow up from the start of the range and
 * these pieces down from its end; neither takes a piece the other has (both under the growth lock).
 * An arena's mspace still covers EDEN_HEAP_ARENA_PAYLOAD of its slot, as an arena carved from a
 * space does: an address tells its owner the same way for both kinds, so a free looks at nothing
 * more than it did. The 16 KiB left over in each slot are the price (0.8%). */
#define EDEN_HEAP_PIECE_SLOTS (1u << (EDEN_HEAP_PIECE_SHIFT - EDEN_HEAP_ARENA_SHIFT))
/* A slot of those pieces (under the creation lock): nothing there, memory kept for the next arena
 * (the system would not take it back: dev-settings heap_return=off), an arena's, or lost (given
 * back in part: never used again). */
enum { EDEN_HEAP_OWN_NONE = 0, EDEN_HEAP_OWN_KEPT = 1, EDEN_HEAP_OWN_ARENA = 2, EDEN_HEAP_OWN_LOST = 3 };
static unsigned char eden_heap_own_state[EDEN_HEAP_SLOTS];
static atomic_uint eden_heap_own_pieces; /* pieces at the top of the range taken for such arenas */
/* Their memory now, and what went back since the process began (whole 2 MiB blocks). */
static atomic_size_t eden_heap_own_bytes, eden_heap_own_returned;
/* What released arenas carved from a space gave back (2 MiB less 16 KiB each: holes), held so now. */
static atomic_size_t eden_heap_hole_bytes;

/* ---- Free runs of the spaces (EDEN_HEAP_PARK; eden_heap_park_pass, eden_heap_unpark) ----
 * A run is a block the heap took from a space only to learn where the space has free room. The
 * 2 MiB slots that lie wholly inside it are given back to the system, and the block stays taken
 * ("parked"), so the space never reads or writes there. Before the heap grows for a request, a run
 * with the room gets its memory again and is freed to its space. All of it under the growth lock. */
#define EDEN_HEAP_PARK_RUNS 1024u
/* The end of a run's block is kept out of what goes back: the development guard (heap_guard.h)
 * keeps its marks in a block's last bytes. */
#define EDEN_HEAP_PARK_TAIL ((size_t)16384)
static struct {
  void *block;
  size_t size;           /* its usable size */
  uintptr_t first, last; /* the slots wholly inside it: [first, last) */
  unsigned space;        /* the slot of its space */
} eden_heap_park[EDEN_HEAP_PARK_RUNS];
static unsigned eden_heap_park_count;
static unsigned char eden_heap_slot_out[EDEN_HEAP_SLOTS]; /* 1: a run's slot whose memory went back */
/* For each space: its runs, the slots of them that went back, and the passes it is left alone for
 * after a request took a run of it back (a run parked and taken again every few seconds would cost
 * system calls for nothing). */
static unsigned eden_heap_space_runs[EDEN_HEAP_PIECES], eden_heap_space_out[EDEN_HEAP_PIECES];
static unsigned char eden_heap_space_hold[EDEN_HEAP_PIECES];
static unsigned eden_heap_park_hold = 6; /* EDEN_HEAP_PARK_HOLD, read by eden_heap_trim */
static atomic_uint eden_heap_park_runs_now; /* eden_heap_park_count, for a look without the lock */
/* Memory of parked runs given back now, given back since the process began, and taken again. */
static atomic_size_t eden_heap_park_bytes, eden_heap_park_given, eden_heap_park_taken;
/* The time eden_heap_trim took (ns): the last call, the longest, all of them, and the calls. */
static atomic_ullong eden_heap_trim_last_ns, eden_heap_trim_longest_ns, eden_heap_trim_total_ns, eden_heap_trims;

/* Requests of this size or more get memory of their own (eden_heap_pages), freed with them. */
#define EDEN_HEAP_LARGE_REQUEST ((size_t)32 << 20)
#define EDEN_HEAP_LARGE_BLOCKS 256u
/* The large blocks alive: address 0 marks a free entry, 1 one being filled in. */
static struct {
  _Atomic uintptr_t address;
  size_t size;
  int split; /* its memory in pieces (eden_heap_split_pages) */
} eden_heap_large[EDEN_HEAP_LARGE_BLOCKS];
static atomic_uint eden_heap_large_count;
static atomic_size_t eden_heap_large_bytes;

int sceKernelUsleep(unsigned int microseconds);

/* Arena creation is rare (once per thread) but runs under a spin flag, and its holder also takes
 * an mspace lock. The emulated cores and the GPU thread run at real-time priority pinned to
 * one CPU each; spinning there forever starves a preempted lower-priority holder queued on that
 * CPU, which hung game starts. After a short spin, sleep so the holder can run. */
/* (EglantinePS5) No thread waits for memory under this lock or the growth lock: a commit is asked once there
 * (eden_heap_commit, eden_heap_page_in), and memory is waited for with neither held (eden_heap_main,
 * eden_heap_wait_memory). Until build 376 the recovery ran under them, and it can allocate: the service's
 * thread_local variables come from malloc at a thread's first look at them (__emutls_get_address). A thread
 * making its first arena with the pool empty then asked for the lock it held and slept for good, and with it
 * everyone who made an arena or trimmed the heap (a sports game, 127 s). */
static _Atomic unsigned long long eden_heap_create_since, eden_heap_grow_since; /* when the holder took it (ns) */
static _Atomic unsigned long eden_heap_grow_holder;
static atomic_uint eden_heap_trims_skipped; /* trims that found the creation lock taken: no arenas looked at */
static unsigned long long eden_heap_now_ns(void);
static void eden_heap_create_taken(void) {
  atomic_store_explicit(&eden_heap_create_since, eden_heap_now_ns(), memory_order_relaxed);
  atomic_store_explicit(&eden_heap_create_holder, (unsigned long)pthread_self(), memory_order_relaxed);
}
/* For a trim: 1 when the lock is taken now, 0 when another thread has it. */
static int eden_heap_create_try(void) {
  for (unsigned spins = 0; atomic_flag_test_and_set_explicit(&eden_heap_arena_create_lock, memory_order_acquire); ++spins) {
    if (spins == 64)
      return 0;
    __builtin_ia32_pause();
  }
  eden_heap_create_taken();
  return 1;
}
static void eden_heap_create_acquire(void) {
  if (atomic_flag_test_and_set_explicit(&eden_heap_arena_create_lock, memory_order_acquire)) {
    atomic_fetch_add_explicit(&eden_heap_create_waiters, 1, memory_order_relaxed);
    for (unsigned spins = 0;
         atomic_flag_test_and_set_explicit(&eden_heap_arena_create_lock, memory_order_acquire); ++spins) {
      if (spins < 64)
        __builtin_ia32_pause();
      else
        sceKernelUsleep(50);
    }
    atomic_fetch_sub_explicit(&eden_heap_create_waiters, 1, memory_order_relaxed);
  }
  eden_heap_create_taken();
}

static void eden_heap_create_release(void) {
  atomic_store_explicit(&eden_heap_create_holder, 0, memory_order_relaxed);
  atomic_flag_clear_explicit(&eden_heap_arena_create_lock, memory_order_release);
}

/* Development stall reports: the creation lock's holder (0: free) and its waiters. */
unsigned long eden_heap_create_lock_state(unsigned *waiters) {
  if (waiters)
    *waiters = atomic_load_explicit(&eden_heap_create_waiters, memory_order_relaxed);
  return atomic_load_explicit(&eden_heap_create_holder, memory_order_relaxed);
}

/* (EglantinePS5) For the hang report (headless/hang_stacks.h): [0] the creation lock's holder (a pthread_t, 0:
 * free), [1] for how long (ms), [2] its waiters; [3], [4] the same of the growth lock; [5] trims that skipped
 * the arenas. Read without locks. */
void eden_heap_lock_state(unsigned long long out[6]) {
  const unsigned long long now = eden_heap_now_ns();
  const unsigned long long since[2] = {atomic_load_explicit(&eden_heap_create_since, memory_order_relaxed),
                                       atomic_load_explicit(&eden_heap_grow_since, memory_order_relaxed)};
  out[0] = atomic_load_explicit(&eden_heap_create_holder, memory_order_relaxed);
  out[1] = out[0] != 0 && now > since[0] ? (now - since[0]) / 1000000ull : 0;
  out[2] = atomic_load_explicit(&eden_heap_create_waiters, memory_order_relaxed);
  out[3] = atomic_load_explicit(&eden_heap_grow_holder, memory_order_relaxed);
  out[4] = out[3] != 0 && now > since[1] ? (now - since[1]) / 1000000ull : 0;
  out[5] = atomic_load_explicit(&eden_heap_trims_skipped, memory_order_relaxed);
}

static void *eden_heap_owner(const void *address);
static void eden_heap_free_owned(void *address);

/* Per-thread allocation statistics. The live/peak/block counters are process-wide atomics, and
 * updating them on every malloc and free made all allocating threads bounce the same cache
 * lines: EDEN_PERF_ALLOC measured 210 ns per malloc/free pair alone and 874/1590 ns with 4/8
 * threads, while guest cores compile JIT blocks (allocation-heavy) together during loads. Each
 * thread now accumulates its changes and applies them every 64 operations, beyond 1 MiB, and at
 * thread exit; snapshots lag by that much. The record also keeps the thread's arena, and a
 * record freed by an exiting thread is reused with its arena by the next thread. */
/* Freed small blocks are kept per thread and reused without calling into the mspace, whose
 * calls serialise across threads even with separate arenas (EDEN_PERF_ALLOC with per-thread
 * arenas and statistics: 232 ns per pair alone, 803/1423 ns with 4/8 threads). A bin holds blocks
 * whose usable size is in [16 * bin, 16 * bin + 15], linked through their first word, with the
 * usable size in the second; a request of size s takes from bin ceil(s / 16). Bins are bounded,
 * and an exiting thread returns its blocks to their mspaces. */
#define EDEN_TCACHE_BINS 128u
#define EDEN_TCACHE_LIMIT 64u
struct eden_heap_thread {
  void *arena;   /* the arena small requests try first: one of `own`, or one shared at the limit */
  void *own[EDEN_HEAP_THREAD_ARENAS]; /* the arenas this record made, [0, owned) */
  unsigned owned;
  unsigned retry; /* requests to make before looking through `own` again (EDEN_HEAP_ARENA_RETRY) */
  long live;
  long blocks;
  unsigned pending;
  /* Small requests that went to the heap's spaces, frees there, and their cycles: added to the
   * process's totals with live and blocks (eden_heap_flush). */
  unsigned long long spills, spill_cycles, shared_frees, shared_free_cycles;
  void *bins[EDEN_TCACHE_BINS];
  unsigned char counts[EDEN_TCACHE_BINS];
  char name[16]; /* research/heap-memory: the thread's name when it made its second arena */
  /* Scratch arenas (below): this thread's scratch record, claimed at its first scratch request and
   * kept with this record (the next thread on it uses both), and whether a scratch request is in
   * progress (eden_heap_self then answers the scratch record). A scratch record has neither. */
  struct eden_heap_thread *scratch;
  unsigned char scratch_mode;
  unsigned char is_scratch;
  unsigned char waiting; /* (EglantinePS5) in eden_heap_wait_memory: its own requests meanwhile do not wait */
  unsigned scratch_generation; /* eden_heap_scratch_generation when its cache was last emptied */
  unsigned tcache_epoch;       /* eden_heap_tcache_epoch when its cache was last emptied (below) */
};
#define EDEN_HEAP_THREADS 512u
static struct eden_heap_thread eden_heap_threads[EDEN_HEAP_THREADS];
static atomic_uchar eden_heap_thread_used[EDEN_HEAP_THREADS];

static void eden_heap_apply(long bytes, long blocks) {
  if (blocks)
    atomic_fetch_add_explicit(&ps5_heap_blocks, (size_t)blocks, memory_order_relaxed);
  if (bytes >= 0)
    ps5_heap_resize_stats(0, (size_t)bytes);
  else
    ps5_heap_resize_stats((size_t)-bytes, 0);
}

/* The process's totals of the small requests the arenas could not take and of the frees of blocks
 * in the heap's spaces (eden_heap_spill_stats), with their processor cycles. */
static atomic_ullong eden_heap_spills, eden_heap_spill_cycles, eden_heap_shared_frees,
    eden_heap_shared_free_cycles;

/* The processor's cycle counter, where there is one (the console and the x86-64 host). */
static unsigned long long eden_heap_cycles(void) {
#if defined(__x86_64__)
  return __builtin_ia32_rdtsc();
#else
  return 0;
#endif
}

/* After a game (eden_heap_session_trim) every thread that lives on empties its cache of freed blocks
 * at its next flush (every 64 allocations or frees): a cached block counts as live in its arena or
 * space, and the threads that outlive a session (the main thread that tore the game down, the log
 * writer, the launcher's) kept up to 64 blocks a size each, from arenas and spaces all over the heap,
 * which then could not go back. One load every 64 operations; never bumped while a game runs.
 * EDEN_HEAP_SESSION_CACHES=0: not bumped (the caches stay as before). */
static atomic_uint eden_heap_tcache_epoch;
static void eden_heap_tcache_empty(struct eden_heap_thread *self);

static void eden_heap_flush(struct eden_heap_thread *self) {
  const unsigned epoch = atomic_load_explicit(&eden_heap_tcache_epoch, memory_order_relaxed);
  if (__builtin_expect(self->tcache_epoch != epoch, 0)) {
    self->tcache_epoch = epoch;
    eden_heap_tcache_empty(self); /* (frees to the blocks' arenas and spaces; nothing is counted twice) */
  }
  eden_heap_apply(self->live, self->blocks);
  self->live = 0;
  self->blocks = 0;
  self->pending = 0;
  if (self->spills | self->shared_frees) {
    atomic_fetch_add_explicit(&eden_heap_spills, self->spills, memory_order_relaxed);
    atomic_fetch_add_explicit(&eden_heap_spill_cycles, self->spill_cycles, memory_order_relaxed);
    atomic_fetch_add_explicit(&eden_heap_shared_frees, self->shared_frees, memory_order_relaxed);
    atomic_fetch_add_explicit(&eden_heap_shared_free_cycles, self->shared_free_cycles, memory_order_relaxed);
    self->spills = self->spill_cycles = self->shared_frees = self->shared_free_cycles = 0;
  }
}

/* Small requests that went to the heap's spaces and frees of blocks there since the process began,
 * and the cycles they took (the counter's rate is the caller's to find). A thread's last 64
 * operations may not be in them yet. */
void eden_heap_spill_stats(unsigned long long *spills, unsigned long long *spill_cycles,
                           unsigned long long *frees, unsigned long long *free_cycles) {
  if (spills)
    *spills = atomic_load_explicit(&eden_heap_spills, memory_order_relaxed);
  if (spill_cycles)
    *spill_cycles = atomic_load_explicit(&eden_heap_spill_cycles, memory_order_relaxed);
  if (frees)
    *frees = atomic_load_explicit(&eden_heap_shared_frees, memory_order_relaxed);
  if (free_cycles)
    *free_cycles = atomic_load_explicit(&eden_heap_shared_free_cycles, memory_order_relaxed);
}

/* A record's cached blocks back to their arenas or spaces (its own thread only). */
static void eden_heap_tcache_empty(struct eden_heap_thread *self) {
  for (unsigned bin = 0; bin < EDEN_TCACHE_BINS; ++bin) {
    while (self->bins[bin] != NULL) {
      void *block = self->bins[bin];
      self->bins[bin] = *(void **)block;
      eden_heap_free_owned(block);
    }
    self->counts[bin] = 0;
  }
}

/* (EglantinePS5) The arena this record's requests go to from now on (eden_heap_slot_current). */
static void eden_heap_arena_current(const void *arena, int sign) {
  if (arena != NULL)
    atomic_fetch_add_explicit(&eden_heap_slot_current[eden_heap_slot(arena)], sign, memory_order_relaxed);
}
static void eden_heap_use_arena(struct eden_heap_thread *self, void *arena) {
  if (self->arena == arena)
    return;
  eden_heap_arena_current(arena, 1);
  eden_heap_arena_current(self->arena, -1);
  self->arena = arena;
}
/* The same for an arena eden_heap_emptiest_arena gave: this thread is counted in it already. */
static void eden_heap_adopt_arena(struct eden_heap_thread *self, void *arena) {
  eden_heap_arena_current(self->arena, -1);
  self->arena = arena;
}
/* A record's thread comes (1) or goes (-1): its arenas stay with the record, used by no one meanwhile. */
static void eden_heap_record_current(struct eden_heap_thread *self, int sign) {
  eden_heap_arena_current(self->arena, sign);
  if (self->scratch != NULL)
    eden_heap_arena_current(self->scratch->arena, sign);
}
/* A thread takes the record: another one may have gone on in its arena since; then one of its own no
 * thread uses, when it has one. */
static void eden_heap_record_come(struct eden_heap_thread *self) {
  eden_heap_record_current(self, 1);
  if (self->arena == NULL ||
      atomic_load_explicit(&eden_heap_slot_current[eden_heap_slot(self->arena)], memory_order_relaxed) < 2)
    return;
  const char *unshared = getenv("EDEN_HEAP_ARENA_UNSHARED");
  if (unshared != NULL && unshared[0] == '0')
    return;
  for (unsigned i = 0; i < self->owned; ++i) {
    int none = 0;
    if (!eden_heap_arena_retired(self->own[i]) &&
        atomic_compare_exchange_strong_explicit(&eden_heap_slot_current[eden_heap_slot(self->own[i])], &none, 1,
                                                memory_order_relaxed, memory_order_relaxed)) {
      eden_heap_adopt_arena(self, self->own[i]);
      return;
    }
  }
}
/* Arenas threads went on in when theirs were full: ones no thread used, ones another thread used. */
void eden_heap_arena_takeovers(unsigned *unused, unsigned *shared) {
  *unused = atomic_load_explicit(&eden_heap_taken_free, memory_order_relaxed);
  *shared = atomic_load_explicit(&eden_heap_taken_shared, memory_order_relaxed);
}

static void eden_heap_thread_exit(void *value) {
  struct eden_heap_thread *self = value;
  self->scratch_mode = 0;
  eden_heap_tcache_empty(self);
  eden_heap_flush(self);
  if (self->scratch != NULL) {
    eden_heap_tcache_empty(self->scratch);
    eden_heap_flush(self->scratch);
  }
  eden_heap_record_current(self, -1);
  atomic_store_explicit(&eden_heap_thread_used[self - eden_heap_threads], 0, memory_order_release);
}

/* Bytes of empty arenas given back to their spaces so far (eden_heap_release_arenas). */
size_t eden_heap_arenas_given_back(void) {
  return atomic_load_explicit(&eden_heap_arenas_released, memory_order_relaxed);
}

/* Arenas made since the process began (a released arena's place in the list is used again, so the
 * list's length is not this). */
static atomic_uint eden_heap_arenas_made;
unsigned eden_heap_arenas_created(void) {
  return atomic_load_explicit(&eden_heap_arenas_made, memory_order_relaxed);
}

/* Memory the heap's pieces hold now (pieces given back are not counted). */
size_t eden_heap_committed(void) {
  return atomic_load_explicit(&eden_heap_committed_bytes, memory_order_relaxed);
}

/* What the heap holds (its pieces and its large blocks), what of that its blocks use (its own
 * count, which lags each thread's last 64 operations), and what it has given back. */
void eden_heap_usage(size_t *held, size_t *in_use, size_t *returned) {
  if (held)
    *held = atomic_load_explicit(&eden_heap_committed_bytes, memory_order_relaxed) +
            atomic_load_explicit(&eden_heap_large_bytes, memory_order_relaxed);
  if (in_use)
    *in_use = atomic_load_explicit(&ps5_heap_live_bytes, memory_order_relaxed);
  if (returned)
    *returned = atomic_load_explicit(&eden_heap_returned_bytes, memory_order_relaxed);
}

/* Where the heap's held memory that no block uses sits (a measurement for the memory report):
 * freed blocks kept in threads' caches, the per-thread arenas made (2 MiB each, carved from the
 * spaces), and the thread records that hold arenas. Read without locks: a snapshot. */
size_t eden_heap_arena_live;
unsigned eden_heap_arena_empty, eden_heap_arena_quarter;
void eden_heap_slack(size_t *tcache, size_t *arenas, unsigned *threads_with_arenas, unsigned *arena_count) {
  size_t cached = 0;
  unsigned holders = 0, made = 0;
  for (unsigned i = 0; i < EDEN_HEAP_THREADS; ++i) {
    if (!atomic_load_explicit(&eden_heap_thread_used[i], memory_order_relaxed) && eden_heap_threads[i].owned == 0)
      continue;
    for (unsigned bin = 1; bin < EDEN_TCACHE_BINS; ++bin)
      cached += (size_t)eden_heap_threads[i].counts[bin] * bin * 16u;
    if (eden_heap_threads[i].owned != 0) {
      ++holders;
      made += eden_heap_threads[i].owned;
    }
  }
  *tcache = cached;
  /* The arenas there are: a released arena leaves its place in the list empty until the next one
   * takes it, and the list's length counted those places as arenas (2 MiB each). */
  const unsigned listed = atomic_load_explicit(&eden_heap_arena_count, memory_order_relaxed);
  long live = 0;
  unsigned empty = 0, quarter = 0, arenas_now = 0;
  for (unsigned i = 0; i < listed && i < EDEN_HEAP_MAX_ARENAS; ++i) {
    const void *arena = eden_heap_arena_list[i];
    if (arena == NULL)
      continue;
    ++arenas_now;
    const long bytes = atomic_load_explicit(&eden_heap_slot_live[eden_heap_slot(arena)], memory_order_relaxed);
    live += bytes;
    empty += bytes <= 0;
    quarter += bytes < (long)(EDEN_HEAP_ARENA_PAYLOAD / 4);
  }
  eden_heap_arena_live = live > 0 ? (size_t)live : 0;
  eden_heap_arena_empty = empty;
  eden_heap_arena_quarter = quarter;
  *arena_count = arenas_now;
  *arenas = (size_t)arenas_now * EDEN_HEAP_ARENA_SIZE;
  *threads_with_arenas = holders;
  (void)made;
}

/* Memory of the large blocks alive now, and how many there are. */
size_t eden_heap_large_held(unsigned *blocks) {
  if (blocks)
    *blocks = atomic_load_explicit(&eden_heap_large_count, memory_order_relaxed);
  return atomic_load_explicit(&eden_heap_large_bytes, memory_order_relaxed);
}

/* The entry of a large block, or NULL: most addresses are not one, and with none alive
 * nothing is searched. */
static int eden_heap_large_find(const void *address) {
  if (atomic_load_explicit(&eden_heap_large_count, memory_order_acquire) == 0 || address == NULL)
    return -1;
  for (unsigned i = 0; i < EDEN_HEAP_LARGE_BLOCKS; ++i)
    if (atomic_load_explicit(&eden_heap_large[i].address, memory_order_acquire) == (uintptr_t)address)
      return (int)i;
  return -1;
}

/* A large block of its own (zeroed), or NULL: no entry free, or no memory. */
static int eden_heap_wait_begin(void);
static void eden_heap_wait_end(void);
static void *eden_heap_large_allocate(size_t bytes) {
  for (unsigned i = 0; i < EDEN_HEAP_LARGE_BLOCKS; ++i) {
    uintptr_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&eden_heap_large[i].address, &expected, 1, memory_order_acquire,
                                                 memory_order_relaxed))
      continue;
    void *block = eden_heap_pages(bytes);
    int split = 0;
    if (block == NULL) {
      /* No free piece of the pool that large: memory in smaller pieces behind one range. */
      if (eden_heap_wait_begin()) { /* (it waits for memory; no lock of the heap's is held) */
        block = eden_heap_split_pages(bytes);
        eden_heap_wait_end();
      }
      split = 1;
    }
    if (block == NULL) {
      atomic_store_explicit(&eden_heap_large[i].address, 0, memory_order_release);
      return NULL;
    }
    eden_heap_large[i].size = bytes;
    eden_heap_large[i].split = split;
    atomic_fetch_add_explicit(&eden_heap_large_bytes, bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&eden_heap_large_count, 1, memory_order_release);
    atomic_store_explicit(&eden_heap_large[i].address, (uintptr_t)block, memory_order_release);
    return block;
  }
  return NULL;
}

static void eden_heap_large_free(int entry) {
  void *block = (void *)atomic_load_explicit(&eden_heap_large[entry].address, memory_order_relaxed);
  const size_t bytes = eden_heap_large[entry].size;
  /* The entry stops naming the address before the memory goes: the next large block may be
   * given the same address at once. */
  atomic_store_explicit(&eden_heap_large[entry].address, 1, memory_order_release);
  if (eden_heap_large[entry].split)
    eden_heap_split_pages_free(block, bytes);
  else
    eden_heap_pages_free(block, bytes);
  atomic_fetch_sub_explicit(&eden_heap_large_bytes, bytes, memory_order_relaxed);
  atomic_fetch_sub_explicit(&eden_heap_large_count, 1, memory_order_release);
  atomic_store_explicit(&eden_heap_large[entry].address, 0, memory_order_release);
}

static int ps5_heap_ready(void) {
  int state = atomic_load_explicit(&ps5_heap_state, memory_order_acquire);
  if (state == 2)
    return 1;
  if (state != 0)
    return 0;

  int expected = 0;
  if (!atomic_compare_exchange_strong_explicit(
          &ps5_heap_state, &expected, 1, memory_order_acq_rel,
          memory_order_acquire))
    return expected == 2;

  /* Address space for the whole heap and memory for its first piece; where a range cannot be
   * reserved, 3 GiB at once as before. */
  void *base = eden_heap_reserve(PS5_OPENGL_HEAP_SIZE);
  size_t first_size = EDEN_HEAP_PIECE_SIZE;
  unsigned first_pieces = 1;
  if (base != NULL && eden_heap_commit(base, EDEN_HEAP_PIECE_SIZE) == 0) {
    eden_heap_grows = 1;
  } else {
    base = eden_heap_pages(EDEN_HEAP_WHOLE_SIZE);
    first_size = EDEN_HEAP_WHOLE_SIZE;
    first_pieces = (unsigned)(EDEN_HEAP_WHOLE_SIZE >> EDEN_HEAP_PIECE_SHIFT);
  }
  if (base == NULL) {
    atomic_store_explicit(&ps5_heap_state, -1, memory_order_release);
    return 0;
  }

  ps5_heap_base = base;
  eden_heap_range_size = eden_heap_grows ? PS5_OPENGL_HEAP_SIZE : EDEN_HEAP_WHOLE_SIZE;
  ps5_heap_mspace = sceLibcMspaceCreate("Eden-headless", base, first_size, 0);
  if (ps5_heap_mspace == NULL) {
    ps5_heap_base = NULL;
    if (!eden_heap_grows)
      eden_heap_pages_free(base, EDEN_HEAP_WHOLE_SIZE);
    atomic_store_explicit(&ps5_heap_state, -1, memory_order_release);
    return 0;
  }
  atomic_store_explicit(&eden_heap_spaces[0], ps5_heap_mspace, memory_order_relaxed);
  eden_heap_space_first[0] = 0;
  eden_heap_space_span[0] = first_pieces;
  for (unsigned piece = 0; piece < first_pieces; ++piece)
    atomic_store_explicit(&eden_heap_piece_space[piece], ps5_heap_mspace, memory_order_relaxed);
  atomic_store_explicit(&eden_heap_pieces_used, first_pieces, memory_order_relaxed);
  atomic_store_explicit(&eden_heap_committed_bytes, first_size, memory_order_relaxed);
  atomic_store_explicit(&eden_heap_space_count, 1, memory_order_release);
  /* libthr keeps specific data in its own storage; no recursion into malloc. */
  eden_heap_arena_key_valid = pthread_key_create(&eden_heap_arena_key, eden_heap_thread_exit) == 0;

  atomic_store_explicit(&ps5_heap_state, 2, memory_order_release);
  return 1;
}

/* A block inside the heap's range: an arena's or a piece's. */
static int eden_heap_in_range(const void *address) {
  /* Acquire publication before reading non-atomic heap metadata. */
  if (atomic_load_explicit(&ps5_heap_state, memory_order_acquire) != 2)
    return 0;
  uintptr_t value = (uintptr_t)address;
  uintptr_t base = (uintptr_t)ps5_heap_base;
  if (value < base || value - base >= eden_heap_range_size)
    return 0;
  /* A piece given back in part is not the heap's any more. */
  return atomic_load_explicit(&eden_heap_piece_state[(value - base) >> EDEN_HEAP_PIECE_SHIFT],
                              memory_order_relaxed) != 2;
}

/* Any block of this heap: one in its range, or a large block with memory of its own. */
static int ps5_heap_owns(const void *address) {
  return eden_heap_in_range(address) || eden_heap_large_find(address) >= 0;
}

/* The usable size of a block this heap owns. */
static size_t eden_heap_usable(const void *address) {
  if (eden_heap_in_range(address))
    return sceLibcMspaceMallocUsableSize(address);
  const int entry = eden_heap_large_find(address);
  return entry >= 0 ? eden_heap_large[entry].size : 0;
}

static uintptr_t eden_heap_slot(const void *address) {
  return ((uintptr_t)address >> EDEN_HEAP_ARENA_SHIFT) -
         ((uintptr_t)ps5_heap_base >> EDEN_HEAP_ARENA_SHIFT);
}

/* (EglantinePS5) A lock of our own before each arena's and space's mspace. The mspace's own lock is waited for
 * without giving up the CPU: a racing game's replay thread spent 3.29 s of CPU in one free (run 390, frame 473)
 * while a shader worker of the lowest priority stood still for the same 3.29 s with 3 ms of CPU. Here a waiter
 * spins shortly, then sleeps, so the holder can run.
 *
 * EVERY call into an mspace takes it (eden_heap_arena_enter, eden_heap_space_enter). Until build 391 a realloc of a
 * space's block and the trim's parking did not: a thread that held this lock then waited in the mspace's own one for
 * such a thread, everyone else waited here for it, and the priority was lent to the wrong one (an adventure game,
 * run 391c: 7.5 s). No kernel call, wait or guest memory under it: only the mspace's own work.
 *
 * A holder that lost its CPU inside gets it back: after 1 ms of the same holder a waiter raises it to
 * EDEN_HEAP_LEND_PRIORITY (or its own, when that is higher), above every thread of the default priority 700. Its own
 * priority is not enough: on this console a thread waits for a running one of the same priority until that one
 * sleeps, and compiles run for seconds. The holder puts its priority back itself as it gives the lock. A lock's
 * record holds who was raised, so waiters of other locks can lend meanwhile (one flag for all before).
 * EDEN_HEAP_OWN_LOCK=0: not taken, as before (read when a thread looks for an arena). */
#define EDEN_HEAP_LEND_PRIORITY 690 /* 256 goes first, 767 last; 700 is the default */
enum { EDEN_LENT_PENDING = 0, EDEN_LENT_LEFT = -1 };
struct eden_heap_lock {
  _Atomic uintptr_t holder; /* pthread_t, 0: free */
  _Atomic uintptr_t lent;   /* the thread being raised for it, 0: none */
  atomic_int back;          /* its own priority; PENDING: not known yet; LEFT: it gave the lock before, the lender puts it back */
};
static struct eden_heap_lock eden_heap_slot_lock[EDEN_HEAP_SLOTS], eden_heap_space_lock[EDEN_HEAP_PIECES];
static atomic_int eden_heap_own_lock = 1;
static atomic_ullong eden_heap_lock_waits, eden_heap_lock_sleeps, eden_heap_lock_long, eden_heap_lock_lent,
    eden_heap_lock_ns, eden_heap_lock_max;
static atomic_ullong eden_heap_lock_late, eden_heap_lock_front, eden_heap_lock_front_ns, eden_heap_lock_front_max;
static char eden_heap_lock_who[2][64]; /* the longest wait's waiter and holder, of the waiters at the default priority or above */
static atomic_flag eden_heap_lock_who_busy = ATOMIC_FLAG_INIT;
int pthread_getname_np(pthread_t thread, char *name, size_t size);

/* A wait of 200 ms or more, for the heap watch (headless/hang_stacks.h): 0 none, 1 being written, 2 there. */
static atomic_int eden_heap_stuck_state;
static unsigned long long eden_heap_stuck[5];
static void eden_heap_stuck_note(const struct eden_heap_lock *lock, uintptr_t holder, unsigned long long since) {
  int none = 0;
  if (!atomic_compare_exchange_strong_explicit(&eden_heap_stuck_state, &none, 1, memory_order_acquire,
                                               memory_order_relaxed))
    return;
  const int space = lock >= eden_heap_space_lock && lock < eden_heap_space_lock + EDEN_HEAP_PIECES;
  eden_heap_stuck[0] = holder;
  eden_heap_stuck[1] = (uintptr_t)pthread_self();
  eden_heap_stuck[2] = since;
  eden_heap_stuck[3] = (unsigned long long)space;
  eden_heap_stuck[4] = (unsigned long long)(space ? lock - eden_heap_space_lock : lock - eden_heap_slot_lock);
  atomic_store_explicit(&eden_heap_stuck_state, 2, memory_order_release);
}
/* 1: a wait was noted: [0] the holder, [1] the waiter (pthread_t), [2] since when (ns, CLOCK_MONOTONIC), [3] 1 a
 * space 0 an arena, [4] its number. Takes no lock and allocates nothing. */
int eden_heap_stuck_take(unsigned long long out[5]) {
  if (atomic_load_explicit(&eden_heap_stuck_state, memory_order_acquire) != 2)
    return 0;
  for (int i = 0; i < 5; ++i)
    out[i] = eden_heap_stuck[i];
  atomic_store_explicit(&eden_heap_stuck_state, 0, memory_order_release);
  return 1;
}
/* The holder of that lock now (pthread_t, 0: free). */
unsigned long long eden_heap_stuck_holder(unsigned long long space, unsigned long long number) {
  if (number >= (space ? (unsigned long long)EDEN_HEAP_PIECES : (unsigned long long)EDEN_HEAP_SLOTS))
    return 0;
  return atomic_load_explicit(space ? &eden_heap_space_lock[number].holder : &eden_heap_slot_lock[number].holder,
                              memory_order_relaxed);
}

/* `thread` back at `own`, unless someone else gave it another priority meanwhile (vka_boost). */
static void eden_heap_lend_undo(uintptr_t thread, int own) {
  struct sched_param now;
  int policy = 0;
  if (pthread_getschedparam((pthread_t)thread, &policy, &now) != 0 || now.sched_priority > EDEN_HEAP_LEND_PRIORITY)
    return;
  now.sched_priority = own;
  (void)pthread_setschedparam((pthread_t)thread, policy, &now);
}
/* The caller waits for `holder`: raised, unless it runs high enough or is raised already. */
static void eden_heap_lend(struct eden_heap_lock *lock, uintptr_t holder) {
  uintptr_t none = 0;
  if (!atomic_compare_exchange_strong_explicit(&lock->lent, &none, holder, memory_order_seq_cst, memory_order_relaxed))
    return;
  /* (A late LEFT of a holder before this one, which the lender then no longer looked at.) */
  atomic_store_explicit(&lock->back, EDEN_LENT_PENDING, memory_order_seq_cst);
  int own = 0; /* > 0: raised from that */
  /* (After the store above: a holder that gives the lock from now on sees that it is being raised.) */
  if (atomic_load_explicit(&lock->holder, memory_order_seq_cst) == holder) {
    struct sched_param mine, its;
    int policy = 0, my_policy = 0;
    if (pthread_getschedparam((pthread_t)holder, &policy, &its) == 0 &&
        pthread_getschedparam(pthread_self(), &my_policy, &mine) == 0 &&
        its.sched_priority > EDEN_HEAP_LEND_PRIORITY) {
      const int before = its.sched_priority;
      its.sched_priority =
          mine.sched_priority < EDEN_HEAP_LEND_PRIORITY ? mine.sched_priority : EDEN_HEAP_LEND_PRIORITY;
      if (pthread_setschedparam((pthread_t)holder, policy, &its) == 0) {
        own = before;
        atomic_fetch_add_explicit(&eden_heap_lock_lent, 1, memory_order_relaxed);
      }
    }
  }
  if (own > 0) {
    int pending = EDEN_LENT_PENDING;
    if (atomic_compare_exchange_strong_explicit(&lock->back, &pending, own, memory_order_seq_cst, memory_order_relaxed))
      return; /* the holder puts it back (eden_heap_lent_back) */
    eden_heap_lend_undo(holder, own); /* it gave the lock before it could know */
  }
  atomic_store_explicit(&lock->back, EDEN_LENT_PENDING, memory_order_seq_cst);
  atomic_store_explicit(&lock->lent, 0, memory_order_seq_cst);
}
/* The caller gave the lock and was being raised for it. Waits for nobody. */
static __attribute__((noinline)) void eden_heap_lent_back(struct eden_heap_lock *lock, uintptr_t self) {
  int own = EDEN_LENT_PENDING;
  if (atomic_compare_exchange_strong_explicit(&lock->back, &own, EDEN_LENT_LEFT, memory_order_seq_cst,
                                              memory_order_seq_cst) ||
      own == EDEN_LENT_LEFT)
    return; /* the lender is still at it and undoes it */
  atomic_store_explicit(&lock->back, EDEN_LENT_PENDING, memory_order_seq_cst);
  atomic_store_explicit(&lock->lent, 0, memory_order_seq_cst);
  eden_heap_lend_undo(self, own);
}

static __attribute__((noinline)) void eden_heap_lock_wait(struct eden_heap_lock *lock, uintptr_t self) {
  if (atomic_load_explicit(&lock->holder, memory_order_relaxed) == self)
    return; /* this thread's already (a fault inside): the mspace's own lock decides, as before */
  atomic_fetch_add_explicit(&eden_heap_lock_waits, 1, memory_order_relaxed);
  uintptr_t holder = 0;
  int lent = 0, noted = 0; char held_by[64] = ""; /* the last one over 1 ms: asked for while it holds the lock, its thread may end after */
  unsigned long long start = 0, holder_since = 0, late = 0;
  for (unsigned tries = 0;; ++tries) {
    uintptr_t none = 0;
    const uintptr_t now_holder = atomic_load_explicit(&lock->holder, memory_order_relaxed);
    if (now_holder == 0 && atomic_compare_exchange_weak_explicit(&lock->holder, &none, self, memory_order_acquire,
                                                                 memory_order_relaxed))
      break;
    if (tries < 512) {
      __builtin_ia32_pause();
      continue;
    }
    const unsigned long long now = eden_heap_now_ns();
    if (start == 0) {
      start = now;
      atomic_fetch_add_explicit(&eden_heap_lock_sleeps, 1, memory_order_relaxed);
    }
    if (now_holder != 0 && now_holder != holder) {
      holder = now_holder;
      holder_since = now;
      lent = 0;
    }
    /* (Each holder in turn; again every 20 ms, for a raise that met another one under way.) */
    if (now_holder != 0 && now - holder_since > 1000000ull + (unsigned long long)lent * 20000000ull) {
      if (lent++ == 0) (void)pthread_getname_np((pthread_t)now_holder, held_by, sizeof(held_by));
      eden_heap_lend(lock, now_holder);
    }
    if (!noted && now_holder != 0 && now - start > 200000000ull) {
      noted = 1;
      eden_heap_stuck_note(lock, now_holder, start);
    }
    sceKernelUsleep(20);
    /* (A sleep of 20 us that took over 2 ms: this thread had no CPU. The lock may have been free all along, and the
     * holder seen last long gone: run 392c's 9.6 s were such a one's.) */
    const unsigned long long slept = eden_heap_now_ns() - now;
    if (slept > 2000000ull)
      late += slept;
  }
  if (start == 0)
    return;
  const unsigned long long waited = eden_heap_now_ns() - start;
  atomic_fetch_add_explicit(&eden_heap_lock_ns, waited, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_heap_lock_late, late, memory_order_relaxed);
  if (waited < 1000000ull)
    return;
  atomic_fetch_add_explicit(&eden_heap_lock_long, 1, memory_order_relaxed);
  if (waited > atomic_load_explicit(&eden_heap_lock_max, memory_order_relaxed))
    atomic_store_explicit(&eden_heap_lock_max, waited, memory_order_relaxed);
  /* The waits that can hold up a frame: of a thread at the default priority or above. */
  struct sched_param mine;
  int policy = 0;
  if (pthread_getschedparam(pthread_self(), &policy, &mine) != 0 || mine.sched_priority > 700)
    return;
  atomic_fetch_add_explicit(&eden_heap_lock_front, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_heap_lock_front_ns, waited, memory_order_relaxed);
  if (waited > atomic_load_explicit(&eden_heap_lock_front_max, memory_order_relaxed) && holder != 0 &&
      !atomic_flag_test_and_set_explicit(&eden_heap_lock_who_busy, memory_order_acquire)) {
    atomic_store_explicit(&eden_heap_lock_front_max, waited, memory_order_relaxed);
    (void)pthread_getname_np(pthread_self(), eden_heap_lock_who[0], sizeof(eden_heap_lock_who[0]));
    memcpy(eden_heap_lock_who[1], held_by, sizeof(held_by));
    eden_heap_lock_who[0][63] = eden_heap_lock_who[1][63] = 0;
    atomic_flag_clear_explicit(&eden_heap_lock_who_busy, memory_order_release);
  }
}
static inline void eden_heap_lock_take(struct eden_heap_lock *lock) {
  if (!atomic_load_explicit(&eden_heap_own_lock, memory_order_relaxed))
    return;
  const uintptr_t self = (uintptr_t)pthread_self();
  uintptr_t none = 0;
  if (!atomic_compare_exchange_strong_explicit(&lock->holder, &none, self, memory_order_acquire, memory_order_relaxed))
    eden_heap_lock_wait(lock, self);
}
static inline void eden_heap_lock_give(struct eden_heap_lock *lock) {
  const uintptr_t self = (uintptr_t)pthread_self();
  if (atomic_load_explicit(&lock->holder, memory_order_relaxed) != self)
    return;
  atomic_store_explicit(&lock->holder, 0, memory_order_seq_cst);
  if (atomic_load_explicit(&lock->lent, memory_order_seq_cst) == self)
    eden_heap_lent_back(lock, self);
}
/* A space's mspace, around any call into it. */
static inline void eden_heap_space_enter(unsigned slot) { eden_heap_lock_take(&eden_heap_space_lock[slot]); }
static inline void eden_heap_space_leave(unsigned slot) { eden_heap_lock_give(&eden_heap_space_lock[slot]); }
/* Waits for these locks so far: [0] any, [1] past the spin, [2] 1 ms or more, [3] priorities lent, [4] ns past
 * the spin in all, [5] the longest (ns), [6] of [4] the waiter without a CPU (ns); of waiters at the default priority
 * or above: [7] 1 ms or more, [8] ns, [9] the longest, and who: that one's waiter and last holder. */
void eden_heap_lock_waits_stats(unsigned long long out[10], char who[2][64]) {
  out[6] = atomic_load_explicit(&eden_heap_lock_late, memory_order_relaxed);
  out[7] = atomic_load_explicit(&eden_heap_lock_front, memory_order_relaxed);
  out[8] = atomic_load_explicit(&eden_heap_lock_front_ns, memory_order_relaxed);
  out[9] = atomic_load_explicit(&eden_heap_lock_front_max, memory_order_relaxed);
  out[0] = atomic_load_explicit(&eden_heap_lock_waits, memory_order_relaxed);
  out[1] = atomic_load_explicit(&eden_heap_lock_sleeps, memory_order_relaxed);
  out[2] = atomic_load_explicit(&eden_heap_lock_long, memory_order_relaxed);
  out[3] = atomic_load_explicit(&eden_heap_lock_lent, memory_order_relaxed);
  out[4] = atomic_load_explicit(&eden_heap_lock_ns, memory_order_relaxed);
  out[5] = atomic_load_explicit(&eden_heap_lock_max, memory_order_relaxed);
  memcpy(who, eden_heap_lock_who, sizeof(eden_heap_lock_who));
  who[0][63] = who[1][63] = 0;
}

static void eden_heap_arena_enter(const void *address) {
  atomic_fetch_add_explicit(&eden_heap_slot_users[eden_heap_slot(address)], 1, memory_order_seq_cst);
  eden_heap_lock_take(&eden_heap_slot_lock[eden_heap_slot(address)]);
}
static void eden_heap_arena_leave(const void *address) {
  eden_heap_lock_give(&eden_heap_slot_lock[eden_heap_slot(address)]);
  atomic_fetch_sub_explicit(&eden_heap_slot_users[eden_heap_slot(address)], 1, memory_order_release);
}
static int eden_heap_arena_retired(const void *arena) {
  return atomic_load_explicit(&eden_heap_slot_retired[eden_heap_slot(arena)], memory_order_seq_cst) != 0;
}

/* The slot tail belongs to the parent mspace and can hold ordinary allocations. */
static void *eden_heap_arena_owner(const void *address) {
  if (((uintptr_t)address & (EDEN_HEAP_ARENA_SIZE - 1u)) >= EDEN_HEAP_ARENA_PAYLOAD)
    return NULL;
  return atomic_load_explicit(&eden_heap_slots[eden_heap_slot(address)], memory_order_acquire);
}

/* The mspace owning an owned block: its slot's arena, else the space of its piece. */
static void *eden_heap_owner(const void *address) {
  void *arena = eden_heap_arena_owner(address);
  if (arena != NULL)
    return arena;
  const uintptr_t piece = ((uintptr_t)address - (uintptr_t)ps5_heap_base) >> EDEN_HEAP_PIECE_SHIFT;
  return atomic_load_explicit(&eden_heap_piece_space[piece], memory_order_acquire);
}

/* ---- the heap's own spaces ---- */

enum { EDEN_HEAP_MALLOC, EDEN_HEAP_CALLOC, EDEN_HEAP_ALIGNED };

/* Frees a block of a space (not an arena's), counting it off its space. */
static void eden_heap_space_free(void *address) {
  const uintptr_t piece = ((uintptr_t)address - (uintptr_t)ps5_heap_base) >> EDEN_HEAP_PIECE_SHIFT;
  const unsigned slot = atomic_load_explicit(&eden_heap_piece_slot[piece], memory_order_acquire);
  eden_heap_lock_take(&eden_heap_space_lock[slot]);
  sceLibcMspaceFree(atomic_load_explicit(&eden_heap_piece_space[piece], memory_order_acquire), address);
  eden_heap_lock_give(&eden_heap_space_lock[slot]);
  atomic_fetch_sub_explicit(&eden_heap_space_blocks[slot], 1, memory_order_release);
}

/* Frees an owned block (not a large one) to its arena or its space. */
static void eden_heap_free_owned(void *address) {
  void *arena = eden_heap_arena_owner(address);
  if (arena != NULL) {
    eden_heap_arena_enter(address);
    eden_heap_slot_count(address, -1);
    sceLibcMspaceFree(arena, address);
    eden_heap_arena_leave(address);
  } else {
    eden_heap_space_free(address);
  }
}

/* One request to one mspace: malloc(a), calloc(a, b) or an a-aligned block of b bytes. */
static void *eden_heap_space_try(void *space, int kind, size_t a, size_t b) {
  if (kind == EDEN_HEAP_MALLOC)
    return sceLibcMspaceMalloc(space, a);
  if (kind == EDEN_HEAP_CALLOC)
    return sceLibcMspaceCalloc(space, a, b);
  void *address = NULL;
  return sceLibcMspacePosixMemalign(space, &address, a, b) == 0 ? address : NULL;
}

int sceKernelDebugOutText(int channel, const char *text);

/* Why the heap could not grow, for the kernel log: the allocation that asked is about to fail.
 * No stdio here (it allocates), and only the first few times. */
static void eden_heap_grow_refused(const char *line) {
  static atomic_uint reported;
  if (atomic_fetch_add_explicit(&reported, 1, memory_order_relaxed) < 8)
    sceKernelDebugOutText(0, line);
}

/* The last allocation the heap could not make, for the crash report (headless/crash_report.cpp):
 * a std::bad_alloc names neither the size nor the reason, and the report's memory line is read
 * after the failure, when other threads may have given memory back. `why` is the last reason the
 * heap gave for not growing (EDEN_HEAP_WHY_*), on whichever thread asked last. */
enum {
  EDEN_HEAP_WHY_NONE = 0,     /* it did not need to grow, or it grew */
  EDEN_HEAP_WHY_NO_SPACE = 1, /* memory, but no allocator over it */
  EDEN_HEAP_WHY_NO_MEMORY = 2,
  EDEN_HEAP_WHY_AT_LIMIT = 3,
  EDEN_HEAP_WHY_OVERFLOW = 4  /* calloc's count * size does not fit */
};
static atomic_uint eden_heap_grow_why;
static atomic_size_t eden_heap_failed_bytes;
static atomic_uint eden_heap_failed_why;

static void eden_heap_note_failure(size_t bytes, unsigned why) {
  atomic_store_explicit(&eden_heap_failed_bytes, bytes, memory_order_relaxed);
  atomic_store_explicit(&eden_heap_failed_why, why, memory_order_relaxed);
}

static void eden_heap_failed(size_t bytes, unsigned why) {
  eden_heap_note_failure(bytes, why);
  atomic_fetch_add_explicit(&ps5_heap_failures, 1, memory_order_relaxed);
}

/* How many allocations failed, and the size and reason of the last one (0: none). */
size_t eden_heap_last_failure(unsigned *why, size_t *count) {
  if (why)
    *why = atomic_load_explicit(&eden_heap_failed_why, memory_order_relaxed);
  if (count)
    *count = atomic_load_explicit(&ps5_heap_failures, memory_order_relaxed);
  return atomic_load_explicit(&eden_heap_failed_bytes, memory_order_relaxed);
}

static void eden_heap_grow_acquire(void) {
  for (unsigned spins = 0; atomic_flag_test_and_set_explicit(&eden_heap_grow_lock, memory_order_acquire); ++spins) {
    if (spins < 64)
      __builtin_ia32_pause();
    else
      sceKernelUsleep(50);
  }
  atomic_store_explicit(&eden_heap_grow_since, eden_heap_now_ns(), memory_order_relaxed);
  atomic_store_explicit(&eden_heap_grow_holder, (unsigned long)pthread_self(), memory_order_relaxed);
}
static void eden_heap_grow_release(void) {
  atomic_store_explicit(&eden_heap_grow_holder, 0, memory_order_relaxed);
  atomic_flag_clear_explicit(&eden_heap_grow_lock, memory_order_release);
}

/* Adds a space with room for `bytes`: memory for pieces of the range (pieces given back earlier
 * first, else the next ones) and an mspace over them, in a slot given back earlier or a new one.
 * `seen` is the growth the caller tried after: when another thread grew the heap meanwhile, that
 * space is tried first. Returns 0 when the heap is at its limit, -1 when the console has no memory for it
 * now (asked once: the caller waits for some, with no lock held). */
static int eden_heap_grow(size_t bytes, unsigned seen) {
  eden_heap_grow_acquire();
  int grown = 0;
  atomic_store_explicit(&eden_heap_grow_why, EDEN_HEAP_WHY_NONE, memory_order_relaxed);
  const unsigned count = atomic_load_explicit(&eden_heap_space_count, memory_order_relaxed);
  const unsigned used = atomic_load_explicit(&eden_heap_pieces_used, memory_order_relaxed);
  /* The pieces the spaces may have: those below the ones taken for arenas' own memory. */
  const unsigned limit = EDEN_HEAP_PIECES - atomic_load_explicit(&eden_heap_own_pieces, memory_order_relaxed);
  /* Room for the request and for the mspace's own records. */
  const size_t need = bytes + ((size_t)1 << 20);
  const size_t pieces = (need + EDEN_HEAP_PIECE_SIZE - 1) >> EDEN_HEAP_PIECE_SHIFT;
  /* Pieces given back, `pieces` of them in a row, else the next ones. */
  unsigned first = used;
  if (eden_heap_grows && need > bytes) {
    for (unsigned at = 0, run = 0; at < used; ++at) {
      run = atomic_load_explicit(&eden_heap_piece_state[at], memory_order_relaxed) == 1 ? run + 1 : 0;
      if (run == pieces) {
        first = at + 1 - (unsigned)pieces;
        break;
      }
    }
  }
  /* A slot given back, else a new one. */
  unsigned slot = count;
  for (unsigned at = 1; at < count; ++at)
    if (eden_heap_space_span[at] == 0) {
      slot = at;
      break;
    }
  if (atomic_load_explicit(&eden_heap_space_generation, memory_order_relaxed) != seen) {
    grown = 1;
  } else if (eden_heap_grows && need > bytes && slot < EDEN_HEAP_PIECES &&
             (first < used || pieces <= limit - used)) {
    void *start = (char *)ps5_heap_base + ((size_t)first << EDEN_HEAP_PIECE_SHIFT);
    const size_t size = pieces << EDEN_HEAP_PIECE_SHIFT;
    if (eden_heap_commit(start, size) == 0) {
      void *space = sceLibcMspaceCreate("Eden-heap", start, size, 0);
      atomic_fetch_add_explicit(&eden_heap_committed_bytes, size, memory_order_relaxed);
      if (first == used)
        atomic_store_explicit(&eden_heap_pieces_used, used + (unsigned)pieces, memory_order_relaxed);
      if (space != NULL) {
        for (size_t piece = first; piece < first + pieces; ++piece) {
          atomic_store_explicit(&eden_heap_piece_space[piece], space, memory_order_release);
          atomic_store_explicit(&eden_heap_piece_slot[piece], slot, memory_order_release);
          atomic_store_explicit(&eden_heap_piece_state[piece], 0, memory_order_relaxed);
        }
        eden_heap_space_first[slot] = first;
        eden_heap_space_span[slot] = (unsigned)pieces;
        atomic_store_explicit(&eden_heap_space_blocks[slot], 0, memory_order_relaxed);
        atomic_store_explicit(&eden_heap_spaces[slot], space, memory_order_release);
        if (slot == count)
          atomic_store_explicit(&eden_heap_space_count, count + 1, memory_order_release);
        else
          atomic_store_explicit(&eden_heap_space_retired[slot], 0, memory_order_seq_cst);
        atomic_fetch_add_explicit(&eden_heap_space_generation, 1, memory_order_release);
        grown = 1;
      } else {
        /* The memory stays committed but no space is over it: given back at once. */
        if (eden_heap_decommit(start, size) == 1) {
          atomic_fetch_sub_explicit(&eden_heap_committed_bytes, size, memory_order_relaxed);
          for (size_t piece = first; piece < first + pieces; ++piece)
            atomic_store_explicit(&eden_heap_piece_state[piece], 1, memory_order_relaxed);
        }
        atomic_store_explicit(&eden_heap_grow_why, EDEN_HEAP_WHY_NO_SPACE, memory_order_relaxed);
        eden_heap_grow_refused("EDEN_HEAP_GROW refused: no allocator for a new piece\n");
      }
    } else {
      atomic_store_explicit(&eden_heap_grow_why, EDEN_HEAP_WHY_NO_MEMORY, memory_order_relaxed);
      grown = -1;
    }
  } else {
    atomic_store_explicit(&eden_heap_grow_why, EDEN_HEAP_WHY_AT_LIMIT, memory_order_relaxed);
    eden_heap_grow_refused("EDEN_HEAP_GROW refused: the heap is at its limit\n");
  }
  eden_heap_grow_release();
  return grown;
}

/* The address of a slot (the heap's range starts on a slot when it is reserved to grow). */
static void *eden_heap_slot_address(uintptr_t slot) {
  return (char *)ps5_heap_base + ((size_t)slot << EDEN_HEAP_ARENA_SHIFT);
}

/* Whether the next arena gets memory of its own. EDEN_HEAP_ARENA_OWN=0 (env.txt) carves it from the
 * spaces as before. Read at every arena made (rare) and not kept: an arena can be made before
 * main() applies env.txt. Both kinds live side by side; a slot's state says which one it is. */
static int eden_heap_own_wanted(void) {
  if (!eden_heap_grows)
    return 0;
  const char *value = getenv("EDEN_HEAP_ARENA_OWN");
  return value == NULL || value[0] != '0';
}

/* A 2 MiB slot with memory for one arena (under the creation lock): one whose memory was kept,
 * else the highest one with nothing in it, in a piece taken from the top of the range when the
 * ones taken are full. NULL: the spaces have reached those pieces, or the console has no memory
 * (the caller then looks in the spaces, which may have room in memory they hold already). */
static void *eden_heap_own_take(void) {
  unsigned pieces = atomic_load_explicit(&eden_heap_own_pieces, memory_order_relaxed);
  const uintptr_t end = (uintptr_t)EDEN_HEAP_PIECES * EDEN_HEAP_PIECE_SLOTS;
  uintptr_t vacant = end;
  for (uintptr_t slot = end; slot-- > end - (uintptr_t)pieces * EDEN_HEAP_PIECE_SLOTS;) {
    if (eden_heap_own_state[slot] == EDEN_HEAP_OWN_KEPT) {
      eden_heap_own_state[slot] = EDEN_HEAP_OWN_ARENA;
      return eden_heap_slot_address(slot);
    }
    if (eden_heap_own_state[slot] == EDEN_HEAP_OWN_NONE && vacant == end)
      vacant = slot;
  }
  if (vacant == end) {
    eden_heap_grow_acquire();
    if (EDEN_HEAP_PIECES - pieces > atomic_load_explicit(&eden_heap_pieces_used, memory_order_relaxed)) {
      atomic_store_explicit(&eden_heap_own_pieces, ++pieces, memory_order_relaxed);
      vacant = end - (uintptr_t)(pieces - 1) * EDEN_HEAP_PIECE_SLOTS - 1;
    }
    eden_heap_grow_release();
    if (vacant == end)
      return NULL;
  }
  void *block = eden_heap_slot_address(vacant);
  if (eden_heap_commit(block, EDEN_HEAP_ARENA_SIZE) != 0)
    return NULL;
  eden_heap_own_state[vacant] = EDEN_HEAP_OWN_ARENA;
  atomic_fetch_add_explicit(&eden_heap_committed_bytes, EDEN_HEAP_ARENA_SIZE, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_heap_own_bytes, EDEN_HEAP_ARENA_SIZE, memory_order_relaxed);
  return block;
}

/* Such a slot back to the system, whole (under the creation lock; its arena is destroyed and no
 * thread is in it). Returns the bytes that went back: the slot's 2 MiB, or 0 when the system kept
 * them (the next arena takes the slot as it is) or took only a part (the slot is never used again). */
static size_t eden_heap_own_give(void *block) {
  const uintptr_t slot = eden_heap_slot(block);
  const int done = eden_heap_decommit(block, EDEN_HEAP_ARENA_SIZE);
  if (done == 0) {
    eden_heap_own_state[slot] = EDEN_HEAP_OWN_KEPT;
    return 0;
  }
  eden_heap_own_state[slot] = done > 0 ? EDEN_HEAP_OWN_NONE : EDEN_HEAP_OWN_LOST;
  atomic_fetch_sub_explicit(&eden_heap_committed_bytes, EDEN_HEAP_ARENA_SIZE, memory_order_relaxed);
  atomic_fetch_sub_explicit(&eden_heap_own_bytes, EDEN_HEAP_ARENA_SIZE, memory_order_relaxed);
  if (done < 0)
    return 0;
  atomic_fetch_add_explicit(&eden_heap_own_returned, EDEN_HEAP_ARENA_SIZE, memory_order_relaxed);
  return EDEN_HEAP_ARENA_SIZE;
}

/* Empty arenas beyond the first EDEN_HEAP_ARENA_KEEP (8) found go back: an arena whose live count
 * is 0 is retired, and destroyed if no thread is inside it and it is still empty (a free lowers the
 * count inside the arena, so either it is seen inside or it has finished). One with memory of its
 * own gives its 2 MiB back to the system whole. One carved from a space gives its payload back (a
 * hole of 2 MiB less 16 KiB) and its block waits for the next such arena; where that cannot be done
 * the block goes back to its space, which eden_heap_trim can give back once it holds nothing.
 * `keep_now`: how many empty arenas stay this time (after a game: eden_heap_session_trim); below 0,
 * EDEN_HEAP_ARENA_KEEP's. `released_count`: the arenas given back are added to it (NULL: not counted). */
static size_t eden_heap_release_arenas(long keep_now, size_t *released_count) {
  static long keep_setting = -1;
  if (keep_setting < 0) {
    const char *value = getenv("EDEN_HEAP_ARENA_KEEP");
    keep_setting = value != NULL ? strtol(value, NULL, 10) : 8;
  }
  const long keep = keep_now >= 0 ? keep_now : keep_setting;
  /* (EglantinePS5) A trim gives the arenas up when another thread is at them: it runs again in seconds, and
   * the thread that asks may be the one everything waits for. After a game (keep_now) it has them. */
  if (keep_now >= 0) {
    eden_heap_create_acquire();
  } else if (!eden_heap_create_try()) {
    atomic_fetch_add_explicit(&eden_heap_trims_skipped, 1, memory_order_relaxed);
    return 0;
  }
  size_t released = 0;
  long kept = 0;
  const unsigned count = atomic_load_explicit(&eden_heap_arena_count, memory_order_relaxed);
  for (unsigned i = 0; i < count && i < EDEN_HEAP_MAX_ARENAS; ++i) {
    void *arena = eden_heap_arena_list[i];
    if (arena == NULL)
      continue;
    const uintptr_t slot = eden_heap_slot(arena);
    if (atomic_load_explicit(&eden_heap_slot_live[slot], memory_order_seq_cst) > 0)
      continue;
    if (kept < keep) {
      ++kept;
      continue;
    }
    atomic_store_explicit(&eden_heap_slot_retired[slot], 1, memory_order_seq_cst);
    if (atomic_load_explicit(&eden_heap_slot_users[slot], memory_order_seq_cst) != 0 ||
        atomic_load_explicit(&eden_heap_slot_live[slot], memory_order_seq_cst) > 0) {
      atomic_store_explicit(&eden_heap_slot_retired[slot], 0, memory_order_seq_cst);
      continue;
    }
    void *block = eden_heap_arena_blocks_probe[i];
    atomic_store_explicit(&eden_heap_slots[slot], NULL, memory_order_release);
    eden_heap_arena_list[i] = NULL;
    eden_heap_arena_blocks_probe[i] = NULL;
    sceLibcMspaceDestroy(arena);
    if (released_count != NULL)
      ++*released_count;
    if (eden_heap_own_state[slot] == EDEN_HEAP_OWN_ARENA) {
      /* Memory of its own: no space's block, nothing to ask a space about. */
      released += eden_heap_own_give(block);
      continue;
    }
    atomic_fetch_sub_explicit(&eden_heap_arena_backing_probe, sceLibcMspaceMallocUsableSize(block), memory_order_relaxed);
    if (eden_heap_grows && eden_heap_parked_count < EDEN_HEAP_MAX_ARENAS &&
        eden_heap_page_out(block, EDEN_HEAP_ARENA_PAYLOAD) == 1) {
      eden_heap_parked[eden_heap_parked_count++] = block;
      atomic_fetch_sub_explicit(&eden_heap_committed_bytes, EDEN_HEAP_ARENA_PAYLOAD, memory_order_relaxed);
      atomic_fetch_add_explicit(&eden_heap_hole_bytes, EDEN_HEAP_ARENA_PAYLOAD, memory_order_relaxed);
      released += EDEN_HEAP_ARENA_PAYLOAD;
    } else {
      eden_heap_space_free(block); /* a hole in its space: given back only with the whole space */
    }
  }
  eden_heap_create_release();
  atomic_fetch_add_explicit(&eden_heap_arenas_released, released, memory_order_relaxed);
  return released;
}

/* A switch of env.txt with a number: read where it is used (a trim, every few seconds at most) and
 * not kept, so a value set after the first trim counts. */
static long eden_heap_setting(const char *name, long fallback, long low, long high) {
  const char *value = getenv(name);
  if (value == NULL || value[0] == 0)
    return fallback;
  const long parsed = strtol(value, NULL, 10);
  return parsed < low ? low : parsed > high ? high : parsed;
}

static unsigned long long eden_heap_now_ns(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (unsigned long long)now.tv_sec * 1000000000ull + (unsigned long long)now.tv_nsec;
}

/* The slots of one run that still have memory go back, up to `budget` bytes (under the growth
 * lock). Returns the bytes that went back. */
static size_t eden_heap_park_out(unsigned run, size_t budget) {
  size_t given = 0;
  for (uintptr_t at = eden_heap_park[run].first; at < eden_heap_park[run].last && given < budget; ++at) {
    if (eden_heap_slot_out[at] || eden_heap_page_out(eden_heap_slot_address(at), EDEN_HEAP_ARENA_SIZE) != 1)
      continue;
    eden_heap_slot_out[at] = 1;
    eden_heap_space_out[eden_heap_park[run].space]++;
    given += EDEN_HEAP_ARENA_SIZE;
  }
  return given;
}

/* One look through the spaces for free room that holds whole 2 MiB slots (under the growth lock;
 * from eden_heap_trim, every EDEN_HEAP_PARK_S at most). Each space is asked for blocks of 16, 8, 4
 * and 3 MiB for as long as it gives them, largest first, so a long free run goes in few blocks. A
 * block that holds a whole slot is parked and its slots go back to the system; one that holds none
 * is freed again when the space has been asked. Up to `budget` bytes go back in one look: each slot
 * is a system call, and the growth lock is held meanwhile. Returns the bytes that went back.
 *
 * The cost is to the thread that trims, not to an allocation: four requests to each space that has
 * no such room (they fail at once), under the space's own lock for the length of one request each.
 * A space that just had a run taken back is left alone for EDEN_HEAP_PARK_HOLD looks. */
static size_t eden_heap_park_pass(size_t budget) {
  static const size_t sizes[] = {((size_t)16 << 20) + 65536, ((size_t)8 << 20) + 65536, ((size_t)4 << 20) + 65536,
                                 ((size_t)3 << 20) + 65536};
  size_t given = 0;
  /* Runs parked earlier with slots that kept their memory (the budget ended, or a request that
   * wanted the run back found no memory for all of it). */
  for (unsigned run = 0; run < eden_heap_park_count && given < budget; ++run)
    given += eden_heap_park_out(run, budget - given);
  const unsigned count = atomic_load_explicit(&eden_heap_space_count, memory_order_relaxed);
  for (unsigned slot = 0; slot < count && given < budget; ++slot) {
    if (eden_heap_space_span[slot] == 0 ||
        atomic_load_explicit(&eden_heap_space_retired[slot], memory_order_relaxed) != 0)
      continue;
    if (eden_heap_space_hold[slot] != 0) {
      --eden_heap_space_hold[slot];
      continue;
    }
    void *space = atomic_load_explicit(&eden_heap_spaces[slot], memory_order_relaxed);
    void *useless[8];
    unsigned useless_count = 0;
    for (unsigned size = 0; size < sizeof(sizes) / sizeof(sizes[0]); ++size) {
      while (given < budget && useless_count < 8 && eden_heap_park_count < EDEN_HEAP_PARK_RUNS) {
        eden_heap_space_enter(slot);
        void *block = sceLibcMspaceMalloc(space, sizes[size]);
        eden_heap_space_leave(slot);
        if (block == NULL)
          break;
        const size_t usable = sceLibcMspaceMallocUsableSize(block);
        const uintptr_t begin = (uintptr_t)block, end = begin + usable - EDEN_HEAP_PARK_TAIL;
        const unsigned run = eden_heap_park_count;
        eden_heap_park[run].block = block;
        eden_heap_park[run].size = usable;
        eden_heap_park[run].first = eden_heap_slot((const void *)(begin + EDEN_HEAP_ARENA_SIZE - 1));
        eden_heap_park[run].last = eden_heap_slot((const void *)end);
        eden_heap_park[run].space = slot;
        /* The whole run, past the budget if need be: a run with half its memory helps no one. */
        const size_t out = eden_heap_park_out(run, (size_t)-1);
        if (out == 0) {
          useless[useless_count++] = block; /* no whole slot inside it, or the system kept them */
          continue;
        }
        eden_heap_park_count = run + 1;
        eden_heap_space_runs[slot]++;
        given += out;
      }
    }
    while (useless_count != 0) {
      eden_heap_space_enter(slot);
      sceLibcMspaceFree(space, useless[--useless_count]);
      eden_heap_space_leave(slot);
    }
  }
  atomic_store_explicit(&eden_heap_park_runs_now, eden_heap_park_count, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_heap_park_bytes, given, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_heap_park_given, given, memory_order_relaxed);
  atomic_fetch_sub_explicit(&eden_heap_committed_bytes, given, memory_order_relaxed);
  return given;
}

/* One parked run back to its space (under the growth lock): memory behind every slot of it that
 * went back, then the block freed. Memory comes first because the space writes its own records
 * into a block it gets back. 1: done (the run's place in the list goes to the last run); 0: the
 * console has no memory for it (the run stays parked, and the next look gives back what it got
 * here). */
static int eden_heap_unpark_run(unsigned run) {
  const unsigned space = eden_heap_park[run].space;
  size_t taken = 0;
  int done = 1;
  for (uintptr_t at = eden_heap_park[run].first; at < eden_heap_park[run].last; ++at) {
    if (!eden_heap_slot_out[at])
      continue;
    if (eden_heap_commit(eden_heap_slot_address(at), EDEN_HEAP_ARENA_SIZE) != 0) {
      done = 0;
      break;
    }
    eden_heap_slot_out[at] = 0;
    eden_heap_space_out[space]--;
    taken += EDEN_HEAP_ARENA_SIZE;
  }
  atomic_fetch_add_explicit(&eden_heap_committed_bytes, taken, memory_order_relaxed);
  atomic_fetch_sub_explicit(&eden_heap_park_bytes, taken, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_heap_park_taken, taken, memory_order_relaxed);
  if (!done)
    return 0;
  eden_heap_space_enter(space);
  sceLibcMspaceFree(atomic_load_explicit(&eden_heap_spaces[space], memory_order_relaxed), eden_heap_park[run].block);
  eden_heap_space_leave(space);
  eden_heap_park[run] = eden_heap_park[--eden_heap_park_count];
  eden_heap_space_runs[space]--;
  eden_heap_space_hold[space] = (unsigned char)eden_heap_park_hold;
  atomic_store_explicit(&eden_heap_park_runs_now, eden_heap_park_count, memory_order_relaxed);
  return 1;
}

/* A request found no room in the spaces: before the heap grows for it, parked room goes back to
 * its space, where the request then finds it. The smallest run that has the room; else runs that
 * lie one after another in a space and have it together (a long free run was parked as several
 * blocks, and the space joins them again when they are freed), the shortest such row. Returns 1
 * when something went back (the caller asks the spaces again), 0 when no parked room fits or the
 * console has no memory for it (the heap then grows, or the request fails, as before).
 *
 * Without this a request would make the heap grow by a piece while the spaces had the room, only
 * parked. With it a request that used to fit still fits; it pays for the memory to be put back
 * (system calls, 2 MiB each), which is why a space is left alone for a while afterwards. */
static int eden_heap_unpark(size_t bytes) {
  if (atomic_load_explicit(&eden_heap_park_runs_now, memory_order_relaxed) == 0)
    return 0;
  eden_heap_grow_acquire();
  int done = 0;
  unsigned best = EDEN_HEAP_PARK_RUNS;
  for (unsigned run = 0; run < eden_heap_park_count; ++run)
    if (eden_heap_park[run].size - 256 >= bytes &&
        (best == EDEN_HEAP_PARK_RUNS || eden_heap_park[run].size < eden_heap_park[best].size))
      best = run;
  if (best != EDEN_HEAP_PARK_RUNS) {
    done = eden_heap_unpark_run(best);
  } else {
    /* Rows of runs: for each space, its runs by address (at most EDEN_HEAP_ROW of them looked at). */
    enum { EDEN_HEAP_ROW = 64 };
    void *row[EDEN_HEAP_ROW];
    unsigned row_count = 0;
    size_t row_size = (size_t)-1;
    const unsigned count = atomic_load_explicit(&eden_heap_space_count, memory_order_relaxed);
    for (unsigned space = 0; space < count; ++space) {
      if (eden_heap_space_runs[space] < 2)
        continue;
      unsigned sorted[EDEN_HEAP_ROW], sorted_count = 0;
      for (unsigned run = 0; run < eden_heap_park_count && sorted_count < EDEN_HEAP_ROW; ++run) {
        if (eden_heap_park[run].space != space)
          continue;
        unsigned place = sorted_count++;
        for (; place > 0 && (uintptr_t)eden_heap_park[sorted[place - 1]].block > (uintptr_t)eden_heap_park[run].block; --place)
          sorted[place] = sorted[place - 1];
        sorted[place] = run;
      }
      for (unsigned from = 0; from < sorted_count; ++from) {
        size_t size = eden_heap_park[sorted[from]].size;
        for (unsigned to = from + 1; to < sorted_count; ++to) {
          /* The next run starts where this one ends, but for the space's record between them. */
          const uintptr_t end = (uintptr_t)eden_heap_park[sorted[to - 1]].block + eden_heap_park[sorted[to - 1]].size;
          if ((uintptr_t)eden_heap_park[sorted[to]].block - end > 64)
            break;
          size += eden_heap_park[sorted[to]].size;
          if (size - 256 < bytes)
            continue;
          if (size < row_size) {
            row_size = size;
            row_count = to - from + 1;
            for (unsigned i = 0; i < row_count; ++i)
              row[i] = eden_heap_park[sorted[from + i]].block;
          }
          break;
        }
      }
    }
    /* By their blocks: a run that goes back gives its place in the list to another. */
    for (unsigned i = 0; i < row_count; ++i)
      for (unsigned run = 0; run < eden_heap_park_count; ++run)
        if (eden_heap_park[run].block == row[i]) {
          done |= eden_heap_unpark_run(run);
          break;
        }
  }
  /* A thread that found no room at the same moment asks the spaces again before it grows. */
  if (done)
    atomic_fetch_add_explicit(&eden_heap_space_generation, 1, memory_order_release);
  eden_heap_grow_release();
  return done;
}

/* A space that holds no block but has parked runs goes back (under the growth lock, the space
 * retired and no thread in it): the runs' blocks are the only ones in it and are the heap's own, so
 * nothing reads the space again. The slots that still have memory go one by one; the runs are
 * forgotten. 1: all of it went back, 0: nothing did (the space is as it was), -1: a part (its
 * pieces are never used again). `gone` gets the bytes that went back now. */
static int eden_heap_decommit_parked(unsigned slot, size_t *gone) {
  const uintptr_t first = (uintptr_t)eden_heap_space_first[slot] * EDEN_HEAP_PIECE_SLOTS;
  const uintptr_t last = first + (uintptr_t)eden_heap_space_span[slot] * EDEN_HEAP_PIECE_SLOTS;
  unsigned out = 0, kept = 0;
  for (uintptr_t at = first; at < last; ++at) {
    if (eden_heap_slot_out[at])
      continue;
    if (eden_heap_page_out(eden_heap_slot_address(at), EDEN_HEAP_ARENA_SIZE) == 1)
      ++out;
    else
      ++kept;
  }
  *gone = (size_t)out << EDEN_HEAP_ARENA_SHIFT;
  if (out == 0 && kept != 0)
    return 0;
  for (uintptr_t at = first; at < last; ++at)
    eden_heap_slot_out[at] = 0;
  for (unsigned run = 0; run < eden_heap_park_count;)
    if (eden_heap_park[run].space == slot)
      eden_heap_park[run] = eden_heap_park[--eden_heap_park_count];
    else
      ++run;
  atomic_fetch_sub_explicit(&eden_heap_park_bytes, (size_t)eden_heap_space_out[slot] << EDEN_HEAP_ARENA_SHIFT,
                            memory_order_relaxed);
  eden_heap_space_out[slot] = 0;
  eden_heap_space_runs[slot] = 0;
  eden_heap_space_hold[slot] = 0;
  atomic_store_explicit(&eden_heap_park_runs_now, eden_heap_park_count, memory_order_relaxed);
  return kept == 0 ? 1 : -1;
}

/* Gives back to the system what the heap holds and does not use, as far as it can be told apart:
 * empty arenas (eden_heap_release_arenas), every space but the first that holds no block (the
 * space is retired, its memory released, its address space kept for a later growth), and the
 * 2 MiB slots inside free room of the spaces that stay (eden_heap_park_pass; EDEN_HEAP_PARK=0: not
 * these). Returns the bytes given back.
 *
 * eden_heap_trim_parts is the same with what changes after a game (eden_heap_session_trim): `keep`
 * empty arenas stay (below 0: EDEN_HEAP_ARENA_KEEP's 8), and with `force_park` the free runs are
 * looked for now, whenever the last look was, up to `park_budget` bytes. `parts` (NULL: none) gets
 * what went back by kind: [0] bytes of empty arenas, [1] their count, [2] bytes of empty spaces,
 * [3] their count, [4] bytes of free 2 MiB runs of the spaces that stay. */
static atomic_uint eden_heap_scratch_generation;
static size_t eden_heap_trim_parts(long keep, int force_park, size_t park_budget, size_t parts[5]) {
  size_t scratch_parts[5];
  if (parts == NULL)
    parts = scratch_parts;
  for (unsigned i = 0; i < 5; ++i)
    parts[i] = 0;
  if (atomic_load_explicit(&ps5_heap_state, memory_order_acquire) != 2 || !eden_heap_grows)
    return 0;
  const unsigned long long start = eden_heap_now_ns();
  atomic_fetch_add_explicit(&eden_heap_scratch_generation, 1, memory_order_relaxed);
  size_t returned = eden_heap_release_arenas(keep, &parts[1]);
  parts[0] = returned;
  eden_heap_grow_acquire();
  const unsigned count = atomic_load_explicit(&eden_heap_space_count, memory_order_relaxed);
  for (unsigned slot = 1; slot < count; ++slot) {
    if (eden_heap_space_span[slot] == 0 ||
        atomic_load_explicit(&eden_heap_space_blocks[slot], memory_order_relaxed) != 0)
      continue;
    atomic_store_explicit(&eden_heap_space_retired[slot], 1, memory_order_seq_cst);
    if (atomic_load_explicit(&eden_heap_space_users[slot], memory_order_seq_cst) != 0 ||
        atomic_load_explicit(&eden_heap_space_blocks[slot], memory_order_acquire) != 0) {
      atomic_store_explicit(&eden_heap_space_retired[slot], 0, memory_order_seq_cst);
      continue;
    }
    const unsigned first = eden_heap_space_first[slot], span = eden_heap_space_span[slot];
    const size_t size = (size_t)span << EDEN_HEAP_PIECE_SHIFT;
    /* What the space holds now: its pieces less the slots its parked runs gave back already. */
    const size_t held = size - ((size_t)eden_heap_space_out[slot] << EDEN_HEAP_ARENA_SHIFT);
    size_t gone = held;
    const int done = eden_heap_space_runs[slot] != 0
                         ? eden_heap_decommit_parked(slot, &gone)
                         : eden_heap_decommit((char *)ps5_heap_base + ((size_t)first << EDEN_HEAP_PIECE_SHIFT), size);
    if (done == 0) {
      /* Kept as it was (dev-settings heap_return=off, or nothing to give back): usable again. */
      atomic_store_explicit(&eden_heap_space_retired[slot], 0, memory_order_seq_cst);
      continue;
    }
    for (unsigned piece = first; piece < first + span; ++piece) {
      atomic_store_explicit(&eden_heap_piece_space[piece], NULL, memory_order_release);
      atomic_store_explicit(&eden_heap_piece_state[piece], done > 0 ? 1 : 2, memory_order_relaxed);
    }
    eden_heap_space_span[slot] = 0;
    atomic_store_explicit(&eden_heap_spaces[slot], NULL, memory_order_release);
    atomic_fetch_sub_explicit(&eden_heap_committed_bytes, held, memory_order_relaxed);
    if (done > 0) {
      returned += gone;
      parts[2] += gone;
      parts[3] += 1;
    }
  }
  /* The free room of the spaces that stay. Not at every call: the pool's keeper trims every 10 s
   * and the thread that asks whether memory is short every 2 s while it is, and a run given back
   * the moment it is free would be taken again by the next request of its size. */
  static unsigned long long parked_at;
  eden_heap_park_hold = (unsigned)eden_heap_setting("EDEN_HEAP_PARK_HOLD", 6, 0, 255);
  atomic_store_explicit(&eden_heap_low_first, (unsigned)eden_heap_setting("EDEN_HEAP_LOW_FIRST", 0, 0, 1000000), memory_order_relaxed);
  const unsigned long long every = (unsigned long long)eden_heap_setting("EDEN_HEAP_PARK_S", 10, 0, 3600) * 1000000000ull;
  const char *park = getenv("EDEN_HEAP_PARK");
  if ((park == NULL || park[0] != '0') && (force_park || parked_at == 0 || start - parked_at >= every)) {
    parked_at = start != 0 ? start : 1;
    parts[4] = eden_heap_park_pass(force_park ? park_budget
                                              : (size_t)eden_heap_setting("EDEN_HEAP_PARK_PASS_MIB", 128, 2, 4096) << 20);
    returned += parts[4];
  }
  eden_heap_grow_release();
  atomic_fetch_add_explicit(&eden_heap_returned_bytes, returned, memory_order_relaxed);
  const unsigned long long took = eden_heap_now_ns() - start;
  atomic_store_explicit(&eden_heap_trim_last_ns, took, memory_order_relaxed);
  if (took > atomic_load_explicit(&eden_heap_trim_longest_ns, memory_order_relaxed))
    atomic_store_explicit(&eden_heap_trim_longest_ns, took, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_heap_trim_total_ns, took, memory_order_relaxed);
  atomic_fetch_add_explicit(&eden_heap_trims, 1, memory_order_relaxed);
  return returned;
}

size_t eden_heap_trim(void) {
  return eden_heap_trim_parts(-1, 0, 0, NULL);
}

/* What went back to the system and how, for the heap report (EDEN_HEAP_GIVEBACK, headless/
 * performance.cpp). Bytes unless said: [0] arenas' own memory now, [1] of it given back since the
 * process began (whole 2 MiB blocks), [2] parked runs' memory given back now (whole 2 MiB blocks),
 * [3] the parked runs (a count), [4] given back by parking since the process began, [5] taken again
 * for requests, [6] holes now (released arenas carved from a space: 2 MiB less 16 KiB each), [7]
 * given back as such holes since the process began, [8] the time the last eden_heap_trim took (ns),
 * [9] the longest, [10] all of them, [11] the calls. Read without locks: a snapshot. */
void eden_heap_give_back(size_t out[12]) {
  const size_t own_returned = atomic_load_explicit(&eden_heap_own_returned, memory_order_relaxed);
  const size_t arenas_returned = atomic_load_explicit(&eden_heap_arenas_released, memory_order_relaxed);
  out[0] = atomic_load_explicit(&eden_heap_own_bytes, memory_order_relaxed);
  out[1] = own_returned;
  out[2] = atomic_load_explicit(&eden_heap_park_bytes, memory_order_relaxed);
  out[3] = atomic_load_explicit(&eden_heap_park_runs_now, memory_order_relaxed);
  out[4] = atomic_load_explicit(&eden_heap_park_given, memory_order_relaxed);
  out[5] = atomic_load_explicit(&eden_heap_park_taken, memory_order_relaxed);
  out[6] = atomic_load_explicit(&eden_heap_hole_bytes, memory_order_relaxed);
  out[7] = arenas_returned > own_returned ? arenas_returned - own_returned : 0;
  out[8] = (size_t)atomic_load_explicit(&eden_heap_trim_last_ns, memory_order_relaxed);
  out[9] = (size_t)atomic_load_explicit(&eden_heap_trim_longest_ns, memory_order_relaxed);
  out[10] = (size_t)atomic_load_explicit(&eden_heap_trim_total_ns, memory_order_relaxed);
  out[11] = (size_t)atomic_load_explicit(&eden_heap_trims, memory_order_relaxed);
}

/* ---- After a game, in the same process (headless/performance.cpp SessionCleanup) ----
 * The game's threads are gone and what they made is freed, but a trim gave back only part of what the
 * heap then held for nothing (a creature game: 238 MiB of pieces kept for 17 MiB in use). An arena or a space
 * goes back only when it holds no block, and a freed block a thread keeps in its cache (up to 64 of a
 * size, 8 MiB at most a thread) still counts as one. The thread that tore the game down freed most of
 * the game's objects and kept the last of them, from arenas and spaces all over the heap; the threads
 * that live on (the log writer, the launcher's) kept theirs. So after a game:
 *  - this thread's caches go back now, and every other thread's at its next flush (every 64
 *    allocations or frees: eden_heap_tcache_epoch; `other_threads` 0: not those);
 *  - every empty arena goes back but `keep` (below 0: EDEN_HEAP_ARENA_KEEP's 8); a few stay, so a thread
 *    that may make no first arena of its own (EDEN_HEAP_FIRST_ARENAS were made) still finds one to share;
 *  - the free 2 MiB runs of the spaces that stay go back now, whenever the last look was, and all of
 *    them (up to 4 GiB in one look, not EDEN_HEAP_PARK_PASS_MIB).
 * The same trim as any other otherwise, under the same locks: a thread that allocates meanwhile is safe.
 * `out`: [0] bytes of this thread's cached blocks that went back to their arenas, then
 * eden_heap_trim_parts's: [1] bytes of empty arenas, [2] their count, [3] bytes of empty spaces, [4] their
 * count, [5] bytes of free runs of the spaces. Returns the bytes given back to the system. */
static size_t eden_heap_tcache_held(const struct eden_heap_thread *self) {
  size_t bytes = 0;
  for (unsigned bin = 1; bin < EDEN_TCACHE_BINS; ++bin)
    for (void *block = self->bins[bin]; block != NULL; block = *(void **)block)
      bytes += ((size_t *)block)[1];
  return bytes;
}

size_t eden_heap_session_trim(size_t out[6], int other_threads, long keep) {
  for (unsigned i = 0; i < 6; ++i)
    out[i] = 0;
  if (atomic_load_explicit(&ps5_heap_state, memory_order_acquire) != 2 || !eden_heap_grows)
    return 0;
  if (other_threads)
    atomic_fetch_add_explicit(&eden_heap_tcache_epoch, 1, memory_order_relaxed);
  if (eden_heap_arena_key_valid) {
    struct eden_heap_thread *self = pthread_getspecific(eden_heap_arena_key);
    if (self != NULL && !self->scratch_mode) {
      struct eden_heap_thread *const records[2] = {self, self->scratch};
      for (unsigned r = 0; r < 2; ++r) {
        if (records[r] == NULL)
          continue;
        out[0] += eden_heap_tcache_held(records[r]);
        eden_heap_tcache_empty(records[r]);
        records[r]->tcache_epoch = atomic_load_explicit(&eden_heap_tcache_epoch, memory_order_relaxed);
        eden_heap_flush(records[r]);
      }
    }
  }
  size_t parts[5];
  const size_t returned = eden_heap_trim_parts(keep, 1, (size_t)4096 << 20, parts);
  for (unsigned i = 0; i < 5; ++i)
    out[1 + i] = parts[i];
  return returned;
}

/* What the heap holds now, by kind (the log after a game). Bytes unless said: [0] the first space (it
 * stays: the launcher's and the app's own blocks), [1] the other spaces' memory, [2] their count, [3]
 * blocks taken from them (a released arena carved from one waiting there counts), [4] arenas with
 * memory of their own: their memory, [5] their count, [6] of them empty, [7] holding under 64 KiB,
 * [8] scratch ones, [9] arenas carved from the spaces (a count; their memory is the spaces'), [10] live
 * blocks in all arenas, [11] released carved arenas waiting in their spaces (each keeps its space from
 * going back), [12] the spaces' free runs given back now, [13] large blocks' memory, [14] their count,
 * [15] freed blocks kept in threads' caches (approximate: a bin's size), [16] threads keeping some,
 * [17] thread records that made arenas. Under the creation and growth locks, briefly; nothing allocates. */
void eden_heap_census(size_t out[18]) {
  for (unsigned i = 0; i < 18; ++i)
    out[i] = 0;
  if (atomic_load_explicit(&ps5_heap_state, memory_order_acquire) != 2)
    return;
  eden_heap_create_acquire();
  eden_heap_grow_acquire();
  const unsigned spaces = atomic_load_explicit(&eden_heap_space_count, memory_order_relaxed);
  for (unsigned slot = 0; slot < spaces && slot < EDEN_HEAP_PIECES; ++slot) {
    if (eden_heap_space_span[slot] == 0)
      continue;
    size_t bytes = ((size_t)eden_heap_space_span[slot] << EDEN_HEAP_PIECE_SHIFT) -
                   ((size_t)eden_heap_space_out[slot] << EDEN_HEAP_ARENA_SHIFT);
    /* Less the payloads of released carved arenas waiting there (their memory went back). */
    for (unsigned i = 0; i < eden_heap_parked_count; ++i) {
      const uintptr_t piece = ((uintptr_t)eden_heap_parked[i] - (uintptr_t)ps5_heap_base) >> EDEN_HEAP_PIECE_SHIFT;
      if (piece < EDEN_HEAP_PIECES && atomic_load_explicit(&eden_heap_piece_slot[piece], memory_order_relaxed) == slot &&
          bytes >= EDEN_HEAP_ARENA_PAYLOAD)
        bytes -= EDEN_HEAP_ARENA_PAYLOAD;
    }
    if (slot == 0) {
      out[0] = bytes;
      continue;
    }
    out[1] += bytes;
    out[2] += 1;
    const long blocks = atomic_load_explicit(&eden_heap_space_blocks[slot], memory_order_relaxed);
    out[3] += blocks > 0 ? (size_t)blocks : 0;
  }
  out[4] = atomic_load_explicit(&eden_heap_own_bytes, memory_order_relaxed);
  const unsigned listed = atomic_load_explicit(&eden_heap_arena_count, memory_order_relaxed);
  long live = 0;
  for (unsigned i = 0; i < listed && i < EDEN_HEAP_MAX_ARENAS; ++i) {
    const void *arena = eden_heap_arena_list[i];
    if (arena == NULL)
      continue;
    const uintptr_t slot = eden_heap_slot(arena);
    const long bytes = atomic_load_explicit(&eden_heap_slot_live[slot], memory_order_relaxed);
    live += bytes > 0 ? bytes : 0;
    if (eden_heap_own_state[slot] != EDEN_HEAP_OWN_ARENA) {
      out[9] += 1;
      continue;
    }
    out[5] += 1;
    out[6] += bytes <= 0;
    out[7] += bytes > 0 && bytes < 65536;
    out[8] += atomic_load_explicit(&eden_heap_slot_scratch[slot], memory_order_relaxed) != 0;
  }
  out[10] = (size_t)live;
  out[11] = eden_heap_parked_count;
  eden_heap_grow_release();
  eden_heap_create_release();
  out[12] = atomic_load_explicit(&eden_heap_park_bytes, memory_order_relaxed);
  out[13] = atomic_load_explicit(&eden_heap_large_bytes, memory_order_relaxed);
  out[14] = atomic_load_explicit(&eden_heap_large_count, memory_order_relaxed);
  for (unsigned i = 0; i < EDEN_HEAP_THREADS; ++i) {
    const struct eden_heap_thread *t = &eden_heap_threads[i];
    size_t cached = 0;
    for (unsigned bin = 1; bin < EDEN_TCACHE_BINS; ++bin)
      cached += (size_t)t->counts[bin] * bin * 16u;
    out[15] += cached;
    out[16] += cached != 0;
    out[17] += t->owned != 0;
  }
}

/* What of the heap an address is (the pool's blocks, in the log after a game): 0 none of it, 1 the
 * first space, 2 another space, 3 an arena's own 2 MiB slot, 4 a slot at the top of the range that holds
 * no arena now, 5 a piece of the range no space holds now, 6 a large block with memory in pieces. */
int eden_heap_kind_of(uintptr_t address) {
  if (atomic_load_explicit(&ps5_heap_state, memory_order_acquire) != 2)
    return 0;
  const uintptr_t base = (uintptr_t)ps5_heap_base;
  if (address >= base && address - base < eden_heap_range_size) {
    const uintptr_t piece = (address - base) >> EDEN_HEAP_PIECE_SHIFT;
    if (piece >= EDEN_HEAP_PIECES - atomic_load_explicit(&eden_heap_own_pieces, memory_order_relaxed))
      return eden_heap_own_state[eden_heap_slot((const void *)address)] == EDEN_HEAP_OWN_ARENA ? 3 : 4;
    if (atomic_load_explicit(&eden_heap_piece_space[piece], memory_order_relaxed) == NULL)
      return 5;
    return atomic_load_explicit(&eden_heap_piece_slot[piece], memory_order_relaxed) == 0 ? 1 : 2;
  }
  for (unsigned i = 0; i < EDEN_HEAP_LARGE_BLOCKS; ++i) {
    const uintptr_t at = atomic_load_explicit(&eden_heap_large[i].address, memory_order_relaxed);
    if (at > 1 && eden_heap_large[i].split && address >= at && address - at < eden_heap_large[i].size + ((size_t)2 << 20))
      return 6;
  }
  return 0;
}

/* A block from the heap's spaces, then from a new one. A small request starts at the space that
 * served the last one (it is asked for millions of times: compiled-code records); a request of
 * 1 MiB or more starts at the first space, which keeps the later ones free of long-lived blocks
 * and able to take the next large request. */
/* One request to one slot's space, unless the slot is retired. A thread counts itself in the
 * slot first and then looks at the flag; eden_heap_trim sets the flag first and then looks at the
 * count (both sequentially consistent): a space is given back only when no thread is in it, and
 * none can enter it once it is retired. */
static void *eden_heap_space_use(unsigned slot, int kind, size_t a, size_t b) {
  atomic_fetch_add_explicit(&eden_heap_space_users[slot], 1, memory_order_seq_cst);
  void *address = NULL;
  /* (EglantinePS5) Zeroed after the lock: a space's blocks are large ones, up to many MiB. */
  const int zero = kind == EDEN_HEAP_CALLOC && (b == 0 || a <= SIZE_MAX / b);
  if (atomic_load_explicit(&eden_heap_space_retired[slot], memory_order_seq_cst) == 0) {
    eden_heap_lock_take(&eden_heap_space_lock[slot]);
    void *const space = atomic_load_explicit(&eden_heap_spaces[slot], memory_order_acquire);
    address = zero ? eden_heap_space_try(space, EDEN_HEAP_MALLOC, a * b, 0) : eden_heap_space_try(space, kind, a, b);
    eden_heap_lock_give(&eden_heap_space_lock[slot]);
    if (address != NULL)
      atomic_fetch_add_explicit(&eden_heap_space_blocks[slot], 1, memory_order_relaxed);
  }
  atomic_fetch_sub_explicit(&eden_heap_space_users[slot], 1, memory_order_release);
  if (zero && address != NULL)
    memset(address, 0, a * b);
  return address;
}

/* EDEN_HEAP_LOW_FIRST=N (0: off, the default; headless/main.cpp sets it for an adventure game). A small request is
 * served where the last one was (eden_heap_space_hint), so once every space has been full the requests go round all
 * of them and leave something long-lived in each: at the end of a run in the second village 508 MiB of the 1,581 the heap held
 * were free (build 372, 40 spaces of 32 MiB), with 8 MiB of it in whole blocks the trim could give back. With N,
 * every Nth such request begins at the first space again, so the low spaces fill up and the high ones empty: their
 * free runs, or the spaces whole, then go back with the trim. Cost: the full spaces asked before one that has room,
 * once in N requests. The setting is read by eden_heap_trim, so nothing changes before the pool was short once. */
/* (EglantinePS5) `wait`: with no memory for a new piece, some is waited for (the service packs or trims, 2 s at
 * most, 20 tries) and everything is tried again: the spaces, the parked runs (2 MiB each: what came back may
 * be enough for one), a piece. No lock is held meanwhile. 0: one try, under the creation lock. */
static void *eden_heap_main_(int kind, size_t a, size_t b, int wait) {
  const size_t bytes = kind == EDEN_HEAP_MALLOC ? a : kind == EDEN_HEAP_CALLOC ? a * b : a + b;
  unsigned tries = 0;
  unsigned long long start = 0;
  for (;;) {
    const unsigned generation = atomic_load_explicit(&eden_heap_space_generation, memory_order_acquire);
    const unsigned count = atomic_load_explicit(&eden_heap_space_count, memory_order_acquire);
    const int small = bytes < ((size_t)1 << 20);
    /* (EglantinePS5, EDEN_HEAP_LOW_FIRST) Every so many small requests look from the first space on again. */
    if (small) {
      const unsigned every = atomic_load_explicit(&eden_heap_low_first, memory_order_relaxed);
      if (every != 0 && atomic_fetch_add_explicit(&eden_heap_low_first_turn, 1, memory_order_relaxed) % every == 0)
        atomic_store_explicit(&eden_heap_space_hint, 0, memory_order_relaxed);
    }
    const unsigned hint = small ? atomic_load_explicit(&eden_heap_space_hint, memory_order_relaxed) : 0;
    for (unsigned i = 0; i < count; ++i) {
      const unsigned index = (hint + i) % count;
      void *address = eden_heap_space_use(index, kind, a, b);
      if (address != NULL) {
        if (small && i != 0)
          atomic_store_explicit(&eden_heap_space_hint, index, memory_order_relaxed);
        return address;
      }
    }
    if (bytes == 0)
      return NULL;
    /* Room the spaces have behind a parked run first (one load when there is none). */
    if (eden_heap_unpark(bytes))
      continue;
    const int grown = eden_heap_grow(bytes, generation);
    if (grown > 0)
      continue;
    if (grown < 0 && wait && &eden_heap_wait_memory != NULL && eden_heap_wait_begin()) {
      if (start == 0)
        start = eden_heap_now_ns();
      const int again = eden_heap_wait_memory(((bytes + ((size_t)1 << 20) + EDEN_HEAP_PIECE_SIZE - 1) >> EDEN_HEAP_PIECE_SHIFT)
                                                  << EDEN_HEAP_PIECE_SHIFT, tries++, start);
      eden_heap_wait_end();
      if (again)
        continue;
    }
    if (grown < 0)
      eden_heap_grow_refused("EDEN_HEAP_GROW refused: the console has no memory for a new piece\n");
    return NULL;
  }
}
static void *eden_heap_main(int kind, size_t a, size_t b) {
  return eden_heap_main_(kind, a, b, 1);
}

/* Allocate and register one arena block from the heap (NULL on failure, or at the limit: of first
 * arenas for a thread's first, of all arenas for another). (EglantinePS5) Memory is asked for once and not
 * waited for: the caller then shares an arena that is there, or uses the spaces, which wait with no lock. */
static void *eden_heap_create_arena(int first, int scratch) {
  eden_heap_create_acquire();
  void *arena = NULL;
  const unsigned count = atomic_load_explicit(&eden_heap_arena_count, memory_order_relaxed);
  /* A place an arena was given back from, else a new one at the end. */
  unsigned index = count;
  for (unsigned i = 0; i < count && i < EDEN_HEAP_MAX_ARENAS; ++i)
    if (eden_heap_arena_list[i] == NULL) {
      index = i;
      break;
    }
  if (index < EDEN_HEAP_MAX_ARENAS && (!first || eden_heap_first_arenas < EDEN_HEAP_FIRST_ARENAS)) {
    /* Memory of its own (a whole 2 MiB slot outside the spaces); else, as before, a block of a
     * space: one a released arena left waiting, or a new one. */
    void *block = eden_heap_own_wanted() ? eden_heap_own_take() : NULL;
    const int own = block != NULL;
    if (block == NULL && eden_heap_parked_count != 0 &&
        eden_heap_page_in(eden_heap_parked[eden_heap_parked_count - 1], EDEN_HEAP_ARENA_PAYLOAD) == 1) {
      block = eden_heap_parked[--eden_heap_parked_count];
      atomic_fetch_add_explicit(&eden_heap_committed_bytes, EDEN_HEAP_ARENA_PAYLOAD, memory_order_relaxed);
      atomic_fetch_sub_explicit(&eden_heap_hole_bytes, EDEN_HEAP_ARENA_PAYLOAD, memory_order_relaxed);
    }
    if (block == NULL)
      block = eden_heap_main_(EDEN_HEAP_ALIGNED, EDEN_HEAP_ARENA_SIZE, EDEN_HEAP_ARENA_PAYLOAD, 0);
    if (block != NULL) {
      arena = sceLibcMspaceCreate("Eden-arena", block, EDEN_HEAP_ARENA_PAYLOAD, 0);
      if (arena != NULL) {
        const uintptr_t slot = eden_heap_slot(block);
        atomic_store_explicit(&eden_heap_slot_retired[slot], 0, memory_order_seq_cst);
        atomic_store_explicit(&eden_heap_slot_scratch[slot], (unsigned char)(scratch != 0), memory_order_relaxed);
        eden_heap_arena_list[index] = arena;
        eden_heap_arena_blocks_probe[index] = block;
        if (!own) /* a space's block: one with memory of its own has no record of a space before it */
          atomic_fetch_add_explicit(&eden_heap_arena_backing_probe, sceLibcMspaceMallocUsableSize(block), memory_order_relaxed);
        atomic_store_explicit(&eden_heap_slots[slot], arena, memory_order_release);
        if (index == count)
          atomic_store_explicit(&eden_heap_arena_count, count + 1, memory_order_release);
        atomic_fetch_add_explicit(&eden_heap_arenas_made, 1, memory_order_relaxed);
        if (first)
          eden_heap_first_arenas++;
      } else if (own) {
        (void)eden_heap_own_give(block);
      } else {
        eden_heap_space_free(block);
      }
    }
  }
  eden_heap_create_release();
  return arena;
}

/* This thread's record, claimed on its first allocation. NULL: none free (process-wide counters). */
static struct eden_heap_thread *eden_heap_claim(void) {
  for (unsigned i = 0; i < EDEN_HEAP_THREADS; ++i) {
    unsigned char expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&eden_heap_thread_used[i], &expected, 1,
                                                 memory_order_acquire, memory_order_relaxed))
      continue;
    struct eden_heap_thread *self = &eden_heap_threads[i];
    self->live = 0;
    self->blocks = 0;
    self->pending = 0;
    self->retry = 0;  /* its arenas (own) stay: this thread uses them */
    self->scratch_mode = 0;
    self->waiting = 0;
    self->tcache_epoch = atomic_load_explicit(&eden_heap_tcache_epoch, memory_order_relaxed);
    eden_heap_record_come(self);
    return self;
  }
  return NULL;
}

/* This thread's ordinary record, claimed on its first allocation. */
static struct eden_heap_thread *eden_heap_ordinary(void) {
  if (!eden_heap_arena_key_valid)
    return NULL;
  struct eden_heap_thread *self = pthread_getspecific(eden_heap_arena_key);
  if (self != NULL)
    return self;
  self = eden_heap_claim();
  if (self != NULL && pthread_setspecific(eden_heap_arena_key, self) != 0) {
    eden_heap_record_current(self, -1);
    atomic_store_explicit(&eden_heap_thread_used[self - eden_heap_threads], 0, memory_order_release);
    return NULL;
  }
  return self;
}

/* (EglantinePS5) This thread begins to wait for memory: 0 when it does already. What it allocates on the way (a
 * thread_local variable's first use, a log line) then takes what there is, or fails, and does not wait inside. */
static int eden_heap_wait_begin(void) {
  struct eden_heap_thread *self = eden_heap_ordinary();
  if (self == NULL)
    return 1;
  if (self->waiting)
    return 0;
  self->waiting = 1;
  return 1;
}
static void eden_heap_wait_end(void) {
  struct eden_heap_thread *self = eden_heap_ordinary();
  if (self != NULL)
    self->waiting = 0;
}

/* The record this request uses: the scratch one during a scratch request, else the ordinary one. */
static struct eden_heap_thread *eden_heap_self(void) {
  struct eden_heap_thread *self = eden_heap_ordinary();
  return self != NULL && self->scratch_mode ? self->scratch : self;
}

static void eden_heap_charge(struct eden_heap_thread *self, long bytes, long blocks) {
  self->live += bytes;
  self->blocks += blocks;
  if (++self->pending >= 64 || self->live > (1l << 20) || self->live < -(1l << 20))
    eden_heap_flush(self);
}

static void eden_heap_account(long bytes, long blocks) {
  struct eden_heap_thread *self = eden_heap_self();
  if (self == NULL)
    eden_heap_apply(bytes, blocks);
  else
    eden_heap_charge(self, bytes, blocks);
}

static void *eden_heap_record(void *address, size_t bytes) {
  if (address == NULL) {
    if (bytes != 0)
      eden_heap_note_failure(bytes, atomic_load_explicit(&eden_heap_grow_why, memory_order_relaxed));
    return ps5_heap_record_allocation(address, bytes != 0); /* counts the failure */
  }
  eden_heap_account((long)eden_heap_usable(address), 1);
  return address;
}

/* This thread's arena, created on its first small allocation. NULL = the heap's own spaces. */
static void *eden_heap_thread_arena(void) {
  struct eden_heap_thread *self = eden_heap_self();
  if (self == NULL)
    return NULL;
  if (self->arena != NULL && !eden_heap_arena_retired(self->arena))
    return self->arena;
  eden_heap_use_arena(self, NULL);
  void *arena = eden_heap_emptiest_arena(NULL, self->is_scratch);
  if (arena != NULL) {
    eden_heap_adopt_arena(self, arena);
    return arena;
  }
  arena = eden_heap_create_arena(!self->is_scratch, self->is_scratch);
  if (arena == NULL) {
    /* Arena limit reached: share the existing arenas round-robin. */
    const unsigned count = atomic_load_explicit(&eden_heap_arena_count, memory_order_acquire);
    if (count == 0)
      return NULL;
    arena = NULL;
    for (unsigned tries = 0; arena == NULL && tries < count; ++tries)
      arena = eden_heap_arena_list[atomic_fetch_add_explicit(&eden_heap_next_shared, 1, memory_order_relaxed) % count];
    if (arena == NULL)
      return NULL;
  } else if (self->owned < EDEN_HEAP_THREAD_ARENAS) {
    self->own[self->owned++] = arena;
  }
  eden_heap_use_arena(self, arena);
  return arena;
}

static void eden_heap_slot_count(const void *address, long sign) {
  if (address != NULL)
    atomic_fetch_add_explicit(&eden_heap_slot_live[eden_heap_slot(address)],
                              sign * (long)sceLibcMspaceMallocUsableSize((void *)address), memory_order_relaxed);
}
static void *eden_heap_arena_try(void *arena, size_t count, size_t size, int zero) {
  eden_heap_arena_enter(arena);
  void *address = NULL;
  if (!eden_heap_arena_retired(arena)) {
    address = zero ? sceLibcMspaceCalloc(arena, count, size) : sceLibcMspaceMalloc(arena, count * size);
    eden_heap_slot_count(address, 1);
  }
  eden_heap_arena_leave(arena);
  return address;
}

/* A small block from this thread's arenas: the one it uses; when that one is full, another of its
 * own with room, which it then uses; when none has, a new one (for a request under
 * EDEN_HEAP_ARENA_GROW_REQUEST, while the thread and the process are under their limits). NULL:
 * the heap's own spaces take the request. */
/* The emptiest arena of the process, when it is under half full: a thread that would make a new
 * arena takes it instead. Arenas stay with the thread records that made them, so threads that
 * come and go left arenas empty or nearly so while others kept making new ones (a racing game: 802 MiB of
 * arenas holding 368 MiB, 44 of them empty). Their mspaces are shared safely (as at the arena
 * limit). EDEN_HEAP_ARENA_REUSE=0 makes new arenas as before. The caller is counted in the arena given
 * (eden_heap_slot_current): it adopts it, or takes the count back. */
static void *eden_heap_emptiest_arena(const void *except, int scratch) {
  const char *setting = getenv("EDEN_HEAP_ARENA_REUSE");
  if (setting != NULL && setting[0] == '0')
    return NULL;
  const unsigned count = atomic_load_explicit(&eden_heap_arena_count, memory_order_acquire);
  const char *own_lock = getenv("EDEN_HEAP_OWN_LOCK");
  atomic_store_explicit(&eden_heap_own_lock, own_lock == NULL || own_lock[0] != '0', memory_order_relaxed);
  const char *unshared = getenv("EDEN_HEAP_ARENA_UNSHARED");
  const int look = unshared == NULL || unshared[0] != '0';
  const long half = (long)(EDEN_HEAP_ARENA_PAYLOAD / 2);
  for (unsigned tries = 0;; ++tries) {
    void *best = NULL;
    long best_live = half;
    int best_users = 0;
    for (unsigned i = 0; i < count && i < EDEN_HEAP_MAX_ARENAS; ++i) {
      void *arena = eden_heap_arena_list[i];
      if (arena == NULL || arena == except || eden_heap_arena_retired(arena) ||
          atomic_load_explicit(&eden_heap_slot_scratch[eden_heap_slot(arena)], memory_order_relaxed) != (scratch != 0))
        continue;
      const long live = atomic_load_explicit(&eden_heap_slot_live[eden_heap_slot(arena)], memory_order_relaxed);
      const int users = look ? atomic_load_explicit(&eden_heap_slot_current[eden_heap_slot(arena)], memory_order_relaxed) : 0;
      if (live < half && (best == NULL || users < best_users || (users == best_users && live < best_live))) {
        best = arena;
        best_live = live;
        best_users = users;
        if (live <= 0 && users <= 0)
          break;
      }
    }
    if (best == NULL)
      return NULL;
    /* The caller is counted in it from here on; another thread may have been first at an unused one: look again. */
    atomic_int *current = &eden_heap_slot_current[eden_heap_slot(best)];
    int none = 0;
    if (!look || best_users > 0 || tries >= 8)
      atomic_fetch_add_explicit(current, 1, memory_order_relaxed);
    else if (!atomic_compare_exchange_strong_explicit(current, &none, 1, memory_order_relaxed, memory_order_relaxed))
      continue;
    return best;
  }
}

/* The most arenas one thread makes: EDEN_HEAP_THREAD_ARENAS, or fewer with the env.txt switch
 * EDEN_HEAP_THREAD_ARENAS_MAX (1..128). Arenas are only given back when empty, and threads that
 * build shaders keep a few long-lived blocks in each: on a 12 GiB pool, an adventure game's eight driver
 * threads held 317 arenas (634 MiB) for 125 MiB of blocks when the GPU ran out. Past the cap their
 * requests go to the heap's shared spaces, which every thread reuses. */
static unsigned eden_heap_thread_arena_cap(void) {
  /* Read again until set: an arena can be made before main() applies env.txt. Only the path that
   * makes a new arena asks, so the lookup is rare. */
  static int cap = -1;
  if (cap < 0) {
    const char *value = getenv("EDEN_HEAP_THREAD_ARENAS_MAX");
    if (value == NULL)
      return EDEN_HEAP_THREAD_ARENAS;
    long parsed = strtol(value, NULL, 10);
    if (parsed < 1 || parsed > (long)EDEN_HEAP_THREAD_ARENAS)
      parsed = EDEN_HEAP_THREAD_ARENAS;
    fprintf(stderr, "EDEN_HEAP_THREAD_ARENAS_MAX %ld\n", parsed);
    cap = (int)parsed;
  }
  return (unsigned)cap;
}

static void *eden_heap_arena_allocate(size_t count, size_t size, int zero) {
  void *arena = eden_heap_thread_arena();
  if (arena == NULL)
    return NULL;
  void *address = eden_heap_arena_try(arena, count, size, zero);
  if (address != NULL)
    return address;
  struct eden_heap_thread *self = eden_heap_self();
  if (self == NULL)
    return NULL;
  if (self->retry != 0) {
    --self->retry;
    return NULL;
  }
  unsigned busy = 0; /* (EglantinePS5) own arenas another thread went on in: asked after the others */
  for (unsigned pass = 0; pass < 2 && (pass == 0 || busy != 0); ++pass) {
    for (unsigned i = 0; i < self->owned; ++i) {
      void *other = self->own[i];
      if (eden_heap_arena_retired(other)) {
        /* Given back (eden_heap_release_arenas): its place in the record goes to the last one. */
        self->own[i--] = self->own[--self->owned];
        continue;
      }
      if (other == arena)
        continue;
      const int used = atomic_load_explicit(&eden_heap_slot_current[eden_heap_slot(other)], memory_order_relaxed) > 0;
      if (used != (int)pass) {
        busy += pass == 0;
        continue;
      }
      address = eden_heap_arena_try(other, count, size, zero);
      if (address != NULL) {
        eden_heap_use_arena(self, other);
        return address;
      }
    }
  }
  if (count * size >= EDEN_HEAP_ARENA_GROW_REQUEST)
    return NULL;
  void *reuse = eden_heap_emptiest_arena(arena, self->is_scratch);
  if (reuse != NULL) {
    address = eden_heap_arena_try(reuse, count, size, zero);
    if (address != NULL) {
      atomic_fetch_add_explicit(atomic_load_explicit(&eden_heap_slot_current[eden_heap_slot(reuse)], memory_order_relaxed) > 1
                                    ? &eden_heap_taken_shared : &eden_heap_taken_free, 1, memory_order_relaxed);
      eden_heap_adopt_arena(self, reuse);
      return address;
    }
    eden_heap_arena_current(reuse, -1);
  }
  if (self->name[0] == 0) {
    extern int pthread_getname_np(pthread_t, char *, size_t);
    /* The console's call writes the whole name (up to 32 characters), whatever the size passed. */
    char full[64] = {0};
    (void)pthread_getname_np(pthread_self(), full, sizeof(full));
    full[sizeof(full) - 1] = 0;
    strncpy(self->name, full, sizeof(self->name) - 1);
    self->name[sizeof(self->name) - 1] = 0;
    if (self->name[0] == 0)
      self->name[0] = '?';
  }
  void *fresh = self->owned < eden_heap_thread_arena_cap() ? eden_heap_create_arena(0, self->is_scratch) : NULL;
  if (fresh == NULL) {
    /* At a limit, or no memory for one: each look through the arenas costs a request to each,
     * so the next few requests go straight to the heap's spaces. */
    self->retry = EDEN_HEAP_ARENA_RETRY;
    return NULL;
  }
  self->own[self->owned++] = fresh;
  eden_heap_use_arena(self, fresh);
  return eden_heap_arena_try(fresh, count, size, zero);
}

/* A small request no arena took, from the heap's spaces, counted with its cycles. */
static void *eden_heap_spill(size_t count, size_t size, int zero) {
  const unsigned long long start = eden_heap_cycles();
  void *address = zero ? eden_heap_main(EDEN_HEAP_CALLOC, count, size)
                       : eden_heap_main(EDEN_HEAP_MALLOC, count * size, 0);
  const unsigned long long cycles = eden_heap_cycles() - start;
  struct eden_heap_thread *self = eden_heap_self();
  if (self != NULL) {
    self->spills++;
    self->spill_cycles += cycles;
  } else {
    atomic_fetch_add_explicit(&eden_heap_spills, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&eden_heap_spill_cycles, cycles, memory_order_relaxed);
  }
  return address;
}

/* Gives an owned block back to its arena, or to the heap's space, counting the latter (its lock is
 * the one every thread shares). */
static void eden_heap_release(void *address) {
  void *arena = eden_heap_arena_owner(address);
  if (arena != NULL) {
    eden_heap_arena_enter(address);
    eden_heap_slot_count(address, -1);
    sceLibcMspaceFree(arena, address);
    eden_heap_arena_leave(address);
    return;
  }
  const unsigned long long start = eden_heap_cycles();
  eden_heap_space_free(address);
  const unsigned long long cycles = eden_heap_cycles() - start;
  struct eden_heap_thread *self = eden_heap_self();
  if (self != NULL) {
    self->shared_frees++;
    self->shared_free_cycles += cycles;
  } else {
    atomic_fetch_add_explicit(&eden_heap_shared_frees, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&eden_heap_shared_free_cycles, cycles, memory_order_relaxed);
  }
}

/* A cached block for bytes (0 < bytes <= 16 * (EDEN_TCACHE_BINS - 1)), charged as allocated. */
static void *eden_tcache_take(size_t bytes) {
  const size_t bin = (bytes + 15) >> 4;
  if (bytes == 0 || bin >= EDEN_TCACHE_BINS)
    return NULL;
  struct eden_heap_thread *self = eden_heap_self();
  if (self == NULL || self->bins[bin] == NULL)
    return NULL;
  void *block = self->bins[bin];
  self->bins[bin] = ((void **)block)[0];
  self->counts[bin]--;
  eden_heap_charge(self, (long)((size_t *)block)[1], 1);
  return block;
}

/* Keeps a freed owned block of this usable size; 0 when the bin is full or out of range. */
static int eden_tcache_keep(void *address, size_t usable) {
  const size_t bin = usable >> 4;
  if (bin == 0 || bin >= EDEN_TCACHE_BINS)
    return 0;
  struct eden_heap_thread *self = eden_heap_self();
  if (self == NULL || self->counts[bin] >= EDEN_TCACHE_LIMIT)
    return 0;
  /* A block of the other kind's arena kept here would be handed to a request of this kind: a
   * long-lived block in a scratch arena keeps that arena from going back (and the reverse fills
   * ordinary arenas with compiler blocks). It goes back to its arena instead. */
  if (eden_heap_arena_owner(address) != NULL &&
      atomic_load_explicit(&eden_heap_slot_scratch[eden_heap_slot(address)], memory_order_relaxed) !=
          self->is_scratch)
    return 0;
  /* A scratch record keeps only blocks of the arena it allocates from now. The driver's compile
   * threads are a pool that waits between loads: blocks cached from its other arenas would hold
   * those arenas (a cached block counts as live) until the thread's next build, which may not come
   * before the pool runs short. This way a waiting thread holds one arena at most. */
  if (self->is_scratch && eden_heap_arena_owner(address) != self->arena)
    return 0;
  ((void **)address)[0] = self->bins[bin];
  ((size_t *)address)[1] = usable;
  self->bins[bin] = address;
  self->counts[bin]++;
  eden_heap_charge(self, -(long)usable, -1);
  return 1;
}

/* ---- Where the live blocks come from (a measurement, reported by eden_heap_sites_report) ----
 * One block in EDEN_SITE_RATE, and every block of 1 MiB or more, is followed from its allocation to
 * its free. At the allocation the stack above the allocator is read for the first return addresses
 * that fall in the app's code; the bytes of the block are added to the
 * group of that chain, and taken off again when it is freed. A group is a place in the emulator that
 * asks for memory, as far as the first calls up say. Sampled blocks count EDEN_SITE_RATE times. */
extern const char __eden_text_start[];
extern const char __eden_text_end[];
#define EDEN_SITE_BLOCKS 524288u
/* (EglantinePS5) 16384 groups filled within minutes of a racing game (keys carry stale stack words): 1.9 GiB of large
 * blocks and 10 GiB of sampled ones were never counted in a 51-minute probe (EDEN_HEAP_SITES_LOST no_group). */
#define EDEN_SITE_TABLE 131072u
/* Chains are grouped by their first EDEN_SITE_KEY return addresses: stale words of the stack further
 * up split one caller into many groups and filled the table. */
#define EDEN_SITE_KEY 3u
#define EDEN_SITE_PCS 10u
#define EDEN_SITE_TOP 48u
#define EDEN_SITE_RATE 128u
#define EDEN_SITE_BIG ((size_t)1 << 20)

/* Bytes of followed blocks that found no group (table full) or no block entry (probes full). */
static _Atomic long eden_site_lost_big, eden_site_lost_sampled, eden_site_nobox_big, eden_site_nobox_sampled;
static struct {
  _Atomic uintptr_t address; /* 0 free, 1 given back */
  unsigned site;
  unsigned big;
  size_t size;
} eden_site_blocks[EDEN_SITE_BLOCKS];
static struct {
  _Atomic uintptr_t hash;
  uintptr_t pcs[EDEN_SITE_PCS];
  _Atomic long exact_bytes, sampled_bytes, exact_blocks, sampled_blocks;
  _Atomic long flow_bytes; /* research: bytes ever allocated here (big exact + sampled x rate) */
  _Atomic long pin_bytes;  /* research: scratch for the report (bytes in arenas under a quarter full) */
} eden_site_table[EDEN_SITE_TABLE];

static int eden_site_sampled(const void *address) {
  return (((uintptr_t)address * 0x9E3779B97F4A7C15ull) >> 57) == 0;
}

static unsigned eden_site_slot(const void *address) {
  /* Not the sampling hash: sampled addresses share its top bits and piled into a few slots. */
  uint64_t x = (uint64_t)(uintptr_t)address >> 4;
  x ^= x >> 33;
  x *= 0xFF51AFD7ED558CCDull;
  x ^= x >> 33;
  return (unsigned)(x % EDEN_SITE_BLOCKS);
}

static __attribute__((noinline)) unsigned eden_site_collect(uintptr_t pcs[EDEN_SITE_PCS]) {
  const uintptr_t low = (uintptr_t)__eden_text_start + 8, high = (uintptr_t)__eden_text_end;
  const uintptr_t *stack = (const uintptr_t *)__builtin_frame_address(0);
  /* The result is written after the scan: the array of the caller lies in the stack being read. */
  uintptr_t local[EDEN_SITE_PCS] = {0};
  unsigned found = 0;
  /* Never past the page (16 KiB) that holds the frame: a thread's stack can end a few hundred bytes
   * above, and what lies after it is not mapped. */
  const uintptr_t page_end = (((uintptr_t)stack | 0x3FFFu) + 1);
  const unsigned room = (unsigned)((page_end - (uintptr_t)stack) / sizeof(uintptr_t));
  for (unsigned i = 0; i < 256 && i < room && found < EDEN_SITE_PCS; ++i) {
    const uintptr_t value = stack[i];
    /* The app's code is execute-only on the console: its bytes cannot be read to check that the
     * address follows a call (the system ends the process). A stale word of the stack can be taken
     * for a return address; the chain is read with that in mind. */
    if (value < low || value >= high || (found != 0 && local[found - 1] == value))
      continue;
    local[found++] = value;
  }
  for (unsigned i = 0; i < EDEN_SITE_PCS; ++i)
    pcs[i] = local[i];
  return found;
}

static __attribute__((noinline)) void eden_site_alloc(const void *address, size_t size) {
  if (address == NULL)
    return;
  const unsigned big = size >= EDEN_SITE_BIG;
  if (!big && !eden_site_sampled(address))
    return;
  uintptr_t pcs[EDEN_SITE_PCS] = {0};
  eden_site_collect(pcs);
  uintptr_t hash = 0xCBF29CE484222325ull;
  for (unsigned i = 0; i < EDEN_SITE_KEY; ++i)
    hash = (hash ^ pcs[i]) * 0x100000001B3ull;
  hash |= 1;
  unsigned site = EDEN_SITE_TABLE;
  for (unsigned probe = 0; probe < 64; ++probe) {
    const unsigned at = (unsigned)((hash >> 12) + probe) % EDEN_SITE_TABLE;
    uintptr_t expected = 0;
    if (atomic_compare_exchange_strong_explicit(&eden_site_table[at].hash, &expected, hash, memory_order_acq_rel,
                                                memory_order_acquire)) {
      for (unsigned i = 0; i < EDEN_SITE_PCS; ++i)
        eden_site_table[at].pcs[i] = pcs[i];
      site = at;
      break;
    }
    if (expected == hash) {
      site = at;
      break;
    }
  }
  if (site != EDEN_SITE_TABLE)
    atomic_fetch_add_explicit(&eden_site_table[site].flow_bytes, big ? (long)size : (long)EDEN_SITE_RATE * (long)size,
                              memory_order_relaxed);
  if (site == EDEN_SITE_TABLE) {
    atomic_fetch_add_explicit(big ? &eden_site_lost_big : &eden_site_lost_sampled, (long)size, memory_order_relaxed);
    return;
  }
  const unsigned first = eden_site_slot(address);
  for (unsigned probe = 0; probe < 16; ++probe) {
    const unsigned at = (first + probe) % EDEN_SITE_BLOCKS;
    uintptr_t value = atomic_load_explicit(&eden_site_blocks[at].address, memory_order_relaxed);
    if (value > 1)
      continue;
    if (atomic_compare_exchange_strong_explicit(&eden_site_blocks[at].address, &value, (uintptr_t)address,
                                                memory_order_acq_rel, memory_order_relaxed)) {
      eden_site_blocks[at].site = site;
      eden_site_blocks[at].big = big;
      eden_site_blocks[at].size = size;
      if (big) {
        atomic_fetch_add_explicit(&eden_site_table[site].exact_bytes, (long)size, memory_order_relaxed);
        atomic_fetch_add_explicit(&eden_site_table[site].exact_blocks, 1, memory_order_relaxed);
      } else {
        atomic_fetch_add_explicit(&eden_site_table[site].sampled_bytes, (long)size, memory_order_relaxed);
        atomic_fetch_add_explicit(&eden_site_table[site].sampled_blocks, 1, memory_order_relaxed);
      }
      return;
    }
  }
  atomic_fetch_add_explicit(big ? &eden_site_nobox_big : &eden_site_nobox_sampled, (long)size, memory_order_relaxed);
}

static void eden_site_free(const void *address, size_t usable) {
  if (usable < EDEN_SITE_BIG && !eden_site_sampled(address))
    return;
  const unsigned first = eden_site_slot(address);
  for (unsigned probe = 0; probe < 16; ++probe) {
    const unsigned at = (first + probe) % EDEN_SITE_BLOCKS;
    uintptr_t value = atomic_load_explicit(&eden_site_blocks[at].address, memory_order_acquire);
    if (value == 0)
      return;
    if (value != (uintptr_t)address)
      continue;
    const unsigned site = eden_site_blocks[at].site, big = eden_site_blocks[at].big;
    const long size = (long)eden_site_blocks[at].size;
    if (!atomic_compare_exchange_strong_explicit(&eden_site_blocks[at].address, &value, 1, memory_order_acq_rel,
                                                 memory_order_relaxed))
      return;
    if (big) {
      atomic_fetch_sub_explicit(&eden_site_table[site].exact_bytes, size, memory_order_relaxed);
      atomic_fetch_sub_explicit(&eden_site_table[site].exact_blocks, 1, memory_order_relaxed);
    } else {
      atomic_fetch_sub_explicit(&eden_site_table[site].sampled_bytes, size, memory_order_relaxed);
      atomic_fetch_sub_explicit(&eden_site_table[site].sampled_blocks, 1, memory_order_relaxed);
    }
    return;
  }
}

/* research/heap-memory. EDEN_HEAP_THREADARENAS: the thread records with more than one arena (name,
 * arenas, bytes live in them). EDEN_HEAP_PIN: the places whose live blocks sit in arenas under a
 * quarter full (what keeps them from going back). EDEN_HEAP_FLOW: the places that allocated the
 * most since the start (transient memory shows here and not in EDEN_HEAP_SITE). */
static void eden_site_print_top(const char *tag, int pin) {
  struct {
    long bytes;
    unsigned site;
  } top[12];
  unsigned count = 0;
  for (unsigned at = 0; at < EDEN_SITE_TABLE; ++at) {
    if (atomic_load_explicit(&eden_site_table[at].hash, memory_order_relaxed) == 0)
      continue;
    const long bytes = atomic_load_explicit(pin ? &eden_site_table[at].pin_bytes : &eden_site_table[at].flow_bytes,
                                            memory_order_relaxed);
    if (bytes <= 0)
      continue;
    unsigned place = count;
    if (count < 12)
      ++count;
    else if (bytes <= top[11].bytes)
      continue;
    else
      place = 11;
    while (place > 0 && top[place - 1].bytes < bytes) {
      top[place] = top[place - 1];
      --place;
    }
    top[place].bytes = bytes;
    top[place].site = at;
  }
  for (unsigned i = 0; i < count; ++i) {
    fprintf(stderr, pin ? "%s %ld KiB:" : "%s %ld MiB:", tag, pin ? top[i].bytes >> 10 : top[i].bytes >> 20);
    for (unsigned k = 0; k < EDEN_SITE_PCS; ++k) {
      const uintptr_t pc = eden_site_table[top[i].site].pcs[k];
      fprintf(stderr, " %lx", (unsigned long)(pc ? pc - 0x400000ul : 0));
    }
    fputc('\n', stderr);
  }
}

static void eden_heap_research_report(void) {
  for (unsigned i = 0; i < EDEN_HEAP_THREADS; ++i) {
    const struct eden_heap_thread *t = &eden_heap_threads[i];
    if (t->owned < 2)
      continue;
    long live = 0;
    for (unsigned k = 0; k < t->owned; ++k)
      if (t->own[k] != NULL)
        live += atomic_load_explicit(&eden_heap_slot_live[eden_heap_slot(t->own[k])], memory_order_relaxed);
    fprintf(stderr, "EDEN_HEAP_THREADARENAS record=%u name=%s arenas=%u live=%ldMiB\n", i, t->name[0] ? t->name : "-",
            t->owned, live >> 20);
  }
  for (unsigned at = 0; at < EDEN_SITE_TABLE; ++at)
    atomic_store_explicit(&eden_site_table[at].pin_bytes, 0, memory_order_relaxed);
  for (unsigned b = 0; b < EDEN_SITE_BLOCKS; ++b) {
    const uintptr_t address = atomic_load_explicit(&eden_site_blocks[b].address, memory_order_relaxed);
    if (address <= 1 || !eden_heap_in_range((const void *)address))
      continue;
    const uintptr_t slot = eden_heap_slot((const void *)address);
    if (atomic_load_explicit(&eden_heap_slots[slot], memory_order_relaxed) == NULL)
      continue; /* not in an arena */
    if (atomic_load_explicit(&eden_heap_slot_live[slot], memory_order_relaxed) >= (long)(EDEN_HEAP_ARENA_PAYLOAD / 4))
      continue;
    const unsigned site = eden_site_blocks[b].site;
    if (site < EDEN_SITE_TABLE)
      atomic_fetch_add_explicit(&eden_site_table[site].pin_bytes,
                                eden_site_blocks[b].big ? (long)eden_site_blocks[b].size
                                                        : (long)EDEN_SITE_RATE * (long)eden_site_blocks[b].size,
                                memory_order_relaxed);
  }
  eden_site_print_top("EDEN_HEAP_PIN", 1);
  eden_site_print_top("EDEN_HEAP_FLOW", 0);
}

/* The places that hold the most, to stderr.log: MiB alive, blocks alive, and the chain of calls
 * (offsets in the app's image, for tools/symbolize-crash.py or llvm-symbolizer). */
void eden_heap_sites_report(void) {
  struct {
    long bytes, blocks;
    unsigned site;
  } top[EDEN_SITE_TOP];
  unsigned count = 0;
  long total = 0;
  for (unsigned at = 0; at < EDEN_SITE_TABLE; ++at) {
    if (atomic_load_explicit(&eden_site_table[at].hash, memory_order_relaxed) == 0)
      continue;
    const long bytes =
        atomic_load_explicit(&eden_site_table[at].exact_bytes, memory_order_relaxed) +
        (long)EDEN_SITE_RATE * atomic_load_explicit(&eden_site_table[at].sampled_bytes, memory_order_relaxed);
    const long blocks =
        atomic_load_explicit(&eden_site_table[at].exact_blocks, memory_order_relaxed) +
        (long)EDEN_SITE_RATE * atomic_load_explicit(&eden_site_table[at].sampled_blocks, memory_order_relaxed);
    if (bytes <= 0)
      continue;
    total += bytes;
    unsigned place = count;
    if (count < EDEN_SITE_TOP)
      ++count;
    else if (bytes <= top[EDEN_SITE_TOP - 1].bytes)
      continue;
    else
      place = EDEN_SITE_TOP - 1;
    while (place > 0 && top[place - 1].bytes < bytes) {
      top[place] = top[place - 1];
      --place;
    }
    top[place].bytes = bytes;
    top[place].blocks = blocks;
    top[place].site = at;
  }
  fprintf(stderr, "EDEN_HEAP_SITES followed blocks hold %ld MiB; the largest places:\n", total >> 20);
  fprintf(stderr, "EDEN_HEAP_SITES_LOST no_group big=%ld MiB sampled=%ld MiB, no_entry big=%ld MiB sampled=%ld MiB (allocated, never counted)\n",
          atomic_load_explicit(&eden_site_lost_big, memory_order_relaxed) >> 20,
          ((long)EDEN_SITE_RATE * atomic_load_explicit(&eden_site_lost_sampled, memory_order_relaxed)) >> 20,
          atomic_load_explicit(&eden_site_nobox_big, memory_order_relaxed) >> 20,
          ((long)EDEN_SITE_RATE * atomic_load_explicit(&eden_site_nobox_sampled, memory_order_relaxed)) >> 20);
  for (unsigned i = 0; i < count; ++i) {
    const unsigned at = top[i].site;
    fprintf(stderr, "EDEN_HEAP_SITE %ld MiB in %ld blocks:", top[i].bytes >> 20, top[i].blocks);
    for (unsigned k = 0; k < EDEN_SITE_PCS; ++k)
      fprintf(stderr, " %lx", (unsigned long)(eden_site_table[at].pcs[k] ? eden_site_table[at].pcs[k] - 0x400000ul : 0));
    fputc('\n', stderr);
  }
  eden_heap_research_report();
}

static void *eden_heap_allocate(size_t count, size_t size, int zero) {
  const size_t bytes = count * size;
  if (bytes >= EDEN_HEAP_LARGE_REQUEST && eden_heap_grows) {
    /* Memory of its own (it arrives zeroed). With every entry taken, or no memory left to take,
     * the heap's spaces: a piece committed earlier may still have the room. */
    void *block = eden_heap_large_allocate(bytes);
    if (block != NULL)
      return block;
  }
  if (bytes < EDEN_HEAP_SMALL_REQUEST) {
    void *address = eden_heap_arena_allocate(count, size, zero);
    return address != NULL ? address : eden_heap_spill(count, size, zero);
  }
  return zero ? eden_heap_main(EDEN_HEAP_CALLOC, count, size) : eden_heap_main(EDEN_HEAP_MALLOC, bytes, 0);
}

void *__wrap_malloc(size_t size) {
  if (!ps5_heap_ready())
    return __real_malloc(size);
  void *cached = eden_tcache_take(size);
  void *block = cached != NULL ? cached : eden_heap_record(eden_heap_allocate(1, size, 0), size);
  eden_site_alloc(block, size);
  return block;
}

void *__wrap_calloc(size_t count, size_t size) {
  if (!ps5_heap_ready())
    return __real_calloc(count, size);
  if (size != 0 && count > (size_t)-1 / size) {
    eden_heap_failed((size_t)-1, EDEN_HEAP_WHY_OVERFLOW);
    return NULL;
  }
  void *cached = eden_tcache_take(count * size);
  if (cached != NULL) {
    eden_site_alloc(cached, count * size);
    return memset(cached, 0, count * size);
  }
  void *block = eden_heap_record(eden_heap_allocate(count, size, 1), count * size);
  eden_site_alloc(block, count * size);
  return block;
}

static void *eden_realloc_inner(void *address, size_t size) {
  if (address == NULL)
    return __wrap_malloc(size);
  const int in_range = eden_heap_in_range(address);
  const int large = in_range ? -1 : eden_heap_large_find(address);
  if (!in_range && large < 0)
    return __real_realloc(address, size);
  const size_t before = in_range ? sceLibcMspaceMallocUsableSize(address) : eden_heap_large[large].size;
  if (large >= 0) {
    if (size == 0) {
      eden_heap_account(-(long)before, -1);
      eden_heap_large_free(large);
      return NULL;
    }
    /* A large block keeps its memory while the new size still needs most of it. */
    if (size <= before && size >= before / 2)
      return address;
  } else if (size < EDEN_HEAP_LARGE_REQUEST || !eden_heap_grows) {
    void *owner = eden_heap_owner(address);
    const int in_arena = eden_heap_arena_owner(address) != NULL;
    if (in_arena) {
      eden_heap_arena_enter(address);
      eden_heap_slot_count(address, -1);
    }
    unsigned space = 0;
    if (!in_arena) {
      space = atomic_load_explicit(
          &eden_heap_piece_slot[((uintptr_t)address - (uintptr_t)ps5_heap_base) >> EDEN_HEAP_PIECE_SHIFT],
          memory_order_acquire);
      eden_heap_space_enter(space);
    }
    void *result = sceLibcMspaceRealloc(owner, address, size);
    if (!in_arena)
      eden_heap_space_leave(space);
    if (in_arena) {
      eden_heap_slot_count(result != NULL ? result : address, 1);
      eden_heap_arena_leave(address);
    }
    if (result) {
      eden_heap_account((long)sceLibcMspaceMallocUsableSize(result) - (long)before, 0);
      return result;
    }
    if (size == 0) {
      /* Preserve platform realloc(p,0) behavior; NULL does not tell us whether
       * p was freed. Mark the counters inconclusive instead of guessing. */
      atomic_fetch_add_explicit(&ps5_heap_ambiguous_zero_reallocs, 1, memory_order_relaxed);
      return NULL;
    }
  }
  /* The block cannot stay where it is (its arena or its piece of the heap is full, or it
   * crosses the size at which blocks get memory of their own): move it. */
  void *moved = eden_heap_allocate(1, size, 0);
  if (moved == NULL) {
    eden_heap_failed(size, atomic_load_explicit(&eden_heap_grow_why, memory_order_relaxed));
    return NULL;
  }
  memcpy(moved, address, before < size ? before : size);
  eden_heap_account((long)eden_heap_usable(moved) - (long)before, 0);
  if (large >= 0)
    eden_heap_large_free(large);
  else
    eden_heap_free_owned(address);
  return moved;
}

void *__wrap_realloc(void *address, size_t size) {
  if (address == NULL)
    return __wrap_malloc(size);
  if (ps5_heap_owns(address))
    eden_site_free(address, eden_heap_usable(address));
  void *result = eden_realloc_inner(address, size);
  eden_site_alloc(result, size);
  return result;
}

void __wrap_free(void *address) {
  if (eden_heap_in_range(address)) {
    const size_t usable = sceLibcMspaceMallocUsableSize(address);
    eden_site_free(address, usable);
    if (eden_tcache_keep(address, usable))
      return;
    eden_heap_account(-(long)usable, -1);
    eden_heap_release(address);
    return;
  }
  const int large = eden_heap_large_find(address);
  if (large >= 0) {
    eden_site_free(address, eden_heap_large[large].size);
    eden_heap_account(-(long)eden_heap_large[large].size, -1);
    eden_heap_large_free(large);
  } else
    __real_free(address);
}

int __wrap_posix_memalign(void **address, size_t alignment, size_t size) {
  if (!ps5_heap_ready())
    return __real_posix_memalign(address, alignment, size);
  /* An alignment no space accepts must not make the heap grow looking for one that does. */
  if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0)
    return EINVAL;
  int result = ENOMEM;
  if (size < EDEN_HEAP_SMALL_REQUEST && alignment <= 4096) {
    void *arena = eden_heap_thread_arena();
    if (arena != NULL) {
      /* Counted in the arena like any of its blocks (it was not: the arena's live count missed
       * these, and an arena given back while it held one would have taken it with it). */
      eden_heap_arena_enter(arena);
      if (!eden_heap_arena_retired(arena)) {
        result = sceLibcMspacePosixMemalign(arena, address, alignment, size);
        if (result == 0)
          eden_heap_slot_count(*address, 1);
      }
      eden_heap_arena_leave(arena);
    }
  }
  if (result != 0) {
    /* A large block's own memory starts on a page; the heap's spaces align anything. */
    void *block = NULL;
    if (alignment <= 4096 && size >= EDEN_HEAP_LARGE_REQUEST && eden_heap_grows)
      block = eden_heap_large_allocate(size);
    if (block == NULL)
      block = eden_heap_main(EDEN_HEAP_ALIGNED, alignment, size);
    if (block != NULL) {
      *address = block;
      result = 0;
    } else {
      result = ENOMEM;
    }
  }
  if (result == 0) {
    eden_heap_record(*address, size);
    eden_site_alloc(*address, size);
  } else
    eden_heap_failed(size, atomic_load_explicit(&eden_heap_grow_why, memory_order_relaxed));
  return result;
}

size_t __wrap_malloc_usable_size(const void *address) {
  return ps5_heap_owns(address) ? eden_heap_usable(address) : __real_malloc_usable_size(address);
}

/* ---- Scratch arenas: the driver's compiler memory kept apart from what outlives a build ----
 * RADV's shader compiler (NIR through ralloc, ACO through its monotonic buffers) allocates and frees
 * tens of GB in a session (EDEN_HEAP_FLOW: ralloc_size 23 GB by a racing game's load peak, 37 GB
 * by the end), on the same threads, in the same arenas, as the objects a build leaves behind (the
 * driver's shaders, their debug info, set layouts, prologs: EDEN_HEAP_PIN). One such object keeps
 * its arena from ever going back, so the arenas held what the compiler's peak needed for good: a
 * cold load left 2.3 GB held for under 1 GB in use, and every track of a racing game that
 * compiled new pipelines grew the heap again (+16 MiB every 20 s, never given back;
 * the author's measurements, the author's measurements finding 4).
 *
 * The compiler's allocations now come here (tools/patch-radv-scratch.py points ralloc and ACO's
 * buffers at these). Each thread gets a second record whose arenas, and cache of freed blocks, take
 * only scratch requests; ordinary requests never reuse a scratch arena or a scratch block. A scratch
 * arena is empty once the builds that used it are done, and eden_heap_trim gives it back.
 * EDEN_HEAP_SCRATCH=0 sends these requests to the ordinary arenas, as before. */
static unsigned eden_heap_scratch_setting = 2; /* 2: not read yet */
/* Bumped by every trim: a thread empties its scratch cache at its next scratch request after one
 * (blocks in a cache count as live in their arena, which would keep it from going back). */
/* eden_heap_scratch_generation: declared before eden_heap_trim, which bumps it. */
static atomic_uint eden_heap_scratch_records;

static void eden_spin_start(void);

static struct eden_heap_thread *eden_heap_scratch_enter(void) {
  if (eden_heap_scratch_setting == 2) {
    const char *value = getenv("EDEN_HEAP_SCRATCH");
    eden_heap_scratch_setting = value == NULL || value[0] != '0';
    eden_spin_start();
  }
  if (!eden_heap_scratch_setting || !ps5_heap_ready())
    return NULL;
  struct eden_heap_thread *self = eden_heap_ordinary();
  if (self == NULL || self->scratch_mode)
    return NULL;
  if (self->scratch == NULL) {
    struct eden_heap_thread *scratch = eden_heap_claim();
    if (scratch == NULL)
      return NULL;
    scratch->is_scratch = 1;
    /* The thread's name now, for the scratch reports (EDEN_HEAP_SCRATCH_THREAD): the record is
     * otherwise named only when it makes a second arena. The console's call writes up to 32
     * characters whatever the size passed (see eden_heap_arena_allocate). */
    extern int pthread_getname_np(pthread_t, char *, size_t);
    char full[64] = {0};
    (void)pthread_getname_np(pthread_self(), full, sizeof(full));
    full[sizeof(full) - 1] = 0;
    strncpy(scratch->name, full[0] ? full : "?", sizeof(scratch->name) - 1);
    scratch->name[sizeof(scratch->name) - 1] = 0;
    self->scratch = scratch;
    atomic_fetch_add_explicit(&eden_heap_scratch_records, 1, memory_order_relaxed);
  }
  self->scratch_mode = 1;
  const unsigned generation = atomic_load_explicit(&eden_heap_scratch_generation, memory_order_relaxed);
  if (self->scratch->scratch_generation != generation) {
    self->scratch->scratch_generation = generation;
    eden_heap_tcache_empty(self->scratch);
  }
  return self;
}

static void eden_heap_scratch_leave(struct eden_heap_thread *self) {
  if (self != NULL)
    self->scratch_mode = 0;
}

/* Which scratch blocks outlive their builds (EDEN_HEAP_SCRATCH_PIN=1, below): declared here, used by
 * the three entry points. */
static void eden_spin_alloc(const void *address, size_t size, const struct eden_heap_thread *self);
static void eden_spin_free(const void *address);
static struct eden_spin_block *_Atomic eden_spin_table;

void *eden_heap_scratch_malloc(size_t size) {
  struct eden_heap_thread *self = eden_heap_scratch_enter();
  void *block = __wrap_malloc(size);
  eden_heap_scratch_leave(self);
  if (atomic_load_explicit(&eden_spin_table, memory_order_relaxed) != NULL)
    eden_spin_alloc(block, size, self);
  return block;
}

void *eden_heap_scratch_realloc(void *address, size_t size) {
  struct eden_heap_thread *self = eden_heap_scratch_enter();
  const int followed = atomic_load_explicit(&eden_spin_table, memory_order_relaxed) != NULL;
  if (followed && address != NULL)
    eden_spin_free(address);
  void *block = __wrap_realloc(address, size);
  eden_heap_scratch_leave(self);
  if (followed)
    eden_spin_alloc(block != NULL ? block : (size != 0 ? address : NULL), size, self);
  return block;
}

void eden_heap_scratch_free(void *address) {
  struct eden_heap_thread *self = eden_heap_scratch_enter();
  if (address != NULL && atomic_load_explicit(&eden_spin_table, memory_order_relaxed) != NULL)
    eden_spin_free(address);
  __wrap_free(address);
  eden_heap_scratch_leave(self);
}

/* Scratch arenas now and the bytes their blocks hold (the heap report). */
unsigned eden_heap_scratch_arenas(size_t *live) {
  unsigned arenas = 0;
  long bytes = 0;
  const unsigned count = atomic_load_explicit(&eden_heap_arena_count, memory_order_relaxed);
  for (unsigned i = 0; i < count && i < EDEN_HEAP_MAX_ARENAS; ++i) {
    const void *arena = eden_heap_arena_list[i];
    if (arena == NULL)
      continue;
    const uintptr_t slot = eden_heap_slot(arena);
    if (!atomic_load_explicit(&eden_heap_slot_scratch[slot], memory_order_relaxed))
      continue;
    ++arenas;
    bytes += atomic_load_explicit(&eden_heap_slot_live[slot], memory_order_relaxed);
  }
  if (live != NULL)
    *live = bytes > 0 ? (size_t)bytes : 0;
  return arenas;
}


/* What keeps scratch arenas, for the heap report: arenas holding something but under a quarter full
 * (`pinned`), empty ones, and the bytes of freed scratch blocks kept in the threads' caches (they
 * count as live in their arenas). Cold runs kept 153-217 scratch arenas (306-434 MiB) for 1-3 MiB of
 * live blocks from the end of the load to the end of the run; warm runs 5-6 (bench-t-4p,
 * bench-t-1p, bench-t2-3p against bench-m0-4p, bench-g-4p). */
void eden_heap_scratch_detail(unsigned *pinned, unsigned *empty, size_t *cached) {
  unsigned under = 0, none = 0;
  const unsigned count = atomic_load_explicit(&eden_heap_arena_count, memory_order_relaxed);
  for (unsigned i = 0; i < count && i < EDEN_HEAP_MAX_ARENAS; ++i) {
    const void *arena = eden_heap_arena_list[i];
    if (arena == NULL)
      continue;
    const uintptr_t slot = eden_heap_slot(arena);
    if (!atomic_load_explicit(&eden_heap_slot_scratch[slot], memory_order_relaxed))
      continue;
    const long bytes = atomic_load_explicit(&eden_heap_slot_live[slot], memory_order_relaxed);
    none += bytes <= 0;
    under += bytes > 0 && bytes < (long)(EDEN_HEAP_ARENA_PAYLOAD / 4);
  }
  size_t kept = 0;
  for (unsigned i = 0; i < EDEN_HEAP_THREADS; ++i) {
    if (!eden_heap_threads[i].is_scratch)
      continue;
    for (unsigned bin = 1; bin < EDEN_TCACHE_BINS; ++bin)
      kept += (size_t)eden_heap_threads[i].counts[bin] * bin * 16u;
  }
  if (pinned != NULL)
    *pinned = under;
  if (empty != NULL)
    *empty = none;
  if (cached != NULL)
    *cached = kept;
}

/* ---- A compile thread that goes idle gives its scratch cache back ----
 * A scratch record keeps freed blocks of the arena it allocates from for its next requests, and a
 * cached block counts as live: the arena cannot go back while the thread waits. The cache was emptied
 * only at the thread's next scratch request after a trim, or when the thread ended, and the compile
 * threads (vk-shahead, vk-shaspare, vk-psoasync, vk-psopt) wait without end once a load is built. The
 * blocks also stayed when the record moved to another arena (a full one): a cache could keep several.
 * The threads now call this before they wait for work: their scratch blocks go back to their arenas
 * (some hundred frees, against a build of milliseconds), and the next trim can give the arenas back.
 * The ordinary cache stays: it holds the thread's own long-lived kinds of blocks.
 * EDEN_HEAP_SCRATCH_IDLE=0: kept as before. */
void eden_heap_thread_idle(void) {
  static int setting = -1;
  if (setting < 0) {
    const char *value = getenv("EDEN_HEAP_SCRATCH_IDLE");
    setting = value == NULL || value[0] != '0';
  }
  if (!setting || atomic_load_explicit(&ps5_heap_state, memory_order_acquire) != 2 || !eden_heap_arena_key_valid)
    return;
  struct eden_heap_thread *self = pthread_getspecific(eden_heap_arena_key);
  if (self == NULL || self->scratch == NULL || self->scratch_mode)
    return;
  eden_heap_tcache_empty(self->scratch);
  eden_heap_flush(self->scratch);
}

/* ---- Which scratch blocks keep scratch arenas (EDEN_HEAP_SCRATCH_PIN=1, a measurement) ----
 * EDEN_HEAP_PIN cannot say: its places are keyed by their first three return addresses, and every
 * ralloc block has the same three (the allocator's own frames), so the compiler's 37 GB and the
 * blocks that outlive a build were one place. Here one scratch block in EDEN_SPIN_RATE (by address)
 * is followed from its allocation to its free with the whole chain of return addresses found on the
 * stack (up to EDEN_SPIN_PCS, stale words included), and the report groups the followed blocks
 * that sit in pinned scratch arenas (holding something, under a quarter full) by their whole chain.
 * The table (8 MiB) is memory of its own, taken at the first scratch request only with the switch
 * on. Written to stderr.log with each heap report (every 20 s and after trims) and after an
 * eden_memory_recover of 100 ms or more (at most every 5 s). Offsets are in the app's image, as
 * EDEN_HEAP_SITE's (tools/symbolize-crash.py, llvm-symbolizer). */
#define EDEN_SPIN_BLOCKS 65536u
#define EDEN_SPIN_PCS 14u
#define EDEN_SPIN_RATE 32u
#define EDEN_SPIN_GROUPS 128u
#define EDEN_SPIN_TOP 16u
struct eden_spin_block {
  _Atomic uintptr_t address; /* 0 free, 1 given back, 2 being filled in */
  unsigned size;
  unsigned short record; /* the scratch record that allocated it */
  uintptr_t pcs[EDEN_SPIN_PCS];
};
struct eden_spin_group {
  uintptr_t hash;
  uintptr_t pcs[EDEN_SPIN_PCS];
  unsigned long bytes, blocks;
  unsigned arenas;
  unsigned short record;
  unsigned char seen[(EDEN_HEAP_SLOTS + 7u) / 8u]; /* the arenas its blocks are in */
};
static struct eden_spin_group *eden_spin_groups; /* after the table, in the same memory */
static atomic_long eden_spin_lost; /* followed blocks the table had no entry for */
static atomic_flag eden_spin_reporting = ATOMIC_FLAG_INIT;

static void eden_spin_start(void) {
  static atomic_int started;
  int expected = 0;
  if (!atomic_compare_exchange_strong_explicit(&started, &expected, 1, memory_order_acq_rel, memory_order_relaxed))
    return;
  const char *value = getenv("EDEN_HEAP_SCRATCH_PIN");
  if (value == NULL || value[0] != '1')
    return;
  const size_t bytes = (size_t)EDEN_SPIN_BLOCKS * sizeof(struct eden_spin_block) +
                       (size_t)EDEN_SPIN_GROUPS * sizeof(struct eden_spin_group);
  /* Zeroed memory outside the heap's range: its own requests never come here. */
  void *memory = eden_heap_pages((bytes + 0xFFFFFu) & ~(size_t)0xFFFFFu);
  if (memory == NULL) {
    fprintf(stderr, "EDEN_HEAP_SCRATCH_PIN off: no memory for its table\n");
    return;
  }
  eden_spin_groups = (struct eden_spin_group *)((char *)memory + (size_t)EDEN_SPIN_BLOCKS * sizeof(struct eden_spin_block));
  atomic_store_explicit(&eden_spin_table, (struct eden_spin_block *)memory, memory_order_release);
  fprintf(stderr, "EDEN_HEAP_SCRATCH_PIN on: one scratch block in %u followed\n", EDEN_SPIN_RATE);
}

static int eden_spin_sampled(const void *address) {
  return ((((uintptr_t)address >> 4) * 0x9E3779B97F4A7C15ull) >> 59) == 0;
}

static __attribute__((noinline)) void eden_spin_collect(uintptr_t pcs[EDEN_SPIN_PCS]) {
  /* As eden_site_collect: return addresses in the app's code, within the page that holds the frame. */
  const uintptr_t low = (uintptr_t)__eden_text_start + 8, high = (uintptr_t)__eden_text_end;
  const uintptr_t *stack = (const uintptr_t *)__builtin_frame_address(0);
  uintptr_t local[EDEN_SPIN_PCS] = {0};
  unsigned found = 0;
  const uintptr_t page_end = (((uintptr_t)stack | 0x3FFFu) + 1);
  const unsigned room = (unsigned)((page_end - (uintptr_t)stack) / sizeof(uintptr_t));
  for (unsigned i = 0; i < 384 && i < room && found < EDEN_SPIN_PCS; ++i) {
    const uintptr_t value = stack[i];
    if (value < low || value >= high || (found != 0 && local[found - 1] == value))
      continue;
    local[found++] = value;
  }
  for (unsigned i = 0; i < EDEN_SPIN_PCS; ++i)
    pcs[i] = local[i];
}

static void eden_spin_alloc(const void *address, size_t size, const struct eden_heap_thread *self) {
  struct eden_spin_block *table = atomic_load_explicit(&eden_spin_table, memory_order_acquire);
  if (table == NULL || address == NULL || !eden_spin_sampled(address))
    return;
  uintptr_t pcs[EDEN_SPIN_PCS];
  eden_spin_collect(pcs);
  const unsigned first = eden_site_slot(address) % EDEN_SPIN_BLOCKS;
  for (unsigned probe = 0; probe < 32; ++probe) {
    struct eden_spin_block *entry = &table[(first + probe) % EDEN_SPIN_BLOCKS];
    uintptr_t value = atomic_load_explicit(&entry->address, memory_order_relaxed);
    if (value > 1)
      continue;
    if (!atomic_compare_exchange_strong_explicit(&entry->address, &value, 2, memory_order_acq_rel,
                                                 memory_order_relaxed))
      continue;
    /* Held at 2 while it is filled in: the report, frees and other allocations skip it. */
    entry->size = size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (unsigned)size;
    entry->record = self != NULL && self->scratch != NULL ? (unsigned short)(self->scratch - eden_heap_threads) : 0xFFFFu;
    for (unsigned i = 0; i < EDEN_SPIN_PCS; ++i)
      entry->pcs[i] = pcs[i];
    atomic_store_explicit(&entry->address, (uintptr_t)address, memory_order_release);
    return;
  }
  atomic_fetch_add_explicit(&eden_spin_lost, 1, memory_order_relaxed);
}

static void eden_spin_free(const void *address) {
  struct eden_spin_block *table = atomic_load_explicit(&eden_spin_table, memory_order_acquire);
  if (table == NULL || !eden_spin_sampled(address))
    return;
  const unsigned first = eden_site_slot(address) % EDEN_SPIN_BLOCKS;
  for (unsigned probe = 0; probe < 32; ++probe) {
    struct eden_spin_block *entry = &table[(first + probe) % EDEN_SPIN_BLOCKS];
    uintptr_t value = atomic_load_explicit(&entry->address, memory_order_acquire);
    if (value == 0)
      return;
    if (value != (uintptr_t)address)
      continue;
    atomic_compare_exchange_strong_explicit(&entry->address, &value, 1, memory_order_acq_rel, memory_order_relaxed);
    return;
  }
}

/* The scratch record's thread name, or "-". */
static const char *eden_spin_name(unsigned record) {
  return record < EDEN_HEAP_THREADS && eden_heap_threads[record].name[0] ? eden_heap_threads[record].name : "-";
}

void eden_heap_scratch_pin_report(const char *why) {
  struct eden_spin_block *table = atomic_load_explicit(&eden_spin_table, memory_order_acquire);
  if (table == NULL || atomic_flag_test_and_set_explicit(&eden_spin_reporting, memory_order_acquire))
    return;
  /* Not more than every 5 s from the recoveries (the heap report's own calls are every 20 s). */
  static atomic_ullong last_ns;
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  const unsigned long long ns = (unsigned long long)now.tv_sec * 1000000000ull + (unsigned long long)now.tv_nsec;
  if (why != NULL && ns - atomic_load_explicit(&last_ns, memory_order_relaxed) < 5000000000ull) {
    atomic_flag_clear_explicit(&eden_spin_reporting, memory_order_release);
    return;
  }
  atomic_store_explicit(&last_ns, ns, memory_order_relaxed);
  /* The pinned scratch arenas: their slots marked. */
  static unsigned char pinned[(EDEN_HEAP_SLOTS + 7u) / 8u], covered[(EDEN_HEAP_SLOTS + 7u) / 8u];
  memset(pinned, 0, sizeof(pinned));
  memset(covered, 0, sizeof(covered));
  unsigned scratch = 0, pinned_count = 0, covered_count = 0;
  long pinned_live = 0;
  const unsigned count = atomic_load_explicit(&eden_heap_arena_count, memory_order_relaxed);
  for (unsigned i = 0; i < count && i < EDEN_HEAP_MAX_ARENAS; ++i) {
    const void *arena = eden_heap_arena_list[i];
    if (arena == NULL)
      continue;
    const uintptr_t slot = eden_heap_slot(arena);
    if (!atomic_load_explicit(&eden_heap_slot_scratch[slot], memory_order_relaxed))
      continue;
    ++scratch;
    const long bytes = atomic_load_explicit(&eden_heap_slot_live[slot], memory_order_relaxed);
    if (bytes > 0 && bytes < (long)(EDEN_HEAP_ARENA_PAYLOAD / 4)) {
      pinned[slot >> 3] |= (unsigned char)(1u << (slot & 7u));
      ++pinned_count;
      pinned_live += bytes;
    }
  }
  /* The followed blocks in them, grouped by their whole chain. */
  memset(eden_spin_groups, 0, (size_t)EDEN_SPIN_GROUPS * sizeof(struct eden_spin_group));
  unsigned groups = 0;
  unsigned long other_bytes = 0, other_blocks = 0, followed = 0;
  for (unsigned b = 0; b < EDEN_SPIN_BLOCKS; ++b) {
    const uintptr_t address = atomic_load_explicit(&table[b].address, memory_order_acquire);
    if (address <= 2)
      continue;
    ++followed;
    if (!eden_heap_in_range((const void *)address) ||
        eden_heap_arena_owner((const void *)address) == NULL)
      continue;
    const uintptr_t slot = eden_heap_slot((const void *)address);
    if (!(pinned[slot >> 3] & (1u << (slot & 7u))))
      continue;
    if (!(covered[slot >> 3] & (1u << (slot & 7u)))) {
      covered[slot >> 3] |= (unsigned char)(1u << (slot & 7u));
      ++covered_count;
    }
    uintptr_t hash = 0xCBF29CE484222325ull;
    for (unsigned i = 0; i < EDEN_SPIN_PCS; ++i)
      hash = (hash ^ table[b].pcs[i]) * 0x100000001B3ull;
    unsigned g = 0;
    while (g < groups && eden_spin_groups[g].hash != hash)
      ++g;
    if (g == groups) {
      if (groups == EDEN_SPIN_GROUPS) {
        other_bytes += table[b].size;
        ++other_blocks;
        continue;
      }
      ++groups;
      eden_spin_groups[g].hash = hash;
      for (unsigned i = 0; i < EDEN_SPIN_PCS; ++i)
        eden_spin_groups[g].pcs[i] = table[b].pcs[i];
      eden_spin_groups[g].record = table[b].record;
    }
    struct eden_spin_group *group = &eden_spin_groups[g];
    group->bytes += table[b].size;
    group->blocks++;
    if (!(group->seen[slot >> 3] & (1u << (slot & 7u)))) {
      group->seen[slot >> 3] |= (unsigned char)(1u << (slot & 7u));
      group->arenas++;
    }
  }
  size_t cached = 0;
  unsigned empty = 0, under = 0;
  eden_heap_scratch_detail(&under, &empty, &cached);
  fprintf(stderr,
          "EDEN_HEAP_SCRATCH_PINNED (%s) scratch_arenas=%u pinned=%u (live %ld KiB) empty=%u cached_in_threads=%zu KiB;"
          " followed blocks in pinned arenas: %u arenas of %u, 1 in %u blocks followed (%lu now, %ld found no entry)\n",
          why != NULL ? why : "heap report", scratch, pinned_count, pinned_live >> 10, empty, cached >> 10,
          covered_count, pinned_count, EDEN_SPIN_RATE, followed,
          atomic_load_explicit(&eden_spin_lost, memory_order_relaxed));
  /* The scratch records holding arenas: their names, arenas and live bytes. */
  for (unsigned i = 0; i < EDEN_HEAP_THREADS; ++i) {
    const struct eden_heap_thread *t = &eden_heap_threads[i];
    if (!t->is_scratch || t->owned == 0)
      continue;
    long live = 0;
    unsigned held = 0;
    for (unsigned k = 0; k < t->owned; ++k)
      if (t->own[k] != NULL && !eden_heap_arena_retired(t->own[k])) {
        live += atomic_load_explicit(&eden_heap_slot_live[eden_heap_slot(t->own[k])], memory_order_relaxed);
        ++held;
      }
    size_t kept = 0;
    for (unsigned bin = 1; bin < EDEN_TCACHE_BINS; ++bin)
      kept += (size_t)t->counts[bin] * bin * 16u;
    fprintf(stderr, "EDEN_HEAP_SCRATCH_THREAD record=%u name=%s arenas=%u live=%ld KiB cached=%zu KiB\n", i,
            eden_spin_name(i), held, live >> 10, kept >> 10);
  }
  /* The largest groups (bytes scaled by the rate). */
  for (unsigned shown = 0; shown < EDEN_SPIN_TOP && shown < groups; ++shown) {
    unsigned best = groups;
    for (unsigned g = 0; g < groups; ++g)
      if (eden_spin_groups[g].blocks != 0 && (best == groups || eden_spin_groups[g].bytes > eden_spin_groups[best].bytes))
        best = g;
    if (best == groups)
      break;
    struct eden_spin_group *group = &eden_spin_groups[best];
    fprintf(stderr, "EDEN_HEAP_SCRATCH_PIN ~%lu KiB in ~%lu blocks over %u arenas (first: %s):",
            (group->bytes * EDEN_SPIN_RATE) >> 10, group->blocks * EDEN_SPIN_RATE, group->arenas,
            eden_spin_name(group->record));
    for (unsigned k = 0; k < EDEN_SPIN_PCS; ++k)
      fprintf(stderr, " %lx", (unsigned long)(group->pcs[k] ? group->pcs[k] - 0x400000ul : 0));
    fputc('\n', stderr);
    group->blocks = 0; /* shown */
  }
  if (other_blocks != 0)
    fprintf(stderr, "EDEN_HEAP_SCRATCH_PIN ~%lu KiB in ~%lu blocks of other chains (more than %u)\n",
            (other_bytes * EDEN_SPIN_RATE) >> 10, other_blocks * EDEN_SPIN_RATE, EDEN_SPIN_GROUPS);
  atomic_flag_clear_explicit(&eden_spin_reporting, memory_order_release);
}
