#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A thread may ask that its pipeline cache lookups never read Mesa's disk cache.

vk_pipeline_cache_lookup_object answers from the VkPipelineCache's objects in memory and, on a
miss, reads Mesa's disk cache (disk_cache_get) on the calling thread: mesa_cache_db_read_entry
takes the database part's lock and its file locks, may load the part's index again, and reads the
entry from the file. The disk cache's own writer thread holds the same lock while it writes an
entry, or compacts a full part, to the console's storage.

The direct renderer's replay thread makes that lookup for every pipeline it has not met: its
"cache-only try" (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT), after which a miss is
left to the background threads and the draws are skipped meanwhile. In a racing game race
whose first minutes filled the caches (1,337 pipelines made, the storage's writes taking ~0.9 s
each), three such tries took 810, 643 and 2,444 ms and answered "miss": the replay thread stood in
the disk cache's lock or its reads, the game waiting (runs/bench-v32).

radv_ps5_eden_pcache_thread_nodisk(1) marks the calling thread: its lookups that miss in memory
are misses, without the disk cache. Its additions still go to the disk cache (disk_cache_put only
queues them for the writer thread), and every other thread reads it as before: the background
builds, which the miss is left to, still find there what an earlier run compiled. The app marks
the replay thread and its parallel translation workers (vka_pso.c vka_pso_thread_nodisk,
DM_VK_PSO_NODISK). Patches the build export, never the Mesa checkout.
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
MARK = 'EglantinePS5 pipeline cache lookups without the disk cache'
relative = 'src/vulkan/runtime/vk_pipeline_cache.c'

old_decl = '''static struct disk_cache *
get_disk_cache(const struct vk_pipeline_cache *cache)
{
'''
new_decl = '''/* ''' + MARK + ''' (tools/patch-radv-pcache-nodisk.py): set by
 * a thread for itself; vk_pipeline_cache_lookup_object then answers a miss in memory as a miss,
 * without disk_cache_get (the database's lock and file reads, on the calling thread). */
static __thread int eden_pcache_thread_nodisk;

void radv_ps5_eden_pcache_thread_nodisk(int on);

void
radv_ps5_eden_pcache_thread_nodisk(int on)
{
   eden_pcache_thread_nodisk = on != 0;
}

''' + old_decl

old_lookup = '''   if (object == NULL) {
      struct disk_cache *disk_cache = get_disk_cache(cache);
      if (!cache->skip_disk_cache && disk_cache && cache->object_cache) {
         cache_key cache_key;
         disk_cache_compute_key(disk_cache, key_data, key_size, cache_key);

         size_t data_size;
         uint8_t *data = disk_cache_get(disk_cache, cache_key, &data_size);
'''
new_lookup = old_lookup.replace(
    '      if (!cache->skip_disk_cache && disk_cache && cache->object_cache) {\n',
    '      if (!cache->skip_disk_cache && disk_cache && cache->object_cache &&\n'
    '          !eden_pcache_thread_nodisk) {\n')
assert new_lookup != old_lookup

path = source / relative
text = path.read_text()
if MARK not in text:
    if text.count(old_decl) != 1:
        raise SystemExit(f'{relative}: get_disk_cache changed ({text.count(old_decl)}x)')
    if text.count(old_lookup) != 1:
        raise SystemExit(f'{relative}: the lookup\'s disk cache read changed ({text.count(old_lookup)}x)')
    path.write_text(text.replace(old_decl, new_decl).replace(old_lookup, new_lookup))
print('RADV: a thread may keep its pipeline cache lookups off the disk cache (radv_ps5_eden_pcache_thread_nodisk)')
