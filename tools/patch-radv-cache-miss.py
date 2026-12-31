#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A key Mesa's disk cache does not hold is a miss at once, not after the write in progress.

Every pipeline object that is not in memory is looked for in Mesa's disk cache
(vk_pipeline_cache_lookup_object, disk_cache_get), and mesa_cache_db_read_entry takes each database
part's lock to look at the part's index. The disk cache's writer thread holds a part's lock over the
whole write of an entry, its fflush included, and such a write can take ~0.96 s on the console's
storage. In a cold a platform game (runs/library-20261221) the shader libraries of a new scene
took 1-30 ms to compile and up to 9.6 s to be made: they ended together on a beat of 0.96 s, while the
replay thread waited for them (8029 of frame 7497's 8160 ms; 43.5 % speed). A shooter and 3 and an adventure
game show the same beat. patch-radv-pcache-nodisk.py keeps the replay thread itself off the disk
cache; it then waits for a library a background thread makes, which is not.

This process alone uses the database (mesa_cache_db_open_exclusive), so memory holds its index. Each
part now also has a bit set of the keys its index was ever given (two bits a key of 2^20; set before
the index has the key, never cleared). A key with a bit clear is not in the part: a miss, without the
lock. A key with both set takes the lock as before, so nothing the cache holds is missed; a key whose
write has not ended yet is a miss, which the lock's wait could have made a hit (its object is in the
pipeline cache's memory meanwhile). Databases shared between processes are read as before.

EDEN_CACHE_MISS_FAST=0: as before. stderr says, at most every 10 s and only after a write of 100 ms or
more: "radv/ps5: shader cache: ...", the slow writes and the misses answered while a write was running
(with =0 the count of those that waited). Patches the build export, never the Mesa checkout.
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
MARK = 'EglantinePS5 disk cache misses without the lock'

HELPERS = '''/* ''' + MARK + ''' (tools/patch-radv-cache-miss.py): the keys a part's index was
 * ever given, two bits a key. A clear bit: not in the index. */
static unsigned eden_writes_now;     /* entry writes running */
static unsigned eden_misses_fast;    /* misses answered without the lock while a write ran */
static unsigned eden_reads_waited;   /* lookups that took the lock while a write ran */

static bool
eden_miss_fast(void)
{
   static int value = -1;
   int v = __atomic_load_n(&value, __ATOMIC_RELAXED);
   if (v < 0) {
      const char *text = getenv("EDEN_CACHE_MISS_FAST");
      v = !(text && text[0] == '0');
      __atomic_store_n(&value, v, __ATOMIC_RELAXED);
   }
   return v;
}

static void
eden_seen_add(struct mesa_cache_db *db, uint64_t hash)
{
   const uint32_t a = hash & 0xfffff, b = (hash >> 20) & 0xfffff;
   __atomic_fetch_or(&db->eden_seen[a / 32], 1u << (a % 32), __ATOMIC_RELEASE);
   __atomic_fetch_or(&db->eden_seen[b / 32], 1u << (b % 32), __ATOMIC_RELEASE);
}

static bool
eden_seen_has(struct mesa_cache_db *db, uint64_t hash)
{
   const uint32_t a = hash & 0xfffff, b = (hash >> 20) & 0xfffff;
   return (__atomic_load_n(&db->eden_seen[a / 32], __ATOMIC_ACQUIRE) >> (a % 32) & 1) &&
          (__atomic_load_n(&db->eden_seen[b / 32], __ATOMIC_ACQUIRE) >> (b % 32) & 1);
}

/* After a write, on the writer's thread and outside the lock. */
static void
eden_write_said(int64_t took_ns)
{
   static unsigned slow;
   static int64_t longest_ns, said_ns;
   if (took_ns < INT64_C(100000000))
      return;
   const unsigned n = __atomic_add_fetch(&slow, 1, __ATOMIC_RELAXED);
   int64_t longest = __atomic_load_n(&longest_ns, __ATOMIC_RELAXED);
   while (took_ns > longest &&
          !__atomic_compare_exchange_n(&longest_ns, &longest, took_ns, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      ;
   const int64_t now = os_time_get_nano();
   int64_t said = __atomic_load_n(&said_ns, __ATOMIC_RELAXED);
   if ((said && now - said < INT64_C(10000000000)) ||
       !__atomic_compare_exchange_n(&said_ns, &said, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      return;
   fprintf(stderr, "radv/ps5: shader cache: a write took %lld ms; so far %u of 100 ms or more, the longest %lld ms; "
           "lookups while a write ran: %u misses without its lock (EDEN_CACHE_MISS_FAST=%d), %u took a lock\\n",
           (long long)(took_ns / 1000000), n, (long long)(MAX2(longest, took_ns) / 1000000),
           __atomic_load_n(&eden_misses_fast, __ATOMIC_RELAXED), eden_miss_fast(),
           __atomic_load_n(&eden_reads_waited, __ATOMIC_RELAXED));
}

'''

WRITE = '''bool
mesa_cache_db_entry_write(struct mesa_cache_db *db,
                          const uint8_t *cache_key_160bit,
                          const void *blob, size_t blob_size)
{
'''

edits = {
    'src/util/mesa_cache_db.h': [
        ('   unsigned dirty_times;\n};\n',
         '   unsigned dirty_times;\n   /* ' + MARK + ' (tools/patch-radv-cache-miss.py). */\n'
         '   uint32_t eden_seen[(1u << 20) / 32];\n};\n')],
    'src/util/mesa_cache_db.c': [
        ('static inline bool mesa_db_seek_end(FILE *file)\n',
         HELPERS + 'static inline bool mesa_db_seek_end(FILE *file)\n'),
        ('      _mesa_hash_table_u64_insert(db->index_db, index_entry->hash, hash_entry);\n',
         '      eden_seen_add(db, index_entry->hash);\n'
         '      _mesa_hash_table_u64_insert(db->index_db, index_entry->hash, hash_entry);\n'),
        ('   _mesa_hash_table_u64_insert(db->index_db, hash, hash_entry);\n\n   mesa_db_unlock(db);\n',
         '   eden_seen_add(db, hash);\n'
         '   _mesa_hash_table_u64_insert(db->index_db, hash, hash_entry);\n\n   mesa_db_unlock(db);\n'),
        ('''   void *data = NULL;

   if (!mesa_db_lock(db))
      return NULL;

   if (!db->alive)
      goto fail;

   if (!mesa_db_refresh(db))
''', '''   void *data = NULL;

   const bool eden_writing = __atomic_load_n(&eden_writes_now, __ATOMIC_RELAXED) != 0;
   if (db->owned && eden_miss_fast() && !eden_seen_has(db, hash)) {
      if (eden_writing)
         __atomic_fetch_add(&eden_misses_fast, 1, __ATOMIC_RELAXED);
      return NULL;
   }
   if (eden_writing)
      __atomic_fetch_add(&eden_reads_waited, 1, __ATOMIC_RELAXED);

   if (!mesa_db_lock(db))
      return NULL;

   if (!db->alive)
      goto fail;

   if (!mesa_db_refresh(db))
'''),
        (WRITE, WRITE.replace('bool\nmesa_cache_db_entry_write', 'static bool\neden_entry_write')
                     .replace('\n                          const', '\n                 const')),
        ('bool\nmesa_cache_db_entry_remove(', WRITE + '''   const int64_t began = os_time_get_nano();
   __atomic_fetch_add(&eden_writes_now, 1, __ATOMIC_RELAXED);
   const bool written = eden_entry_write(db, cache_key_160bit, blob, blob_size);
   __atomic_fetch_sub(&eden_writes_now, 1, __ATOMIC_RELAXED);
   eden_write_said(os_time_get_nano() - began);
   return written;
}

bool
mesa_cache_db_entry_remove('''),
    ],
}

for relative, replacements in edits.items():
    path = source / relative
    text = path.read_text()
    if MARK in text:
        continue
    for old, new in replacements:
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x): {old[:60]!r}')
        text = text.replace(old, new)
    path.write_text(text)
print('RADV: a key the disk cache does not hold is a miss without its lock (EDEN_CACHE_MISS_FAST)')
