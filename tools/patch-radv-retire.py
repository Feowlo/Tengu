#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A freed buffer keeps its memory until the GPU has run what was submitted before.

A buffer or sparse range was unmapped and its direct memory released the moment it was
destroyed. The GPU runs submissions behind the CPU, so a read it had still to make of that memory
hits an unmapped page: the GPU faults and the process is ended with no signal and no crash report.
an adventure game died that way two seconds after its opening movie, when the first scene's loading
freed the movie's buffers, in every run.

Upstream PS5_Mesa f5610fe270 (Mihawk) holds the freed memory until the submissions made before the
free have run. This is that change, adapted to EglantinePS5's memory trim (patch-radv-trim.py):
trim keeps a table of pointers to each buffer's struct radv_ps5_memory, so the whole buffer object
is held rather than a copy of its memory struct, and its address stays the one trim knows until
radv_ps5_memory_free untracks it. An allocation that fails waits for the GPU to finish with held
memory and tries again before reporting out of memory. Applied after patch-radv-trim.py. Patches
the build export, never the Mesa checkout.

Held for a time too when asked (RADV_PS5_RETIRE_HOLD_MS, default 0: as before). Three a racing game soak runs
(soak7, soak8, soakheap1) ended the same silent way, 60-90 s after the queue began to report
submissions done before the GPU had finished them: the renderer's screenshot readback still read
its own mark right after scheduler.Finish() while the picture it then copied out was whole (the
copy landed a moment later), and the direct renderer's GPU timestamps, read when a submission's
fence is done, were missing for about half the submissions of its main queue (GPU busy 7.3 ms a
frame read as 3-5 ms in a race at full speed: its queue 1 under 5 ms in a race in no other 10 s
of six runs). Each time it began in the 10 s in which a 16 MiB mapped scratch block was freed
(13 such frees in the three runs, in under 1 % of their 10 s windows), and the process went at
the next course load. With "done" early, the check above gives a buffer's memory back while the
GPU still runs the submission that reads it: the page fault the hold was made against. So a
buffer now also keeps its memory for a set time after it was freed, which no report of the queue
shortens. What made the queue report early was its poll's read order (tools/patch-radv-queue-poll.py, the
fix); the hold stays for a comparison, off by default (a refused allocation would wait up to it
with the pool full). For the runs after the fix:

- every buffer of 1 MiB or more says on stderr when its memory goes: its size, whether the CPU
  mapped it, the submission it waited for, what the queue had run when it was freed and when it
  went, and how long it was held ("radv/ps5: retired ..."). With the direct renderer's line of the
  first timestamps missing at a done fence (vka_exec.c gpu_slot_done) this tells whether the
  early reports begin at a buffer's free;
- the queue saying it ran a submission newer than the last one submitted is said once
  ("radv/ps5: the queue reports ..."; the alive record's note 6);
- the alive record's note 6 (headless/performance.cpp, eden_alive_note; shared with the display
  buffers' check, which writes it only when a buffer changes) names the last memory unmapped: a
  process that ends within milliseconds of it ended on that unmap.

The queue is looked at once per freed buffer (twice before, once of them outside the lock) and by
the app's keeper thread only for a buffer whose time is up (radv_ps5_eden_retired_release, every
100 ms from src/guest_memory_service.inc ReserveKeeper: without it a held buffer would wait for
the next buffer freed or the next allocation refused).
"""
from pathlib import Path
import hashlib
import sys

root = Path(__file__).resolve().parents[1]
fingerprint = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
if sys.argv[1:2] == ['--check']:
    stamp = Path(sys.argv[2])
    raise SystemExit(0 if stamp.is_file() and stamp.read_text().strip() == fingerprint else 1)
if sys.argv[1:2] == ['--digest']:
    print(fingerprint)
    raise SystemExit(0)
source = (Path(sys.argv[1]) if len(sys.argv) > 1 else
          root.parent / 'mihawk-vulkan-review/.deps/work/radv-src')
MARK = 'EglantinePS5 retire'

RETIRE = r'''

/* ''' + MARK + r''' (tools/patch-radv-retire.py, from upstream f5610fe270): a buffer freed
 * while the GPU may still run submissions made before the free is held, whole, until they have
 * run, as the amdgpu kernel keeps a freed buffer's pages until its fences signal. Unmapped at
 * once, a read the GPU had still to make faults it and the title is ended. The buffer object
 * itself is held so that its memory struct keeps the address the memory trim tracks.
 *
 * It is held for RADV_PS5_RETIRE_HOLD_MS (default 0: not) after the free as well, whatever the queue
 * says: a racing game's soak runs ended 60-90 s after the queue began to report submissions
 * done before the GPU had finished them (this script's header), and a buffer unmapped on such a
 * report is unmapped under the GPU. */
extern void eden_alive_note(int place, const char *what, unsigned long long a, unsigned long long b)
   __attribute__((weak));

struct radv_ps5_retired {
   struct radv_ps5_bo *bo;
   uint64_t seq;
   /* What the queue had run when the buffer was freed, and when that was (for the hold). */
   uint64_t completed;
   int64_t freed_ns;
};
/* What one pass over the held buffers found. */
struct radv_ps5_retired_look {
   /* The newest submission a buffer still waits for (0: none). */
   uint64_t newest;
   /* When the first buffer the GPU is done with has been held long enough (0: none). */
   int64_t due_ns;
   /* Buffers given back, and their bytes of the pool. */
   uint32_t released;
   uint64_t bytes;
   /* A buffer's time is up and it waits for a submission, as far as the last look at the queue. */
   bool overdue;
};
static simple_mtx_t radv_ps5_retired_lock = SIMPLE_MTX_INITIALIZER;
static struct util_dynarray radv_ps5_retired;
/* Under the lock: the queue the buffers wait for, and what it had run at the last look. */
static struct radv_ps5_queue *radv_ps5_retired_queue;
static uint64_t radv_ps5_retired_completed;
/* Buffers held (read without the lock by radv_ps5_eden_retired_release). */
static uint32_t radv_ps5_retired_count;

static int64_t
radv_ps5_retire_hold_ns(void)
{
   static int64_t value = -1;
   if (value < 0) {
      const char *text = getenv("RADV_PS5_RETIRE_HOLD_MS");
      const unsigned long ms = text ? strtoul(text, NULL, 10) : 0ul;
      value = (int64_t)MIN2(ms, 10000ul) * 1000000;
      fprintf(stderr, "radv/ps5: a freed buffer keeps its memory until the GPU ran what was submitted before and "
              "for %" PRId64 " ms (RADV_PS5_RETIRE_HOLD_MS)\n", value / 1000000);
   }
   return value;
}

static void
radv_ps5_bo_release(struct radv_ps5_bo *bo)
{
   /* The alive record's note 6: the last memory of 1 MiB or more unmapped (at most one a
    * millisecond: the note is a write to a file; smaller frees are many). The process ended within
    * milliseconds of it: it ended on this unmap. */
   if (eden_alive_note && bo->memory.bytes >= (UINT64_C(1) << 20)) {
      static int64_t noted_ns;
      const int64_t now = os_time_get_nano();
      if (now - noted_ns >= 1000000) {
         noted_ns = now;
         eden_alive_note(6, bo->sparse ? "driver_unmap_sparse bytes address" : "driver_unmap bytes address",
                         bo->memory.bytes, (uintptr_t)bo->memory.cpu);
      }
   }
   if (bo->sparse)
      radv_ps5_vrange_release(&bo->memory);
   else
      radv_ps5_memory_free(&bo->memory);
   free(bo);
}

/* Gives back the buffers the GPU has finished with that have been held long enough (the lock is
 * held). `queue`: it is asked what it has run; NULL: what it had run at the last look stands. */
static struct radv_ps5_retired_look
radv_ps5_retired_sweep(struct radv_ps5_queue *queue)
{
   struct radv_ps5_retired_look look = {0};
   if (queue) {
      const uint64_t completed = radv_ps5_queue_poll(queue);
      const uint64_t submitted = p_atomic_read(&queue->submitted_seq);
      /* (read after: a submission made meanwhile only raises it) */
      if (completed > submitted) {
         static uint32_t told;
         if (told++ < 8) {
            fprintf(stderr, "radv/ps5: the queue reports submission %" PRIu64 " run, the last one submitted is %" PRIu64 "\n",
                    completed, submitted);
            if (eden_alive_note)
               eden_alive_note(6, "driver_done_ahead completed submitted", completed, submitted);
         }
      }
      radv_ps5_retired_queue = queue;
      radv_ps5_retired_completed = completed;
   }
   const uint64_t completed = radv_ps5_retired_completed;
   const int64_t hold = radv_ps5_retire_hold_ns();
   const int64_t now = os_time_get_nano();
   unsigned kept = 0;
   util_dynarray_foreach (&radv_ps5_retired, struct radv_ps5_retired, entry) {
      const bool held_enough = now - entry->freed_ns >= hold;
      if (entry->seq <= completed && held_enough) {
         struct radv_ps5_bo *const bo = entry->bo;
         if (!bo->sparse)
            look.bytes += bo->memory.bytes;
         /* Said for 1 MiB and more, at most 32 in 10 s (the soak runs freed such a buffer in one
          * 10 s of ten): with the time the early reports began, whether they began at a buffer's
          * free (this script's header). */
         static int64_t said_since_ns;
         static uint32_t said;
         if (now - said_since_ns >= INT64_C(10000000000)) {
            said_since_ns = now;
            said = 0;
         }
         if (bo->memory.bytes >= (UINT64_C(1) << 20) && said++ < 32)
            fprintf(stderr, "radv/ps5: retired %p %" PRIu64 " MiB%s%s gone after %" PRId64 " ms: waited for submission %" PRIu64
                    ", the queue had run %" PRIu64 " when it was freed and %" PRIu64 " now\n", (void *)bo->memory.cpu,
                    bo->memory.bytes >> 20, bo->sparse ? " sparse" : "", !bo->sparse && bo->memory.cpu_view ? " mapped" : "",
                    (now - entry->freed_ns) / 1000000, entry->seq, entry->completed, completed);
         radv_ps5_bo_release(bo);
         look.released++;
         continue;
      }
      if (entry->seq > completed) {
         look.newest = MAX2(look.newest, entry->seq);
         look.overdue |= held_enough;
      } else if (!look.due_ns || entry->freed_ns + hold < look.due_ns) {
         look.due_ns = entry->freed_ns + hold;
      }
      *util_dynarray_element(&radv_ps5_retired, struct radv_ps5_retired, kept++) = *entry;
   }
   radv_ps5_retired.size = kept * sizeof(struct radv_ps5_retired);
   p_atomic_set(&radv_ps5_retired_count, kept);
   return look;
}

static void
radv_ps5_bo_retire(struct radv_ps5_queue *queue, struct radv_ps5_bo *bo)
{
   if (!queue) {
      radv_ps5_bo_release(bo);
      return;
   }
   simple_mtx_lock(&radv_ps5_retired_lock);
   /* The last submission first, then the look at the queue (in the sweep), as before: a
    * submission made between the two is waited for too, never one fewer. */
   const uint64_t seq = p_atomic_read(&queue->submitted_seq);
   radv_ps5_retired_sweep(queue);
   const struct radv_ps5_retired entry = {
      .bo = bo, .seq = seq, .completed = radv_ps5_retired_completed, .freed_ns = os_time_get_nano()};
   util_dynarray_append(&radv_ps5_retired, entry);
   p_atomic_set(&radv_ps5_retired_count, (uint32_t)(radv_ps5_retired.size / sizeof(struct radv_ps5_retired)));
   /* (RADV_PS5_RETIRE_HOLD_MS=0: given back at once when the GPU is done with it, as before) */
   if (radv_ps5_retire_hold_ns() == 0)
      radv_ps5_retired_sweep(NULL);
   simple_mtx_unlock(&radv_ps5_retired_lock);
}

/* After an allocation failed: waits for the GPU to finish with the memory held for it, and for
 * the first such buffer's hold (at most RADV_PS5_RETIRE_HOLD_MS), and gives it back; false if
 * nothing was held or nothing could be given back. */
static bool
radv_ps5_retired_wait(struct radv_ps5_queue *queue)
{
   if (!queue)
      return false;
   /* Three looks: one finds a buffer waiting for a submission, the next its hold, the last gives. */
   for (unsigned pass = 0; pass < 3; ++pass) {
      simple_mtx_lock(&radv_ps5_retired_lock);
      const struct radv_ps5_retired_look look = radv_ps5_retired_sweep(queue);
      simple_mtx_unlock(&radv_ps5_retired_lock);
      if (look.released)
         return true;
      if (look.due_ns) {
         const int64_t wait_ns = look.due_ns - os_time_get_nano();
         if (wait_ns > 0)
            os_time_sleep(wait_ns / 1000 + 1);
      } else if (!look.newest || !radv_ps5_queue_wait_seq(queue, look.newest, OS_TIMEOUT_INFINITE)) {
         return false;
      }
   }
   return false;
}

/* For the app (src/guest_memory_service.inc, its keeper thread, every 100 ms; never from inside
 * the driver or the heap: it frees and may look at the queue): the held buffers whose time is up
 * go back to the pool; returns their bytes. The queue is asked only when a buffer whose time is
 * up still waits for a submission as far as the last look knew. */
uint64_t radv_ps5_eden_retired_release(void);
uint64_t
radv_ps5_eden_retired_release(void)
{
   if (!p_atomic_read(&radv_ps5_retired_count))
      return 0;
   simple_mtx_lock(&radv_ps5_retired_lock);
   struct radv_ps5_retired_look look = radv_ps5_retired_sweep(NULL);
   uint64_t bytes = look.bytes;
   if (look.overdue && radv_ps5_retired_queue) {
      look = radv_ps5_retired_sweep(radv_ps5_retired_queue);
      bytes += look.bytes;
   }
   simple_mtx_unlock(&radv_ps5_retired_lock);
   return bytes;
}'''

edits = {
    'src/amd/vulkan/winsys/ps5/radv_ps5_bo.c': [
        ('#include "util/u_atomic.h"\n',
         '#include "util/u_atomic.h"\n#include "util/simple_mtx.h"\n#include "util/u_dynarray.h"\n'
         '#include "util/os_time.h"\n#include <inttypes.h>\n#include <stdio.h>\n#include <stdlib.h>\n'),
        ('uint64_t radv_ps5_allocated_bytes;\n',
         'uint64_t radv_ps5_allocated_bytes;\n' + RETIRE + '\n'),
        ('''      if (!radv_ps5_vrange_reserve(size, flags & RADEON_FLAG_32BIT,
                                   (flags & RADEON_FLAG_REPLAYABLE) || replay_address, replay_address,
                                   &bo->memory)) {
''', '''      bool reserved;
      do {
         reserved = radv_ps5_vrange_reserve(size, flags & RADEON_FLAG_32BIT,
                                            (flags & RADEON_FLAG_REPLAYABLE) || replay_address, replay_address,
                                            &bo->memory);
      } while (!reserved && radv_ps5_retired_wait(ws->queue));
      if (!reserved) {
'''),
        ('''   if (replayable ? !radv_ps5_memory_alloc_replayable(size, alignment, window32, replay_address, &bo->memory)
                  : !radv_ps5_memory_alloc(size, alignment, window32, &bo->memory)) {
''', '''   bool allocated;
   do {
      allocated = replayable ? radv_ps5_memory_alloc_replayable(size, alignment, window32, replay_address, &bo->memory)
                             : radv_ps5_memory_alloc(size, alignment, window32, &bo->memory);
   } while (!allocated && radv_ps5_retired_wait(ws->queue));
   if (!allocated) {
'''),
        ('''   if (bo->sparse) {
      radv_ps5_vrange_release(&bo->memory);
      free(bo);
      return;
   }
''', '''   if (bo->sparse) {
      radv_ps5_bo_retire(ws->queue, bo);
      return;
   }
'''),
        ('''      radv_ps5_memory_unmap_at(bo->placed, bo->memory.bytes, false);
   radv_ps5_memory_free(&bo->memory);
   free(bo);
}
''', '''      radv_ps5_memory_unmap_at(bo->placed, bo->memory.bytes, false);
   radv_ps5_bo_retire(ws->queue, bo);
}
'''),
    ],
}

changed = False
for relative, replacements in edits.items():
    path = source / relative
    text = path.read_text()
    if MARK in text:
        continue
    for old, new in replacements:
        if old not in text and new in text:
            continue
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x): {old.strip().splitlines()[0]!r}')
        text = text.replace(old, new)
    path.write_text(text)
    changed = True
if changed:
    receipt = root.parent / 'mihawk-vulkan-review/.deps/native/radv-release/PROVENANCE.txt'
    if source.resolve() == (root.parent / 'mihawk-vulkan-review/.deps/work/radv-src').resolve() and receipt.exists():
        receipt.replace(receipt.with_suffix('.base.txt'))
print('RADV retire: a freed buffer keeps its memory until the GPU has run earlier submissions, and for a set time')
