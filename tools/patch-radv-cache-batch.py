#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Mesa's disk cache writes everything that waits in one write a file, not one entry at a time.

On the console a write to storage normally takes a few ms, but after many of them each takes ~0.96 s,
whatever its size and whichever file it goes to (src/guest_memory_service.inc, EDEN_SWAP_SLOW_MS).
Mesa writes its shader cache entry by entry, two writes each: a cold a platform game (runs/smo379)
was still writing about one entry a second five minutes after its last lookup, and what waits is lost
when the app ends.

The disk cache's threads compress an entry and put it, in the file's own format, in a buffer in memory.
One of them (whoever finds nobody at it) gathers for EDEN_CACHE_BATCH_MS (500) and writes all that waits:
the entries with one pwrite at the end of a part's cache file, then their records with one pwrite at
the end of its index file. The part's lock is held to look at the index before and to add to it after,
never over those writes: readers go on meanwhile (they do not know the new entries yet). At most 16 MiB
waits (and as much is being written); an entry beyond that is not kept, and counted. Draining the
queue (disk_cache_destroy) waits for the last batch as it did for the last entry.

A write cut off (the app closed, the console off) leaves entries without records, or a torn last
record. Opening a part cuts both files back to the last whole entry; before, a torn record emptied the
whole part, and entries without records made its next compaction do so. An entry whose bytes do not
match its checksum is a miss and is written again in its place; before, it emptied the part. Access
times of read hits go with the next batch or at close, in one write, not with one write each under the
lock. A compaction (all parts full) still holds the lock, but copies through buffers of 4 MiB.

Only for a database this process alone uses. EDEN_CACHE_BATCH=0: as before. stderr says at most every
10 s, and at close: "radv/ps5: shader cache batches: ...". Applied after patch-radv-cache-miss.py.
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
MARK = 'EglantinePS5 disk cache batches'

DECLS = '''/* ''' + MARK + ''' (tools/patch-radv-cache-batch.py). An entry that waits: where it is in
 * the batch's buffer (its file header, then its blob) and the size of its blob. */
struct eden_cache_item {
   uint64_t hash;
   uint32_t at;
   uint32_t size;
};

bool
eden_cache_batch_on(void);

unsigned
eden_cache_item_bytes(uint32_t blob_size);

/* Writes an entry's file header and blob to `to`; returns its hash. */
uint64_t
eden_cache_item_make(uint8_t *to, const uint8_t *cache_key_160bit, const void *blob, uint32_t blob_size);

/* The room left in a part (0 when it takes nothing more in this process). */
uint64_t
eden_cache_db_room(struct mesa_cache_db *db);

/* Evicts the least recently used entries, for at least `bytes`. */
bool
eden_cache_db_make_room(struct mesa_cache_db *db, uint64_t bytes);

/* Appends the items, which lie one after another in `data` (moved together when the part has some of
 * them already). */
bool
eden_cache_db_write_batch(struct mesa_cache_db *db, uint8_t *data, struct eden_cache_item *items, unsigned count);

void
eden_cache_batch_said(unsigned waiting, uint64_t waiting_bytes, unsigned dropped, bool now_too);

'''

HELPERS = r'''/* ''' + MARK + r''' (tools/patch-radv-cache-batch.py). */
static struct {
   uint64_t entries, bytes, batches, slow, failed, bad, repaired, data_ns, index_ns, longest_ns;
} eden_batch;

static void
eden_db_write_times(struct mesa_cache_db *db);

bool
eden_cache_batch_on(void)
{
   static int value = -1;
   int v = __atomic_load_n(&value, __ATOMIC_RELAXED);
   if (v < 0) {
      const char *text = getenv("EDEN_CACHE_BATCH");
      v = !(text && text[0] == '0');
      __atomic_store_n(&value, v, __ATOMIC_RELAXED);
   }
   return v;
}

static bool
eden_pread(int fd, void *to, size_t size, off_t at)
{
   uint8_t *p = to;
   while (size) {
      const ssize_t n = pread(fd, p, size, at);
      if (n < 0 && errno == EINTR)
         continue;
      if (n <= 0)
         return false;
      p += n;
      at += n;
      size -= n;
   }
   return true;
}

/* The app's count of storage writes by writer (headless/storage_writes.h; weak: without it nothing happens). */
extern void eden_storage_wrote(const char *who, unsigned long long bytes, unsigned writes,
                               unsigned long long ns) __attribute__((weak));

/* A write to storage, timed. */
static bool
eden_timed_pwrite(int fd, const void *from, size_t size, off_t at, uint64_t *total_ns)
{
   const int64_t began = os_time_get_nano();
   const uint8_t *p = from;
   bool ok = true;
   while (size) {
      const ssize_t n = pwrite(fd, p, size, at);
      if (n < 0 && errno == EINTR)
         continue;
      if (n <= 0) {
         ok = false;
         break;
      }
      p += n;
      at += n;
      size -= n;
   }
   const uint64_t took = os_time_get_nano() - began;
   __atomic_fetch_add(total_ns, took, __ATOMIC_RELAXED);
   if (eden_storage_wrote)
      eden_storage_wrote("shader_cache", p - (const uint8_t *)from, 1, took);
   if (took >= UINT64_C(100000000))
      __atomic_fetch_add(&eden_batch.slow, 1, __ATOMIC_RELAXED);
   uint64_t longest = __atomic_load_n(&eden_batch.longest_ns, __ATOMIC_RELAXED);
   while (took > longest &&
          !__atomic_compare_exchange_n(&eden_batch.longest_ns, &longest, took, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      ;
   return ok;
}

void
eden_cache_batch_said(unsigned waiting, uint64_t waiting_bytes, unsigned dropped, bool now_too)
{
   static int64_t said_ns;
   const int64_t now = os_time_get_nano();
   int64_t said = __atomic_load_n(&said_ns, __ATOMIC_RELAXED);
   if (!__atomic_load_n(&eden_batch.batches, __ATOMIC_RELAXED) && !dropped)
      return;
   if (!now_too && said && now - said < INT64_C(10000000000))
      return;
   if (!__atomic_compare_exchange_n(&said_ns, &said, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      return;
#define EDEN_N(name) (unsigned long long)__atomic_load_n(&eden_batch.name, __ATOMIC_RELAXED)
   fprintf(stderr, "radv/ps5: shader cache batches: %llu entries (%llu KiB) written in %llu batches; %u waiting (%llu KiB), "
           "%u not kept (16 MiB waiting), %llu batches failed; %llu writes of 100 ms or more, the longest %llu ms; "
           "entries' writes %llu ms, index writes %llu ms; %llu entries with wrong bytes, %llu parts cut back at their opening\n",
           EDEN_N(entries), EDEN_N(bytes) >> 10, EDEN_N(batches), waiting, (unsigned long long)waiting_bytes >> 10,
           dropped, EDEN_N(failed), EDEN_N(slow), EDEN_N(longest_ns) / 1000000,
           EDEN_N(data_ns) / 1000000, EDEN_N(index_ns) / 1000000, EDEN_N(bad), EDEN_N(repaired));
#undef EDEN_N
}

unsigned
eden_cache_item_bytes(uint32_t blob_size)
{
   return sizeof(struct mesa_cache_db_file_entry) + blob_size;
}

uint64_t
eden_cache_item_make(uint8_t *to, const uint8_t *cache_key_160bit, const void *blob, uint32_t blob_size)
{
   struct mesa_cache_db_file_entry entry;
   memcpy(entry.key, cache_key_160bit, sizeof(entry.key));
   entry.crc = util_hash_crc32(blob, blob_size);
   entry.size = blob_size;
   memcpy(to, &entry, sizeof(entry));
   memcpy(to + sizeof(entry), blob, blob_size);
   return to_mesa_cache_db_hash(cache_key_160bit);
}

/* At the opening of an owned part: both files end after the last entry that is whole in both. */
static void
eden_db_repair(struct mesa_cache_db *db)
{
   const size_t head = sizeof(struct mesa_db_file_header), one = sizeof(struct mesa_index_db_file_entry);
   struct stat cache_st, index_st;
   if (fstat(db->lock_fds[0], &cache_st) || fstat(db->lock_fds[1], &index_st) || index_st.st_size < (off_t)head)
      return;
   const size_t bytes = index_st.st_size - head, count = bytes / one;
   struct mesa_index_db_file_entry *const entries = malloc(bytes + 1);
   if (!entries || !eden_pread(db->lock_fds[1], entries, bytes, head)) {
      free(entries);
      return;
   }
   const uint64_t cache_size = cache_st.st_size;
   uint64_t end = head;
   size_t good = 0;
   for (; good < count; good++) {
      const struct mesa_index_db_file_entry *const e = &entries[good];
      if (!e->size || !e->hash || e->cache_db_file_offset < end || e->cache_db_file_offset > cache_size ||
          sizeof(struct mesa_cache_db_file_entry) + (uint64_t)e->size > cache_size - e->cache_db_file_offset)
         break;
      end = e->cache_db_file_offset + sizeof(struct mesa_cache_db_file_entry) + e->size;
   }
   free(entries);
   const off_t index_end = head + good * one;
   if (index_end == index_st.st_size && end == cache_size)
      return;
   /* (the index first: cut off in between, its records still all have their entries) */
   const bool ok = (index_end == index_st.st_size || !ftruncate(db->lock_fds[1], index_end)) &&
                   (end == cache_size || !ftruncate(db->lock_fds[0], end));
   __atomic_fetch_add(&eden_batch.repaired, 1, __ATOMIC_RELAXED);
   fprintf(stderr, "radv/ps5: shader cache: %s cut back to its last whole entry (%zu of %zu records kept, %llu bytes without one cut off)%s\n",
           db->cache.path, good, count, (unsigned long long)(cache_size - end), ok ? "" : ": failed");
}

'''

BATCH = r'''/* ''' + MARK + r''' (tools/patch-radv-cache-batch.py): the writer's side. eden_write_mtx is held
 * over a batch or a compaction (one writer at a time); flock_mtx, the readers' lock, only for the index in memory. */

/* The index file as it is with the access times in memory, plus room for `more` bytes of records; both
 * locks are held. NULL: no memory or no read; the times stay as they are. */
static uint8_t *
eden_index_image(struct mesa_cache_db *db, size_t end, size_t more)
{
   const size_t head = sizeof(struct mesa_db_file_header);
   uint8_t *const image = malloc(end - head + more + 1);
   if (!image || !eden_pread(db->lock_fds[1], image, end - head, head)) {
      free(image);
      return NULL;
   }
   hash_table_foreach(&db->index_db->table, entry) {
      struct mesa_index_db_hash_entry *const h = entry->data;
      if (!h->time_dirty || h->index_db_file_offset < head ||
          h->index_db_file_offset + sizeof(struct mesa_index_db_file_entry) > end)
         continue;
      memcpy(image + (h->index_db_file_offset - head) + offsetof(struct mesa_index_db_file_entry, last_access_time),
             &h->last_access_time, sizeof(h->last_access_time));
      h->time_dirty = false;
   }
   db->dirty_times = 0;
   return image;
}

/* At close and before a compaction (both locks held, or nobody left): the access times in one write. */
static void
eden_db_write_times(struct mesa_cache_db *db)
{
   const size_t head = sizeof(struct mesa_db_file_header);
   struct stat st;
   if (!db->dirty_times || fstat(db->lock_fds[1], &st) || st.st_size < (off_t)head)
      return;
   uint8_t *const image = eden_index_image(db, st.st_size, 0);
   if (image)
      (void)eden_timed_pwrite(db->lock_fds[1], image, st.st_size - head, head, &eden_batch.index_ns);
   free(image);
   db->dirty_times = 0;
}

/* The streams again: what they have read ahead is from before the batches (both locks held). */
static bool
eden_db_reopen(struct mesa_cache_db *db)
{
   mesa_db_close_file(&db->cache);
   mesa_db_close_file(&db->index);
   if (mesa_db_reopen_file(&db->cache) && mesa_db_reopen_file(&db->index))
      return true;
   db->alive = false;
   return false;
}

uint64_t
eden_cache_db_room(struct mesa_cache_db *db)
{
   const uint64_t head = sizeof(struct mesa_db_file_header);
   struct stat st;
   if (!db->alive || fstat(db->lock_fds[0], &st) || (uint64_t)st.st_size < head)
      return 0;
   const uint64_t used = st.st_size - head;
   return used < db->max_cache_size ? db->max_cache_size - used : 0;
}

bool
eden_cache_db_make_room(struct mesa_cache_db *db, uint64_t bytes)
{
   bool ok = false;
   simple_mtx_lock(&db->eden_write_mtx);
   simple_mtx_lock(&db->flock_mtx);
   if (db->alive) {
      eden_db_write_times(db);
      if (eden_db_reopen(db)) {
         ok = mesa_db_compact(db, MAX2((int64_t)bytes, mesa_cache_db_eviction_size(db)), NULL);
         if (!ok) {
            if (db->cache.file && db->index.file)
               mesa_db_zap(db);
            db->alive = false;
         }
      }
   }
   simple_mtx_unlock(&db->flock_mtx);
   simple_mtx_unlock(&db->eden_write_mtx);
   return ok;
}

bool
eden_cache_db_write_batch(struct mesa_cache_db *db, uint8_t *data, struct eden_cache_item *items, unsigned count)
{
   const size_t head = sizeof(struct mesa_db_file_header), one = sizeof(struct mesa_index_db_file_entry);
   struct stat cache_st, index_st;
   struct mesa_index_db_hash_entry **fresh = NULL;
   uint8_t *const base = data + items[0].at;
   uint8_t *image = NULL;
   size_t bytes = 0, image_bytes = 0;
   unsigned kept = 0;
   bool ok = false;

   __atomic_fetch_add(&eden_writes_now, 1, __ATOMIC_RELAXED);
   simple_mtx_lock(&db->eden_write_mtx);
   simple_mtx_lock(&db->flock_mtx);
   if (!db->alive || fstat(db->lock_fds[0], &cache_st) || fstat(db->lock_fds[1], &index_st)) {
      simple_mtx_unlock(&db->flock_mtx);
      goto done;
   }
   struct hash_table_u64 *const batch = _mesa_hash_table_u64_create(NULL); /* the hashes taken so far */
   for (unsigned i = 0; batch && i < count; i++) {
      const uint32_t size = eden_cache_item_bytes(items[i].size);
      struct mesa_index_db_hash_entry *const had = _mesa_hash_table_u64_search(db->index_db, items[i].hash);
      if (had) {
         /* Found with wrong bytes: again, in its place (rare, so under the lock). */
         if (had->bad && had->size == items[i].size && db->alive &&
             eden_timed_pwrite(db->lock_fds[0], data + items[i].at, size, had->cache_db_file_offset, &eden_batch.data_ns) &&
             eden_db_reopen(db))
            had->bad = false;
         continue;
      }
      /* (once a hash: a part's compaction expects one record for each entry in memory) */
      if (_mesa_hash_table_u64_search(batch, items[i].hash))
         continue;
      _mesa_hash_table_u64_insert(batch, items[i].hash, items);
      if (base + bytes != data + items[i].at)
         memmove(base + bytes, data + items[i].at, size);
      items[kept].hash = items[i].hash;
      items[kept].size = items[i].size;
      kept++;
      bytes += size;
   }
   if (batch)
      _mesa_hash_table_u64_destroy(batch);
   const size_t more = kept * one, index_end = index_st.st_size;
   if (kept && db->alive) {
      if (db->dirty_times >= 256)
         image = eden_index_image(db, index_end, more);
      if (image)
         image_bytes = index_end - head;
      else
         image = malloc(more);
      fresh = calloc(kept, sizeof(*fresh));
      for (unsigned i = 0; fresh && i < kept; i++) {
         fresh[i] = rzalloc(db->mem_ctx, struct mesa_index_db_hash_entry);
         if (!fresh[i])
            break;
      }
   }
   simple_mtx_unlock(&db->flock_mtx);
   if (!kept) {
      ok = true;
      goto done;
   }
   if (!image || !fresh || !fresh[kept - 1])
      goto done;

   uint64_t at = cache_st.st_size;
   const uint64_t now = os_time_get_nano();
   for (unsigned i = 0; i < kept; i++) {
      const struct mesa_index_db_file_entry record = {.hash = items[i].hash, .size = items[i].size,
                                                      .last_access_time = now, .cache_db_file_offset = at};
      memcpy(image + image_bytes + i * one, &record, one);
      fresh[i]->cache_db_file_offset = at;
      fresh[i]->index_db_file_offset = index_end + i * one;
      fresh[i]->last_access_time = now;
      fresh[i]->size = items[i].size;
      at += eden_cache_item_bytes(items[i].size);
   }
   /* The entries, then their records: cut off in between, the records in the file all have their entries. */
   if (!eden_timed_pwrite(db->lock_fds[0], base, bytes, cache_st.st_size, &eden_batch.data_ns) ||
       !eden_timed_pwrite(db->lock_fds[1], image, image_bytes + more, index_end - image_bytes, &eden_batch.index_ns)) {
      /* (no room on the storage) */
      if (ftruncate(db->lock_fds[1], index_end) || ftruncate(db->lock_fds[0], cache_st.st_size))
         db->alive = false;
      goto done;
   }
   simple_mtx_lock(&db->flock_mtx);
   if (db->alive) {
      db->index.offset = index_end + more;
      for (unsigned i = 0; i < kept; i++) {
         eden_seen_add(db, items[i].hash);
         _mesa_hash_table_u64_insert(db->index_db, items[i].hash, fresh[i]);
      }
      ok = true;
   }
   simple_mtx_unlock(&db->flock_mtx);
   if (ok) {
      __atomic_fetch_add(&eden_batch.entries, kept, __ATOMIC_RELAXED);
      __atomic_fetch_add(&eden_batch.bytes, bytes, __ATOMIC_RELAXED);
   }

done:
   simple_mtx_unlock(&db->eden_write_mtx);
   __atomic_fetch_sub(&eden_writes_now, 1, __ATOMIC_RELAXED);
   __atomic_fetch_add(&eden_batch.batches, 1, __ATOMIC_RELAXED);
   if (!ok)
      __atomic_fetch_add(&eden_batch.failed, 1, __ATOMIC_RELAXED);
   free(image);
   free(fresh);
   return ok;
}

'''

MULTI = r'''/* ''' + MARK + r''' (tools/patch-radv-cache-batch.py): the entries that wait, and their writer. */
#define EDEN_WAITING_MOST (UINT64_C(16) << 20)

static unsigned
eden_gather_ms(void)
{
   const char *text = getenv("EDEN_CACHE_BATCH_MS");
   const unsigned long ms = text ? strtoul(text, NULL, 10) : 500;
   return MIN2(ms, 5000);
}

static void
eden_write_waiting(struct mesa_cache_db_multipart *db, uint8_t *data, struct eden_cache_item *items, unsigned count)
{
   unsigned tried = 0;
   for (unsigned i = 0; i < count;) {
      const unsigned part = db->last_written_part % db->num_parts;
      if (!mesa_cache_db_multipart_init_part(db, part))
         return;
      uint64_t room = eden_cache_db_room(db->parts[part]);
      unsigned n = 0;
      while (i + n < count && eden_cache_item_bytes(items[i + n].size) <= room)
         room -= eden_cache_item_bytes(items[i + n++].size);
      if (n) {
         (void)eden_cache_db_write_batch(db->parts[part], data, items + i, n);
         i += n;
         tried = 0;
      } else if (++tried < db->num_parts) {
         db->last_written_part = (part + 1) % db->num_parts;
      } else if (tried == db->num_parts) {
         /* Every part is full: the one with the most of what was used least gives half of it up. */
         const unsigned victim = mesa_cache_db_multipart_select_victim_part(db);
         if (!mesa_cache_db_multipart_init_part(db, victim))
            return;
         (void)eden_cache_db_make_room(db->parts[victim], eden_cache_item_bytes(items[i].size));
         db->last_written_part = victim;
      } else {
         i++; /* larger than a part, or no part takes writes any more */
         tried = 0;
      }
   }
}

static bool
eden_batch_entry(struct mesa_cache_db_multipart *db, const uint8_t *key, const void *blob, size_t blob_size)
{
   const uint64_t bytes = (uint64_t)eden_cache_item_bytes(0) + blob_size;
   if (!blob_size)
      return false;
   simple_mtx_lock(&db->eden_mtx);
   if (db->eden_bytes + bytes > EDEN_WAITING_MOST)
      goto not_kept;
   if (db->eden_bytes + bytes > db->eden_data_size) {
      const uint64_t size = MIN2(MAX3(db->eden_data_size * 2, db->eden_bytes + bytes, 65536), EDEN_WAITING_MOST);
      uint8_t *const data = realloc(db->eden_data, size);
      if (!data)
         goto not_kept;
      db->eden_data = data;
      db->eden_data_size = size;
   }
   if (db->eden_count == db->eden_items_size) {
      const unsigned size = MAX2(db->eden_items_size * 2, 64);
      struct eden_cache_item *const items = realloc(db->eden_items, size * sizeof(*items));
      if (!items)
         goto not_kept;
      db->eden_items = items;
      db->eden_items_size = size;
   }
   db->eden_items[db->eden_count++] = (struct eden_cache_item){
      .hash = eden_cache_item_make(db->eden_data + db->eden_bytes, key, blob, blob_size),
      .at = db->eden_bytes, .size = blob_size};
   db->eden_bytes += bytes;
   if (db->eden_writing) {
      simple_mtx_unlock(&db->eden_mtx);
      return true;
   }
   /* Nobody is at it: this thread writes until nothing waits. */
   db->eden_writing = true;
   while (db->eden_count) {
      const bool full = db->eden_bytes > EDEN_WAITING_MOST / 2;
      simple_mtx_unlock(&db->eden_mtx);
      if (!full)
         os_time_sleep((int64_t)eden_gather_ms() * 1000);
      simple_mtx_lock(&db->eden_mtx);
      uint8_t *const data = db->eden_data;
      struct eden_cache_item *const items = db->eden_items;
      const unsigned count = db->eden_count;
      db->eden_data = NULL;
      db->eden_items = NULL;
      db->eden_bytes = db->eden_data_size = 0;
      db->eden_count = db->eden_items_size = 0;
      simple_mtx_unlock(&db->eden_mtx);

      eden_write_waiting(db, data, items, count);
      free(data);
      free(items);

      simple_mtx_lock(&db->eden_mtx);
      const unsigned waiting = db->eden_count, dropped = db->eden_dropped;
      const uint64_t waiting_bytes = db->eden_bytes;
      simple_mtx_unlock(&db->eden_mtx);
      eden_cache_batch_said(waiting, waiting_bytes, dropped, false);
      simple_mtx_lock(&db->eden_mtx);
   }
   db->eden_writing = false;
   simple_mtx_unlock(&db->eden_mtx);
   return true;

not_kept:
   db->eden_dropped++;
   simple_mtx_unlock(&db->eden_mtx);
   return false;
}

'''

READ = '''   if (db->owned && eden_cache_batch_on()) {
      /* Wrong bytes (a write cut off with the power): a miss, and written again in its place. */
      if (hash_entry->bad)
         goto fail;
      if (!mesa_db_seek(db->cache.file, hash_entry->cache_db_file_offset) ||
          !mesa_db_read(db->cache.file, &cache_entry) || cache_entry.size != hash_entry->size)
         goto eden_bad;
      if (memcmp(cache_entry.key, cache_key_160bit, sizeof(cache_entry.key))) {
         /* (another key of the same hash keeps its entry) */
         if (to_mesa_cache_db_hash(cache_entry.key) != hash)
            goto eden_bad;
         goto fail;
      }
      data = malloc(cache_entry.size);
      if (!data)
         goto fail;
      if (!mesa_db_read_data(db->cache.file, data, cache_entry.size) ||
          util_hash_crc32(data, cache_entry.size) != cache_entry.crc)
         goto eden_bad;
      hash_entry->last_access_time = os_time_get_nano();
      if (!hash_entry->time_dirty) {
         hash_entry->time_dirty = true;
         db->dirty_times++;
      }
      mesa_db_unlock(db);
      *size = cache_entry.size;
      return data;
   eden_bad:
      hash_entry->bad = true;
      __atomic_fetch_add(&eden_batch.bad, 1, __ATOMIC_RELAXED);
      goto fail;
   }

'''

READ_AT = '''   if (!mesa_db_seek(db->cache.file, hash_entry->cache_db_file_offset) ||
       !mesa_db_read(db->cache.file, &cache_entry) ||
       !mesa_db_cache_entry_valid(&cache_entry))
      goto fail_fatal;

   if (memcmp(cache_entry.key, cache_key_160bit, sizeof(cache_entry.key)))
      goto fail;

'''

REMOVE_HEAD = '''   struct mesa_cache_db_file_entry cache_entry;
   struct mesa_index_db_hash_entry *hash_entry;

   if (!mesa_db_lock(db))
      return NULL;

   if (!db->alive)
      goto fail;

'''
REMOVE_TAIL = '''   if (!mesa_db_compact(db, 0, hash_entry))
      goto fail_fatal;

   mesa_db_unlock(db);

   return true;

fail_fatal:
   mesa_db_zap(db);
fail:
   mesa_db_unlock(db);

   return false;
'''

edits = {
    'src/util/mesa_cache_db.h': [
        ('#if DETECT_OS_WINDOWS == 0\nbool\nmesa_cache_db_open(',
         DECLS + '#if DETECT_OS_WINDOWS == 0\nbool\nmesa_cache_db_open('),
        ('   simple_mtx_t flock_mtx;\n',
         '   simple_mtx_t flock_mtx;\n   simple_mtx_t eden_write_mtx; /* ' + MARK + ': taken before flock_mtx */\n')],
    'src/util/mesa_cache_db.c': [
        ('#include <fcntl.h>\n', '#include <errno.h>\n#include <fcntl.h>\n'),
        ('   bool time_dirty;\n};\n',
         '   bool time_dirty;\n   bool bad; /* ' + MARK + ': its bytes are not what was written */\n};\n'),
        ('static bool\nmesa_db_update_index(struct mesa_cache_db *db)\n{\n',
         HELPERS + 'static bool\nmesa_db_update_index(struct mesa_cache_db *db)\n{\n'),
        # (time_dirty was never set either)
        ('      hash_entry = ralloc(db->mem_ctx, struct mesa_index_db_hash_entry);\n      if (!hash_entry)\n         break;\n',
         '      hash_entry = rzalloc(db->mem_ctx, struct mesa_index_db_hash_entry);\n      if (!hash_entry)\n         break;\n'),
        ('   hash_entry = ralloc(db->mem_ctx, struct mesa_index_db_hash_entry);\n   if (!hash_entry)\n      goto fail;\n',
         '   hash_entry = rzalloc(db->mem_ctx, struct mesa_index_db_hash_entry);\n   if (!hash_entry)\n      goto fail;\n'),
        ('''   } else {
      db->uuid = db->cache.uuid;
   }
''', '''   } else {
      db->uuid = db->cache.uuid;
      if (!reload && db->owned && eden_cache_batch_on())
         eden_db_repair(db);
   }
'''),
        ('''   if (!compacted_cache || !compacted_index)
      goto cleanup;
''', '''   if (!compacted_cache || !compacted_index)
      goto cleanup;
   if (db->owned && eden_cache_batch_on()) { /* few large writes, not one an entry */
      setvbuf(compacted_cache, NULL, _IOFBF, 4u << 20);
      setvbuf(compacted_index, NULL, _IOFBF, 256u << 10);
   }
'''),
        ('''      if (ftell(db->cache.file) != entries[i]->cache_db_file_offset)
         goto cleanup;
''', '''      if (ftell(db->cache.file) != entries[i]->cache_db_file_offset) {
         /* (bytes without a record, from a write cut off: jumped over) */
         if (!db->owned || !eden_cache_batch_on() ||
             ftell(db->cache.file) > entries[i]->cache_db_file_offset ||
             !mesa_db_seek(db->cache.file, entries[i]->cache_db_file_offset))
            goto cleanup;
         compact = true;
      }
'''),
        ('      db->lock_fds[0] = open(db->cache.path, O_RDONLY | O_CLOEXEC);\n'
         '      db->lock_fds[1] = open(db->index.path, O_RDONLY | O_CLOEXEC);\n',
         '      /* (O_RDWR: the batches are written through them) */\n'
         '      db->lock_fds[0] = open(db->cache.path, O_RDWR | O_CLOEXEC);\n'
         '      db->lock_fds[1] = open(db->index.path, O_RDWR | O_CLOEXEC);\n'),
        ('   simple_mtx_init(&db->flock_mtx, mtx_plain);\n',
         '   simple_mtx_init(&db->flock_mtx, mtx_plain);\n   simple_mtx_init(&db->eden_write_mtx, mtx_plain);\n'),
        ('destroy_mtx:\n   simple_mtx_destroy(&db->flock_mtx);\n',
         'destroy_mtx:\n   simple_mtx_destroy(&db->flock_mtx);\n   simple_mtx_destroy(&db->eden_write_mtx);\n'),
        ('''      simple_mtx_lock(&db->flock_mtx);
      mesa_db_write_times(db);
''', '''      simple_mtx_lock(&db->flock_mtx);
      if (eden_cache_batch_on())
         eden_db_write_times(db);
      mesa_db_write_times(db);
'''),
        ('   _mesa_hash_table_u64_destroy(db->index_db);\n   simple_mtx_destroy(&db->flock_mtx);\n   ralloc_free(db->mem_ctx);\n',
         '   _mesa_hash_table_u64_destroy(db->index_db);\n   simple_mtx_destroy(&db->flock_mtx);\n'
         '   simple_mtx_destroy(&db->eden_write_mtx);\n   ralloc_free(db->mem_ctx);\n'),
        (READ_AT + '   data = malloc(cache_entry.size);\n', READ + READ_AT + '   data = malloc(cache_entry.size);\n'),
        ('bool\nmesa_cache_db_entry_remove(', BATCH + 'bool\nmesa_cache_db_entry_remove('),
        (REMOVE_HEAD, REMOVE_HEAD.replace('''   if (!mesa_db_lock(db))
      return NULL;
''', '''   simple_mtx_lock(&db->eden_write_mtx); /* (no batch meanwhile) */
   if (!mesa_db_lock(db)) {
      simple_mtx_unlock(&db->eden_write_mtx);
      return NULL;
   }
''') + '''   if (db->owned && eden_cache_batch_on()) {
      eden_db_write_times(db);
      if (!eden_db_reopen(db))
         goto fail;
   }

'''),
        (REMOVE_TAIL, REMOVE_TAIL.replace('   mesa_db_unlock(db);\n',
                                          '   mesa_db_unlock(db);\n   simple_mtx_unlock(&db->eden_write_mtx);\n')),
    ],
    'src/util/mesa_cache_db_multipart.h': [
        ('   bool exclusive;\n};\n', '''   bool exclusive;
   /* ''' + MARK + ''' (tools/patch-radv-cache-batch.py): the entries that wait, one after
    * another as they go to the file; under eden_mtx. */
   simple_mtx_t eden_mtx;
   uint8_t *eden_data;
   struct eden_cache_item *eden_items;
   uint64_t eden_bytes, eden_data_size;
   unsigned eden_count, eden_items_size, eden_dropped;
   bool eden_writing;
};
''')],
    'src/util/mesa_cache_db_multipart.c': [
        ('#include "u_debug.h"\n', '#include "u_debug.h"\n#include "macros.h"\n#include "os_time.h"\n'),
        ('   simple_mtx_init(&db->lock, mtx_plain);\n',
         '''   simple_mtx_init(&db->lock, mtx_plain);
   simple_mtx_init(&db->eden_mtx, mtx_plain);
   db->eden_data = NULL;
   db->eden_items = NULL;
   db->eden_bytes = db->eden_data_size = 0;
   db->eden_count = db->eden_items_size = db->eden_dropped = 0;
   db->eden_writing = false;
'''),
        ('mesa_cache_db_multipart_close(struct mesa_cache_db_multipart *db)\n{\n',
         'mesa_cache_db_multipart_close(struct mesa_cache_db_multipart *db)\n{\n'
         '#if !DETECT_OS_WINDOWS\n   if (db->exclusive && eden_cache_batch_on())\n'
         '      eden_cache_batch_said(db->eden_count, db->eden_bytes, db->eden_dropped, true);\n#endif\n'),
        ('   simple_mtx_destroy(&db->lock);\n',
         '   simple_mtx_destroy(&db->lock);\n   simple_mtx_destroy(&db->eden_mtx);\n'
         '   free(db->eden_data);\n   free(db->eden_items);\n'),
        ('bool\nmesa_cache_db_multipart_entry_write(',
         '#if !DETECT_OS_WINDOWS\n' + MULTI + '#endif\n\nbool\nmesa_cache_db_multipart_entry_write('),
        ('   unsigned last_written_part = db->last_written_part;\n   int wpart = -1;\n',
         '#if !DETECT_OS_WINDOWS\n   if (db->exclusive && eden_cache_batch_on())\n'
         '      return eden_batch_entry(db, cache_key_160bit, blob, blob_size);\n#endif\n'
         '   unsigned last_written_part = db->last_written_part;\n   int wpart = -1;\n'),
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
print('RADV: the disk cache is written in batches (EDEN_CACHE_BATCH)')
