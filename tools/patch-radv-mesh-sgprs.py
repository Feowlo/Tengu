#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A mesh shader bound after a vertex shader no longer inherits its draw parameter user SGPRs.

Mesa MR 45092 ("radv: Clear stale vertex user SGPR state when binding mesh shaders", in 26.2.5).
radv_bind_pre_rast_shader set the location of the base vertex / start instance / draw id user
SGPRs only for a shader that has them, so a mesh shader without them kept the previous vertex
shader's: the next draws wrote draw parameters over whatever the mesh shader keeps in those
registers. The emulator's workaround (has_broken_mesh_user_sgprs: native mesh shaders read the
grid size, so they declare the SGPRs) covered the mesh shaders it compiles; the PS5 driver's own
mesh work (its task shader emulation and mesh draw records, radv_task_emulated) binds mesh shaders
the workaround never sees. A racing game, which mixes vertex and task/mesh pipelines, stopped
the GPU ~30 s in on every run; with mesh shaders off (RADV_DEBUG=nomeshshader) it ran on.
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
MARK = 'EglantinePS5 mesh user SGPRs'

edits = {
    'src/amd/vulkan/radv_cmd_buffer.c': [
        ('''      /* Re-emit some vertex states because the SGPR idx can be different. */
      cmd_buffer->state.last_first_instance = -1;
      cmd_buffer->state.last_vertex_offset_valid = false;
      cmd_buffer->state.last_drawid = -1;
   }
''', '''      /* Re-emit some vertex states because the SGPR idx can be different. */
      cmd_buffer->state.last_first_instance = -1;
      cmd_buffer->state.last_vertex_offset_valid = false;
      cmd_buffer->state.last_drawid = -1;
   } else if (shader->info.stage == MESA_SHADER_MESH) {
      /* ''' + MARK + ''' (tools/patch-radv-mesh-sgprs.py, Mesa MR 45092): no draw
       * parameters go to the previous vertex shader's user SGPRs. */
      cmd_buffer->state.vtx_base_sgpr = 0;
      cmd_buffer->state.vtx_emit_num = 0;
      cmd_buffer->state.uses_drawid = false;
      cmd_buffer->state.uses_baseinstance = false;
   }
'''),
    ],
}

for relative, pairs in edits.items():
    path = source / relative
    text = path.read_text()
    if MARK in text:
        continue
    # Mesa 26.2.5 and later have it (patch-radv-stable.py applies 26.2.8 first).
    if 'MESA_SHADER_MESH) {\n      cmd_buffer->state.vtx_base_sgpr = 0;' in text:
        print('RADV mesh user SGPRs: already in this Mesa (26.2.5+)')
        continue
    for old, new in pairs:
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x): {old.splitlines()[0]!r}')
        text = text.replace(old, new)
    path.write_text(text)
print('RADV mesh user SGPRs: a mesh shader binding clears the vertex shader\'s draw parameter SGPRs')
