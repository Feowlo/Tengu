#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The driver's last memory events go to the alive record, so a GPU page fault's address can be named.

A GPU page fault ends the title with no signal, and names only an address (GPU and CPU addresses are
the same on the console). stderr.log lags by seconds, so RADV_PS5_FREE_LOG lost the lines that
mattered (an adventure game, oot371: the fault at 414.4 s, the log's end at 409 s). The winsys now
reports to eden_gpu_mem_note (headless/performance.cpp; weak: without it nothing happens), which
keeps the last 8,192 events in memory and writes them behind the alive record's lines within
EDEN_GPU_MEM_LOG_MS (20). Per event: what, address, bytes and two numbers:

  alloc        a buffer object made (its 2 MiB pieces, 0: one run; the last submission made)
  alloc_fail   none could be (the last submission; what the queue had run)
  free         given back by RADV, held for the GPU (the submission waited for; what the queue had run)
  unmap        its memory unmapped (sceKernelMunmap's result; 0)
  bind, unbind an image or a buffer bound over the range, or destroyed (0: refused; 0)
  trim         a granule no resource is on given back, the zero block in its place (0; 0)
  trim_fail    the zero block did not map there (1: its own memory mapped back, 0: a hole; 0)
  retake       new memory for such a granule at a bind (0; 0)
  retake_fail  none, or it did not map (1: there was memory; 0)
  sparse, unsparse   a sparse range bound / unbound (1: done, 0: failed; 0)

a test tool of the author's reads them for an address. EDEN_GPU_MEM_LOG=0: none (one load an event).
Applied last (after patch-radv-trim.py, patch-radv-retire.py, patch-radv-free-log.py). Patches the
build export, never the Mesa checkout.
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
MARK = 'EglantinePS5 memory log'
W = 'src/amd/vulkan/winsys/ps5/'
edits = {
    W + 'radv_ps5_platform.h': [
        ('''bool radv_ps5_memory_use(struct radv_ps5_memory *memory, uint64_t offset, uint64_t size, int delta);
''', '''/* ''' + MARK + ''' (tools/patch-radv-mem-log.py): `what` is a string constant (kept by address). */
extern void eden_gpu_mem_note(const char *what, unsigned long long address, unsigned long long bytes,
                              unsigned long long a, unsigned long long b) __attribute__((weak));
static inline void
radv_ps5_mem_note(const char *what, const void *address, uint64_t bytes, uint64_t a, uint64_t b)
{
   if (eden_gpu_mem_note)
      eden_gpu_mem_note(what, (uintptr_t)address, bytes, a, b);
}

bool radv_ps5_memory_use(struct radv_ps5_memory *memory, uint64_t offset, uint64_t size, int delta);
''')],
    W + 'radv_ps5_platform.c': [
        ('''   const int32_t unmapped = sceKernelMunmap(memory->cpu, memory->bytes);
''', '''   const int32_t unmapped = sceKernelMunmap(memory->cpu, memory->bytes);
   radv_ps5_mem_note("unmap", memory->cpu, memory->bytes, (uint32_t)unmapped, 0);
'''),
        ('''            /* Undo this bind's counts: it fails, and its resource will not be destroyed as bound. */
''', '''            radv_ps5_mem_note("retake_fail", memory->cpu + g * RADV_PS5_LARGE_BYTES, RADV_PS5_LARGE_BYTES, physical >= 0, 0);
            /* Undo this bind's counts: it fails, and its resource will not be destroyed as bound. */
'''),
        ('''         radv_ps5_trim_retaken += RADV_PS5_LARGE_BYTES;
''', '''         radv_ps5_trim_retaken += RADV_PS5_LARGE_BYTES;
         radv_ps5_mem_note("retake", memory->cpu + g * RADV_PS5_LARGE_BYTES, RADV_PS5_LARGE_BYTES, 0, 0);
'''),
        ('''            /* (trim map refused) */
''', '''            radv_ps5_mem_note("trim_fail", at, RADV_PS5_LARGE_BYTES, back, 0);
'''),
        ('''         memory->pieces[g] = -1;
         if (!first_back)
''', '''         memory->pieces[g] = -1;
         radv_ps5_mem_note("trim", at, RADV_PS5_LARGE_BYTES, 0, 0);
         if (!first_back)
'''),
    ],
    W + 'radv_ps5_bo.c': [
        ('''   if (!allocated) {
''', '''   if (allocated)
      radv_ps5_mem_note("alloc", bo->memory.cpu, bo->memory.bytes,
                        bo->memory.pieces ? bo->memory.bytes / (UINT64_C(2) << 20) : 0,
                        ws->queue ? p_atomic_read(&ws->queue->submitted_seq) : 0);
   else
      radv_ps5_mem_note("alloc_fail", NULL, size, ws->queue ? p_atomic_read(&ws->queue->submitted_seq) : 0,
                        ws->queue ? p_atomic_read(&ws->queue->completed_seq) : 0);
   if (!allocated) {
'''),
        ('''   util_dynarray_append(&radv_ps5_retired, entry);
''', '''   util_dynarray_append(&radv_ps5_retired, entry);
   radv_ps5_mem_note("free", bo->memory.cpu, bo->memory.bytes, seq, entry.completed);
'''),
        ('''   return radv_ps5_memory_use(&bo->memory, va - start, size, delta);
''', '''   const bool used = radv_ps5_memory_use(&bo->memory, va - start, size, delta);
   radv_ps5_mem_note(delta > 0 ? "bind" : "unbind", (const void *)(uintptr_t)va, size, used, 0);
   return used;
'''),
        ('''   if (!done)
      fprintf(stderr, "radv/ps5: sparse %s of''', '''   radv_ps5_mem_note(bo ? "sparse" : "unsparse", at, size, done, 0);
   if (!done)
      fprintf(stderr, "radv/ps5: sparse %s of'''),
    ],
}
for relative, pairs in edits.items():
    path = source / relative
    text = path.read_text()
    if 'radv_ps5_mem_note(' in text:
        continue
    for old, new in pairs:
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x): {old.strip().splitlines()[0]!r}')
        text = text.replace(old, new)
    path.write_text(text)
print('RADV memory log: the last memory events go to the alive record')
