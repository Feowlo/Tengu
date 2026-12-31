#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The queue's completion poll reads the GPU's marker before the submitted sequence, never after.

radv_ps5_queue_poll read the newest submitted sequence, then the marker (the low 32 bits of the
newest sequence the GPU has run), and took the newest sequence with those low bits not past the
submitted one. Read in that order, another thread can submit, and the GPU run its submission and
write the marker, between the two reads: the marker is then one past the sequence read, the
difference wraps to 2^32 - 1, and "completed" comes out near 2^64. It went into completed_seq
(which only grows), and from then on every submission counted as run the moment it was made:
fences signalled early, vkQueueWaitIdle and the renderer's Finish returned before the GPU had run
the work, and a freed buffer was released (unmapped) under submissions still using it. A racing
game's soak runs died silently that way (soakheap1 at 51 min, soak7 and soak8 at about 2 h):
the screenshot readback found its marks still there after Finish from the poll's slip on (the
copy landed a moment later), the direct renderer found slots done before their GPU timestamps
were written, and a minute or so later, at a course load that freed and took driver memory, the
GPU met memory that was gone and the system ended the process (no signal, no crash record).

Read marker first: the GPU writes a sequence's marker only after the submitting thread has stored
that sequence as submitted (it stores it before sceAgcDriverSubmitDcb), so the submitted sequence
read afterwards is never behind the marker. A marker ahead of it all the same (not possible in
this order) is written to stderr (the first 8) and not taken as progress. Patches the build
export, never the Mesa checkout.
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
MARK = 'EglantinePS5 queue poll'
relative = 'src/amd/vulkan/winsys/ps5/radv_ps5_winsys.c'
old = '''   const uint64_t submitted = p_atomic_read(&queue->submitted_seq);
   /* The marker holds the low 32 bits of the newest sequence the GPU has run.
    * Its CPU cache line may hold an older value, so it is evicted before the
    * read, as ps5vk's marker poll does. */
   radv_ps5_cpu_flush((const void *)queue->marker, sizeof(*queue->marker));
   const uint32_t marker = *queue->marker;
   /* The GPU never lags the CPU by 2^32 submissions, so the newest sequence
    * with these low bits that is not past the submitted one is the one. */
   const uint64_t completed = submitted - (uint32_t)((uint32_t)submitted - marker);
'''
new = '''   /* The marker holds the low 32 bits of the newest sequence the GPU has run.
    * Its CPU cache line may hold an older value, so it is evicted before the
    * read, as ps5vk's marker poll does. */
   radv_ps5_cpu_flush((const void *)queue->marker, sizeof(*queue->marker));
   const uint32_t marker = *queue->marker;
   /* ''' + MARK + ''' (tools/patch-radv-queue-poll.py): the submitted sequence is read
    * after the marker. Read before it, a submission the GPU ran in between left the marker one
    * past it, the difference wrapped, and every later submission counted as run at once. */
   __atomic_thread_fence(__ATOMIC_ACQUIRE);
   const uint64_t submitted = p_atomic_read(&queue->submitted_seq);
   const uint32_t behind = (uint32_t)submitted - marker;
   if (__builtin_expect(behind > UINT32_MAX / 2, 0)) {
      static int told;
      if (told < 8) {
         told++;
         fprintf(stderr, "radv/ps5: the queue's marker %u is ahead of the submitted sequence %" PRIu64
                 " (not taken as run)\\n", marker, submitted);
      }
      return p_atomic_read(&queue->completed_seq);
   }
   /* The GPU never lags the CPU by 2^32 submissions, so the newest sequence
    * with these low bits that is not past the submitted one is the one. */
   const uint64_t completed = submitted - behind;
'''
path = source / relative
text = path.read_text()
if MARK not in text:
    if text.count(old) != 1:
        raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x)')
    path.write_text(text.replace(old, new))
print('RADV: the queue poll reads the GPU marker before the submitted sequence')
