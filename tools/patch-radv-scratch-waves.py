#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A queue's scratch buffer holds 8 waves per compute unit, not 32.

A shader with a large private array spills it into the queue's scratch buffer: one block of bytes per wave
times waves, made at the first submission that needs it and kept as long as the queue. With 4 KiB a lane that
is 129 KiB a wave, and 32 waves per compute unit made it ~145 MiB for each queue, in a pool that has less than
that in one run late in a large game. The hardware starts no more scratch waves than the buffer holds, so the
others wait for one to end. RADV's own comment beside the constant recommends 4 at most (2 % between 4 and 32).

RADV_PS5_SCRATCH_WAVES=N (1-32, read once at device creation): waves per compute unit, default 8; 32: as before.
Patches the build export, never the Mesa checkout.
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
MARK = 'EglantinePS5 scratch waves'

path = source / 'src/amd/vulkan/radv_device.c'
text = path.read_text()
old = '''   device->scratch_waves = MAX2(32 * pdev->info.num_cu, max_threads_per_block / 64);
'''
new = '''   /* ''' + MARK + ''' (tools/patch-radv-scratch-waves.py): 8 per CU, RADV_PS5_SCRATCH_WAVES. The
    * largest workgroup in waves of 32 lanes fits always. */
   const char *eden_waves = getenv("RADV_PS5_SCRATCH_WAVES");
   const int eden_waves_n = eden_waves && *eden_waves ? atoi(eden_waves) : 8;
   device->scratch_waves =
      MAX2(CLAMP(eden_waves_n, 1, 32) * pdev->info.num_cu, max_threads_per_block / 32);
'''
if MARK not in text:
    if text.count(old) != 1:
        raise SystemExit(f'radv_device.c: pinned anchor changed ({text.count(old)}x)')
    text = text.replace(old, new)
    if '#include <stdlib.h>' not in text:
        first = text.index('#include')
        text = text[:first] + '#include <stdlib.h>\n' + text[first:]
    path.write_text(text)
print('RADV: scratch buffers of 8 waves per compute unit (RADV_PS5_SCRATCH_WAVES)')
