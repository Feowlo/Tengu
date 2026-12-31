#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A shader the driver has no memory for fails its pipeline, and is never stored as a finished one.

radv_shader_create answers NULL when the shader's code finds no GPU memory. The compute path used the
NULL (radv_shader_need_indirect_descriptors read address 0x10a), after radv_pipeline_cache_insert had
stored the pipeline with no shader in it, in Mesa's disk cache too. Every later start then found that
entry and read the shader behind the end of an empty list: one moment without memory ended the game
at each start from then on (2026-12-30).

- Compute and graphics pipelines whose shader could not be made answer VK_ERROR_OUT_OF_DEVICE_MEMORY
  and are not put into the cache. The caller destroys what was made and may ask again.
- A stored pipeline with no shader in it counts as not stored: it is compiled again.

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
MARK = 'EglantinePS5 no memory'

edits = {
    'src/amd/vulkan/radv_pipeline_compute.c': [(
        '''   if (!skip_shaders_cache) {
      radv_pipeline_cache_insert(device, cache, &pipeline->base);
   }

   free(cs_binary);
   if (radv_can_dump_shader_stats(&device->compiler_info, cs_stage.nir)) {
''',
        '''   /* ''' + MARK + ''' (tools/patch-radv-no-memory.py): no shader, no pipeline, and nothing stored. */
   if (!pipeline->base.shaders[MESA_SHADER_COMPUTE])
      result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   else if (!skip_shaders_cache) {
      radv_pipeline_cache_insert(device, cache, &pipeline->base);
   }

   free(cs_binary);
   if (result == VK_SUCCESS && radv_can_dump_shader_stats(&device->compiler_info, cs_stage.nir)) {
''')],
    'src/amd/vulkan/radv_pipeline_graphics.c': [(
        '''                                &pipeline->base.gs_copy_shader, gs_copy_binary, &gs_copy_debug);

   if (gs_compute.used) {
''',
        '''                                &pipeline->base.gs_copy_shader, gs_copy_binary, &gs_copy_debug);
   /* ''' + MARK + ''' (tools/patch-radv-no-memory.py): a missing shader fails the pipeline, and nothing is stored. */
   for (int i = 0; i < MESA_VULKAN_SHADER_STAGES; ++i) {
      if (binaries[i] && !pipeline->base.shaders[i])
         result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   if (gs_copy_binary && !pipeline->base.gs_copy_shader)
      result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   if (result != VK_SUCCESS)
      skip_shaders_cache = true;

   if (gs_compute.used) {
''')],
    'src/amd/vulkan/radv_pipeline_cache.c': [(
        '''   assert(pipeline_obj->num_shaders == 1);
   pipeline->base.shaders[MESA_SHADER_COMPUTE] = radv_shader_ref(pipeline_obj->shaders[0]);
''',
        '''   /* ''' + MARK + ''' (tools/patch-radv-no-memory.py): stored with no shader in it: not stored. */
   if (pipeline_obj->num_shaders != 1) {
      vk_pipeline_cache_object_unref(&device->vk, &pipeline_obj->base);
      return false;
   }
   pipeline->base.shaders[MESA_SHADER_COMPUTE] = radv_shader_ref(pipeline_obj->shaders[0]);
''')],
}

for relative, replacements in edits.items():
    path = source / relative
    text = path.read_text()
    if MARK in text:
        continue
    for old, new in replacements:
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x): {old.splitlines()[0]!r}')
        text = text.replace(old, new)
    path.write_text(text)
print('RADV: a shader without memory fails its pipeline and is never stored as a finished one')
