#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A draw with no vertex-stage shader bound is skipped and named, not run into a null shader.

a racing game's race on the NVN direct renderer ended in radv_get_vgt_shader_key (a null
shader read at 0x199, the encoder thread) about one run in three, with memory to spare and a
graphics pipeline bound in the command buffer (the replay's own check never fired). RADV had no
vertex, tessellation, geometry or mesh shader in the command buffer's state at that draw. The draw
is skipped (radv_before_draw returns false, as for an empty one) and the first 16 are written to
stderr with what was bound, so the cause can be found. Patches the build export, never the Mesa
checkout.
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
MARK = 'EglantinePS5 no vgt'
relative = 'src/amd/vulkan/radv_cmd_buffer.c'
old = '''   if (cmd_buffer->state.dirty & RADV_CMD_DIRTY_GRAPHICS_SHADERS) {
      radv_bind_graphics_shaders(cmd_buffer);
   }

   /* This is the optimal packet order:'''
new = '''   if (cmd_buffer->state.dirty & RADV_CMD_DIRTY_GRAPHICS_SHADERS) {
      radv_bind_graphics_shaders(cmd_buffer);
   }

   /* ''' + MARK + ''' (tools/patch-radv-no-vgt.py): no vertex-stage shader bound */
   if (unlikely(!cmd_buffer->state.shaders[MESA_SHADER_VERTEX] && !cmd_buffer->state.shaders[MESA_SHADER_TESS_EVAL] &&
                !cmd_buffer->state.shaders[MESA_SHADER_GEOMETRY] && !cmd_buffer->state.shaders[MESA_SHADER_MESH])) {
      static int told;
      if (told < 16) {
         told++;
         fprintf(stderr,
                 "EDEN_RADV_NO_VGT draw skipped (%d): cmd %p pipeline %p fs %p last_vgt %p dirty %#llx count %u indirect %d\\n",
                 told, (void *)cmd_buffer, (void *)cmd_buffer->state.graphics_pipeline,
                 (void *)cmd_buffer->state.shaders[MESA_SHADER_FRAGMENT], (void *)cmd_buffer->state.last_vgt_shader,
                 (unsigned long long)cmd_buffer->state.dirty, info->count, info->indirect_va != 0);
      }
      return false;
   }

   /* This is the optimal packet order:'''
path = source / relative
text = path.read_text()
if MARK not in text:
    if text.count(old) != 1:
        raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x)')
    path.write_text(text.replace(old, new))
print('RADV: a draw with no vertex-stage shader bound is skipped and named (EDEN_RADV_NO_VGT)')
