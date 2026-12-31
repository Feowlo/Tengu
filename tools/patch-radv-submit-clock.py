#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The submission timings read the clock only when asked for (RADV_PS5_SUBMIT_TIMES=1).

Each submission read the monotonic clock seven times on the submitting thread (the claim, copy and
end of radv_ps5_cs_submit, around the cache flush and the AGC submit in radv_ps5_submit, and once
for the 10 s report) and twice on the kick thread. On the console that is a system call, about
30 us: in a digging game's heavy scenes (some 500 submissions a second) a sampled 10.5% of the
GPU back thread's time and 16% of the Vulkan worker's was these reads, for the
"radv/ps5 submissions: window" line alone. Without the variable they are not made (and the line is
not written). Patches the build export, never the Mesa checkout.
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
MARK = 'EglantinePS5 submit clock'

HELPER = '''
/* ''' + MARK + ''' (tools/patch-radv-submit-clock.py): the submission timings' clock, read only
 * with RADV_PS5_SUBMIT_TIMES=1 (a system call on the console, ~30 us, several per submission). */
static inline uint64_t
radv_ps5_timing_now(void)
{
   static int wanted = -1;
   if (wanted < 0)
      wanted = getenv("RADV_PS5_SUBMIT_TIMES") != NULL && getenv("RADV_PS5_SUBMIT_TIMES")[0] == '1';
   return wanted ? (uint64_t)os_time_get_nano() : 0;
}
'''

edits = {
    'src/amd/vulkan/winsys/ps5/radv_ps5_platform.c': [
        ('''static mtx_t radv_ps5_kick_lock;
''', HELPER + '''static mtx_t radv_ps5_kick_lock;
'''),
        ('''      const uint64_t started = os_time_get_nano();
      const int32_t result = sceAgcSuspendPoint();
      p_atomic_add(&radv_ps5_submit_ns[2], os_time_get_nano() - started);''',
         '''      const uint64_t started = radv_ps5_timing_now();
      const int32_t result = sceAgcSuspendPoint();
      p_atomic_add(&radv_ps5_submit_ns[2], radv_ps5_timing_now() - started);'''),
        ('''   const uint64_t started = os_time_get_nano();
   radv_ps5_cpu_flush(words, (size_t)count * sizeof(uint32_t));
   const uint64_t flushed = os_time_get_nano();''',
         '''   const uint64_t started = radv_ps5_timing_now();
   radv_ps5_cpu_flush(words, (size_t)count * sizeof(uint32_t));
   const uint64_t flushed = radv_ps5_timing_now();'''),
        ('''   int32_t result = sceAgcDriverSubmitDcb(&description);
   const uint64_t submitted = os_time_get_nano();''',
         '''   int32_t result = sceAgcDriverSubmitDcb(&description);
   const uint64_t submitted = radv_ps5_timing_now();'''),
    ],
    'src/amd/vulkan/winsys/ps5/radv_ps5_cs.c': [
        ('''/* Where the submissions' time goes: a line on stderr every 10 s of a queue
 * that submits (held with the submit lock). */''',
         HELPER + '''
/* Where the submissions' time goes: a line on stderr every 10 s of a queue
 * that submits (held with the submit lock). */'''),
        ('''   const uint64_t now = os_time_get_nano();
   if (!radv_ps5_submit_window.window_start)''',
         '''   const uint64_t now = radv_ps5_timing_now();
   if (now == 0)
      return; /* no timings asked for: no report */
   if (!radv_ps5_submit_window.window_start)'''),
        ('''   const uint64_t claim_start = os_time_get_nano();
   uint32_t *const words = too_large ? NULL : radv_ps5_queue_claim(queue, count, seq);
   const uint64_t copy_start = os_time_get_nano();''',
         '''   const uint64_t claim_start = radv_ps5_timing_now();
   uint32_t *const words = too_large ? NULL : radv_ps5_queue_claim(queue, count, seq);
   const uint64_t copy_start = radv_ps5_timing_now();'''),
        ('''   const uint64_t copy_end = os_time_get_nano();
   p_atomic_set(&queue->submitted_seq, seq);''',
         '''   const uint64_t copy_end = radv_ps5_timing_now();
   p_atomic_set(&queue->submitted_seq, seq);'''),
    ],
}

for relative, pairs in edits.items():
    path = source / relative
    text = path.read_text()
    if MARK in text:
        continue
    for old, new in pairs:
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x): {old.splitlines()[0]!r}')
        text = text.replace(old, new)
    if '#include <stdlib.h>' not in text:
        text = '#include <stdlib.h>\n' + text
    path.write_text(text)
print('RADV submit clock: the submission timings are read only with RADV_PS5_SUBMIT_TIMES=1')
