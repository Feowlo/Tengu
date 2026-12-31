#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A command stream gives its oversized buffer back once it no longer needs it, and is counted.

The PS5 winsys keeps a command buffer's words in CPU memory: chunks that start at 80 KiB and double
up to 1 MiB as a recording grows. A reset freed the finished chunks and kept the current one, the
last and largest, for good. The direct renderer holds about 1,700 command buffers (8 submission
slots of up to 97 parts, 3 translation workers with 32 a slot, 128 upload batches), and each kept
the buffer of the largest recording it ever saw: in a 1.5 h a racing game session the heap held
by radv_ps5_cs_grow went from 21 to about 100 MiB and was still rising (soakheap2), towards 1 MiB a
command buffer.

Two rules, both in the winsys (radv_ps5_cs.c):

- At a reset, a stream whose last RADV_PS5_CS_SHRINK recordings (8) each filled a quarter of its
  buffer or less swaps the buffer for one half its size (never below the first 80 KiB). A stream
  recorded every frame with the same amount of work keeps its buffer and allocates nothing; one
  that met a single heavy frame comes back down over the next resets.
- vkResetCommandBuffer with VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT (and vkFreeCommandBuffers,
  which recycles through the same reset) puts the stream back on its first 80 KiB at once. RADV
  ignored the flag. The direct renderer resets with it the command buffers it has stopped using
  (vka_exec.c, DM_VK_CB_IDLE).

RADV_PS5_CS_SHRINK=0 turns both off (the buffers are kept as before). Nothing is added to the
recording path: the rules run at a reset, the counters where a buffer is allocated or freed.

radv_ps5_eden_cs_stats gives the streams alive, the bytes their buffers hold, the streams ever made
and the buffers halved / released, for the app's EDEN_HOST_TABLES line. Patches the build export,
never the Mesa checkout.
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
MARK = 'EglantinePS5 cs shrink'

edits = {
    'src/amd/vulkan/winsys/ps5/radv_ps5_winsys.h': [(
        '''   bool buf_starts_submission;
   uint32_t split_at;
};
''',
        '''   bool buf_starts_submission;
   uint32_t split_at;
   /* ''' + MARK + ''' (tools/patch-radv-cs-shrink.py): the recordings in a row that filled
    * a quarter of the buffer or less. */
   uint16_t small_uses;
};
''')],
    'src/amd/vulkan/winsys/ps5/radv_ps5_cs.c': [(
        '''#define RADV_PS5_SPLIT_DUE_DW (512u * 1024)

static bool
radv_ps5_cs_alloc(struct radv_ps5_cs *cs, uint32_t max_dw)
{
   uint32_t *const words = malloc((size_t)max_dw * sizeof(uint32_t));
   if (!words)
      return false;
   cs->base.buf = words;
''',
        '''#define RADV_PS5_SPLIT_DUE_DW (512u * 1024)

/* ''' + MARK + ''' (tools/patch-radv-cs-shrink.py): the streams alive, the bytes of their
 * buffers (current and finished chunks), the streams ever made, and the buffers halved at a reset
 * and put back on the first size by a release. Changed where a buffer is allocated or freed,
 * never while words are written. */
static int64_t radv_ps5_cs_live, radv_ps5_cs_held_bytes, radv_ps5_cs_created, radv_ps5_cs_halved,
   radv_ps5_cs_released;

/* The recordings in a row that must fill a quarter of the buffer or less before a reset halves
 * it (RADV_PS5_CS_SHRINK, 8); 0: buffers are kept as they grew and a release does nothing. */
static int
radv_ps5_cs_shrink_after(void)
{
   static int after = -1;
   if (after < 0) {
      const char *const value = getenv("RADV_PS5_CS_SHRINK");
      const int wanted = value && value[0] ? atoi(value) : 8;
      after = CLAMP(wanted, 0, 1000);
   }
   return after;
}

void radv_ps5_eden_cs_stats(uint64_t out[6]);
void
radv_ps5_eden_cs_stats(uint64_t out[6])
{
   out[0] = (uint64_t)p_atomic_read(&radv_ps5_cs_live);
   out[1] = (uint64_t)p_atomic_read(&radv_ps5_cs_held_bytes);
   out[2] = (uint64_t)p_atomic_read(&radv_ps5_cs_created);
   out[3] = (uint64_t)p_atomic_read(&radv_ps5_cs_halved);
   out[4] = (uint64_t)p_atomic_read(&radv_ps5_cs_released);
   out[5] = (uint64_t)radv_ps5_cs_shrink_after();
}

static bool
radv_ps5_cs_alloc(struct radv_ps5_cs *cs, uint32_t max_dw)
{
   uint32_t *const words = malloc((size_t)max_dw * sizeof(uint32_t));
   if (!words)
      return false;
   p_atomic_add(&radv_ps5_cs_held_bytes, (int64_t)max_dw * 4);
   cs->base.buf = words;
'''), (
        '''   if (!radv_ps5_cs_alloc(cs, RADV_PS5_CS_INITIAL_DW)) {
      free(cs);
      return NULL;
   }
   return &cs->base;
}
''',
        '''   if (!radv_ps5_cs_alloc(cs, RADV_PS5_CS_INITIAL_DW)) {
      free(cs);
      return NULL;
   }
   p_atomic_inc(&radv_ps5_cs_live);
   p_atomic_inc(&radv_ps5_cs_created);
   return &cs->base;
}
'''), (
        '''   util_dynarray_foreach (&cs->chunks, struct radv_ps5_cs_chunk, chunk)
      free(chunk->words);
   util_dynarray_clear(&cs->chunks);
   cs->words_in_chunks = 0;
}
''',
        '''   int64_t freed = 0;
   util_dynarray_foreach (&cs->chunks, struct radv_ps5_cs_chunk, chunk) {
      freed += (int64_t)chunk->max_dw * 4;
      free(chunk->words);
   }
   if (freed)
      p_atomic_add(&radv_ps5_cs_held_bytes, -freed);
   util_dynarray_clear(&cs->chunks);
   cs->words_in_chunks = 0;
}

/* An empty stream's buffer swapped for one of max_dw words. Without memory for it the stream
 * keeps the one it has. */
static void
radv_ps5_cs_resize(struct radv_ps5_cs *cs, uint32_t max_dw)
{
   uint32_t *const words = malloc((size_t)max_dw * sizeof(uint32_t));
   if (!words)
      return;
   p_atomic_add(&radv_ps5_cs_held_bytes, ((int64_t)max_dw - (int64_t)cs->base.max_dw) * 4);
   free(cs->base.buf);
   cs->base.buf = words;
   cs->base.max_dw = max_dw;
}

/* ''' + MARK + ''': at a reset, after a recording of `recorded` words. A reset kept the
 * current buffer, the largest the stream ever needed (up to RADV_PS5_CS_MAX_CHUNK_DW), whatever
 * it recorded afterwards. Now the buffer is halved once RADV_PS5_CS_SHRINK recordings in a row
 * filled a quarter of it or less: the next recording of that size still fits without growing, a
 * stream whose recordings stay large never allocates here, and one that alternates keeps its
 * buffer (a large recording starts the count again). */
static void
radv_ps5_cs_settle(struct radv_ps5_cs *cs, uint32_t recorded)
{
   const int after = radv_ps5_cs_shrink_after();
   if (!after || !recorded || cs->base.max_dw <= RADV_PS5_CS_INITIAL_DW)
      return;
   if (recorded > cs->base.max_dw / 4) {
      cs->small_uses = 0;
      return;
   }
   if (++cs->small_uses < after)
      return;
   cs->small_uses = 0;
   const uint32_t before = cs->base.max_dw;
   radv_ps5_cs_resize(cs, MAX2(before / 2, RADV_PS5_CS_INITIAL_DW));
   if (cs->base.max_dw != before)
      p_atomic_inc(&radv_ps5_cs_halved);
}

/* ''' + MARK + ''': a reset that releases resources (radv_reset_cmd_buffer with
 * VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT, after the stream's own reset): the application
 * does not expect to record into the command buffer soon, so the stream goes back to the buffer
 * it was made with. */
void radv_ps5_cs_release(struct ac_cmdbuf *base);
void
radv_ps5_cs_release(struct ac_cmdbuf *base)
{
   struct radv_ps5_cs *const cs = radv_ps5_cs(base);
   if (!radv_ps5_cs_shrink_after() || cs->base.cdw || cs->words_in_chunks ||
       cs->base.max_dw <= RADV_PS5_CS_INITIAL_DW)
      return;
   cs->small_uses = 0;
   radv_ps5_cs_resize(cs, RADV_PS5_CS_INITIAL_DW);
   if (cs->base.max_dw == RADV_PS5_CS_INITIAL_DW)
      p_atomic_inc(&radv_ps5_cs_released);
}
'''), (
        '''   radv_ps5_cs_free_chunks(cs);
   util_dynarray_fini(&cs->chunks);
   free(cs->base.buf);
   free(cs);
}
''',
        '''   radv_ps5_cs_free_chunks(cs);
   util_dynarray_fini(&cs->chunks);
   p_atomic_add(&radv_ps5_cs_held_bytes, -(int64_t)cs->base.max_dw * 4);
   p_atomic_dec(&radv_ps5_cs_live);
   free(cs->base.buf);
   free(cs);
}
'''), (
        '''   struct radv_ps5_cs *const cs = radv_ps5_cs(base);
   radv_ps5_cs_free_chunks(cs);
   cs->base.cdw = 0;
   cs->base.reserved_dw = 0;
   cs->buf_starts_submission = false;
   cs->split_at = 0;
   cs->status = VK_SUCCESS;
}
''',
        '''   struct radv_ps5_cs *const cs = radv_ps5_cs(base);
   const uint32_t recorded = cs->words_in_chunks + cs->base.cdw;
   radv_ps5_cs_free_chunks(cs);
   cs->base.cdw = 0;
   cs->base.reserved_dw = 0;
   cs->buf_starts_submission = false;
   cs->split_at = 0;
   cs->status = VK_SUCCESS;
   radv_ps5_cs_settle(cs, recorded);
}
''')],
    'src/amd/vulkan/radv_cmd_buffer.c': [(
        '''   radv_reset_cmd_stream(device, cs);
   if (cmd_buffer->gang.cs) {
''',
        '''   radv_reset_cmd_stream(device, cs);
   /* ''' + MARK + ''' (tools/patch-radv-cs-shrink.py): a reset that releases resources puts
    * the stream back on the buffer it was made with (the flag was ignored). */
   if (flags & VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT) {
      void radv_ps5_cs_release(struct ac_cmdbuf *);
      radv_ps5_cs_release(cs->b);
   }
   if (cmd_buffer->gang.cs) {
''')],
}

for relative, replacements in edits.items():
    path = source / relative
    text = path.read_text()
    if MARK in text:
        continue
    for old, new in replacements:
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x): {old.splitlines()[0]!r}')
        text = text.replace(old, new)
    path.write_text(text)
print('RADV: command streams give oversized buffers back (RADV_PS5_CS_SHRINK, 8; 0 = kept as before)')
