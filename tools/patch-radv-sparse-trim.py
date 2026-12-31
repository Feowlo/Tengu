#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Memory a sparse resource is bound to is never given back by the memory trim.

patch-radv-trim.py gives back the 2 MiB granules of a buffer object that no resource is bound
over, counting binds through vkBindImageMemory / vkBindBufferMemory only. The emulator takes the
blocks of its sparse images (64 KiB each, Image::BindTiles / BindLayers) from VMA's ordinary
blocks and binds them with vkQueueBindSparse, which the trim did not count: a granule holding only
sparse blocks looked unused, was given back two seconds later (its direct memory released, the
zero block mapped at the buffer object's address) while the sparse image's own mapping of those
pages stayed, so the GPU then read and wrote memory the pool had given to something else. A racing
game froze a few seconds into races, only once the pool ran short (the trim runs then),
with the picture turned upside down before the GPU stopped.

A sparse bind now counts as a use of the granules under it (radv_ps5_memory_use, which also takes
new memory for a granule the trim had already given back, where the bind would have mapped
nothing). The count is not taken back when the block is unbound: such granules are simply never
given back. Applied after patch-radv-trim.py. Patches the build export, never the Mesa checkout.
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
MARK = 'EglantinePS5 sparse binds count for the trim'

edits = {
    'src/amd/vulkan/winsys/ps5/radv_ps5_platform.c': [
        ('''   if ((memory->physical < 0 && !memory->pieces) || offset > memory->bytes || bytes > memory->bytes - offset ||
       (uintptr_t)at % RADV_PS5_PAGE_BYTES || offset % RADV_PS5_PAGE_BYTES || bytes % RADV_PS5_PAGE_BYTES)
      return false;
   if (memory->pieces)
      return radv_ps5_pieces_map(memory, at, bytes, offset, RADV_PS5_PROTECTION);''',
         '''   if ((memory->physical < 0 && !memory->pieces) || offset > memory->bytes || bytes > memory->bytes - offset ||
       (uintptr_t)at % RADV_PS5_PAGE_BYTES || offset % RADV_PS5_PAGE_BYTES || bytes % RADV_PS5_PAGE_BYTES)
      return false;
   /* ''' + MARK + ''' (tools/patch-radv-sparse-trim.py): the granules under the bind are in
    * use from now on (and get memory again if the trim had given theirs back). */
   if (!radv_ps5_memory_use((struct radv_ps5_memory *)memory, offset, bytes, 1))
      return false;
   if (memory->pieces)
      return radv_ps5_pieces_map(memory, at, bytes, offset, RADV_PS5_PROTECTION);'''),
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
    path.write_text(text)
print('RADV sparse trim: sparse binds count as uses of the memory under them')
