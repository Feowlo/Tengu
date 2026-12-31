#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The pipeline cache's data handed out object by object, not as one buffer.

vkGetPipelineCacheData fills one buffer the size of the whole cache (93 MiB in a racing game,
asked with a quarter more room: 116 MiB). The PS5's memory pool is nearly always full, so the
replay's periodic save (vka_pso.c save_now, every 300 s) could not have that block in one piece:
the heap took it in pieces from what the game and the driver need, and frames slowed down at each
save. radv_ps5_eden_pcache_stream gives the same bytes to a callback, one cache object at a time
from one small buffer it uses again (as large as the largest object), so the app writes them to
the file as they come.

The bytes are those of vk_common_GetPipelineCacheData: the same blob calls in the same order. Each
object's entry is made in a blob that starts at the entry's file offset modulo
VK_PIPELINE_CACHE_BLOB_ALIGN (8), so every alignment the blob functions and the objects'
serializers make (4 and 8 bytes) pads as it does at the real offset. The object count, known only
at the end, is written last at its offset (the callback takes offsets). An object that does not
serialize is left out, as there. Patches the build export, never the Mesa checkout.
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
MARK = 'EglantinePS5 pipeline cache stream'
relative = 'src/vulkan/runtime/vk_pipeline_cache.c'
# What the stream copies, call for call: if vk_common_GetPipelineCacheData changes, so must it.
mirrored = '''   blob_write_bytes(&blob, &cache->header, sizeof(cache->header));

   uint32_t count = 0;
   intptr_t count_offset = blob_reserve_uint32(&blob);
   if (count_offset < 0) {
      *pDataSize = 0;
      blob_finish(&blob);
      return VK_INCOMPLETE;
   }

   vk_pipeline_cache_lock(cache);

   VkResult result = VK_SUCCESS;
   if (cache->object_cache != NULL) {
      set_foreach(cache->object_cache, entry) {
         struct vk_pipeline_cache_object *object = (void *)entry->key;

         if (object->ops->serialize == NULL)
            continue;

         size_t blob_size_save = blob.size;

         int32_t type = find_type_for_ops(device->physical, object->ops);
         blob_write_uint32(&blob, type);
         blob_write_uint32(&blob, object->key_size);
         intptr_t data_size_resv = blob_reserve_uint32(&blob);
         blob_write_bytes(&blob, object->key_data, object->key_size);

         if (!blob_align(&blob, VK_PIPELINE_CACHE_BLOB_ALIGN)) {
            result = VK_INCOMPLETE;
            break;
         }

         uint32_t data_size;
         if (!vk_pipeline_cache_object_serialize(cache, object,
                                                 &blob, &data_size)) {
            blob.size = blob_size_save;
            if (blob.out_of_memory) {
               result = VK_INCOMPLETE;
               break;
            }

            /* Failed for some other reason; keep going */
            continue;
         }

         /* vk_pipeline_cache_object_serialize should have failed */
         assert(!blob.out_of_memory);

         assert(data_size_resv >= 0);
         blob_overwrite_uint32(&blob, data_size_resv, data_size);

         count++;
      }
   }

   vk_pipeline_cache_unlock(cache);

   blob_overwrite_uint32(&blob, count_offset, count);

   *pDataSize = blob.size;

   blob_finish(&blob);

   return result;
}
'''
old = '''VKAPI_ATTR VkResult VKAPI_CALL
vk_common_MergePipelineCaches(VkDevice _device,'''
new = '''/* ''' + MARK + ''' (tools/patch-radv-pcache-stream.py): the bytes of
 * vk_common_GetPipelineCacheData given to sink(ctx, offset, data, size) (0 = taken), an object at
 * a time: offsets rise without gaps from 0, then the object count is written once more at its
 * offset. One buffer is used again for every object. The cache stays locked meanwhile, as there.
 * stats: the bytes, the objects, the buffer's final size. VK_ERROR_UNKNOWN: the sink refused;
 * VK_ERROR_OUT_OF_HOST_MEMORY: no buffer for an object. What the sink has by then is not a cache. */
VkResult radv_ps5_eden_pcache_stream(VkDevice _device, VkPipelineCache pipelineCache,
                                     int (*sink)(void *ctx, uint64_t offset, const void *data, size_t size),
                                     void *ctx, uint64_t stats[3]);

VkResult
radv_ps5_eden_pcache_stream(VkDevice _device, VkPipelineCache pipelineCache,
                            int (*sink)(void *ctx, uint64_t offset, const void *data, size_t size),
                            void *ctx, uint64_t stats[3])
{
   VK_FROM_HANDLE(vk_device, device, _device);
   VK_FROM_HANDLE(vk_pipeline_cache, cache, pipelineCache);

   stats[0] = stats[1] = stats[2] = 0;

   /* The header and the count's place, laid out by the same calls. */
   uint8_t head[sizeof(cache->header) + 2 * sizeof(uint32_t)] = {0};
   struct blob blob;
   blob_init_fixed(&blob, head, sizeof(head));

   blob_write_bytes(&blob, &cache->header, sizeof(cache->header));

   uint32_t count = 0;
   intptr_t count_offset = blob_reserve_uint32(&blob);
   if (count_offset < 0)
      return VK_ERROR_UNKNOWN;
   if (sink(ctx, 0, head, blob.size))
      return VK_ERROR_UNKNOWN;
   uint64_t offset = blob.size;

   /* An entry's blob: it starts at the entry's offset modulo the alignment (lead), so the blob
    * functions pad as they do at the real offset. Room for the lead first: a growing blob
    * expects its size within its allocation. */
   blob_init(&blob);
   if (blob_reserve_bytes(&blob, VK_PIPELINE_CACHE_BLOB_ALIGN) < 0) {
      blob_finish(&blob);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   vk_pipeline_cache_lock(cache);

   VkResult result = VK_SUCCESS;
   if (cache->object_cache != NULL) {
      set_foreach(cache->object_cache, entry) {
         struct vk_pipeline_cache_object *object = (void *)entry->key;

         if (object->ops->serialize == NULL)
            continue;

         const size_t lead = offset % VK_PIPELINE_CACHE_BLOB_ALIGN;
         blob.size = lead;

         int32_t type = find_type_for_ops(device->physical, object->ops);
         blob_write_uint32(&blob, type);
         blob_write_uint32(&blob, object->key_size);
         intptr_t data_size_resv = blob_reserve_uint32(&blob);
         blob_write_bytes(&blob, object->key_data, object->key_size);

         if (!blob_align(&blob, VK_PIPELINE_CACHE_BLOB_ALIGN)) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
         }

         uint32_t data_size;
         if (!vk_pipeline_cache_object_serialize(cache, object,
                                                 &blob, &data_size)) {
            if (blob.out_of_memory) {
               result = VK_ERROR_OUT_OF_HOST_MEMORY;
               break;
            }

            /* Failed for some other reason; keep going (nothing of it was given out) */
            continue;
         }

         if (blob.out_of_memory || data_size_resv < 0) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
         }
         blob_overwrite_uint32(&blob, data_size_resv, data_size);

         if (sink(ctx, offset, blob.data + lead, blob.size - lead)) {
            result = VK_ERROR_UNKNOWN;
            break;
         }
         offset += blob.size - lead;

         count++;
      }
   }

   vk_pipeline_cache_unlock(cache);

   if (result == VK_SUCCESS && sink(ctx, (uint64_t)count_offset, &count, sizeof(count)))
      result = VK_ERROR_UNKNOWN;

   stats[0] = offset;
   stats[1] = count;
   stats[2] = blob.allocated;

   blob_finish(&blob);

   return result;
}

''' + old
path = source / relative
text = path.read_text()
if MARK not in text:
    if text.count(mirrored) != 1:
        raise SystemExit(f'{relative}: vk_common_GetPipelineCacheData changed ({text.count(mirrored)}x): the stream copies it')
    if text.count(old) != 1:
        raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x)')
    path.write_text(text.replace(old, new))
print('RADV: the pipeline cache streams to a callback (radv_ps5_eden_pcache_stream)')
