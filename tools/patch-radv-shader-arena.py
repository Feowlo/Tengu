#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The driver's blocks for shader code are small enough to be found in a fragmented pool.

RADV puts shader code into blocks that grow from 256 KiB to 8 MiB. They lie in the 32-bit window, where a
buffer is not built from 2 MiB pieces (patch-radv-pieces.py), so 8 MiB had to be free in one run. In a race
of a game that fills the memory the longest run was 1-8 MiB for minutes: the large compute shaders that
shade its surfaces failed after 3 s each, were tried again a second later, and the track stayed black.

- A block is at most 2 MiB, unless one shader needs more.
- If that is refused too, the block is only as large as the shader it is for.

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
MARK = 'EglantinePS5 shader arena'

path = source / 'src/amd/vulkan/radv_shader.c'
text = path.read_text()
edits = [(
    '''         RADV_SHADER_ALLOC_MIN_ARENA_SIZE << MIN2(RADV_SHADER_ALLOC_MAX_ARENA_SIZE_SHIFT, device->shader_arena_shift),
''',
    '''         /* ''' + MARK + ''' (tools/patch-radv-shader-arena.py): 2 MiB at most, not 8. */
         RADV_SHADER_ALLOC_MIN_ARENA_SIZE << MIN2(3u, device->shader_arena_shift),
'''), (
    '''                           RADV_BO_PRIORITY_SHADER, replay_va, true, &arena->bo);
   if (result != VK_SUCCESS)
      goto fail;
''',
    '''                           RADV_BO_PRIORITY_SHADER, replay_va, true, &arena->bo);
   /* ''' + MARK + ''': no memory for it: only what this shader needs. */
   if (result != VK_SUCCESS && !replay_va && min_size && align(min_size, 65536) < arena_size) {
      arena_size = align(min_size, 65536);
      arena->size = arena_size;
      result = radv_bo_create(device, NULL, arena_size, RADV_SHADER_ALLOC_ALIGNMENT, RADEON_DOMAIN_VRAM, flags,
                              RADV_BO_PRIORITY_SHADER, replay_va, true, &arena->bo);
   }
   if (result != VK_SUCCESS)
      goto fail;
''')]
if MARK not in text:
    for old, new in edits:
        if text.count(old) != 1:
            raise SystemExit(f'radv_shader.c: pinned anchor changed ({text.count(old)}x): {old.splitlines()[0]!r}')
        text = text.replace(old, new)
    path.write_text(text)
print('RADV: blocks for shader code of 2 MiB at most, or of the size the shader needs')
