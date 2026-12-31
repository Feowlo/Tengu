#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Mesa's 26.2 stable fixes (26.2.1 to 26.2.8) in the PS5 driver.

The pinned PS5_Mesa is Mesa 26.2.0 with the PS5 port on top; upstream has since released eight
stable updates of 26.2, 128 of their 1,034 fixes in RADV, ACO and the AMD common code (shader
miscompiles, a vertex prolog register, descriptor update templates' immutable samplers, empty
indirect draws, HiZ/DCC/binning, the mesh shader user SGPRs of MR 45092, ...).
tools/radv-mesa-26.2.8-stable.patch is `git diff` of the pinned commit against a merge of the
mesa-26.2.8 tag into it (three files conflicted, resolved keeping both sides: the PS5 key bits
mesh_draw_records and task_emulation next to force_exact_glsl_fma, its geometry-shader compute
draws ahead of radv_before_draw's new indirect draw count, and radv_emit_rendering_area next to
radv_cmd_buffer_begin_rendering), limited to src/amd, src/compiler, src/vulkan, src/util and
include. Applied after patch-radv-wsi.py, which writes some of these files from the pinned
checkout, and before the other patches. Patches the build export, never the Mesa checkout.
"""
from pathlib import Path
import hashlib
import re
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
patch = root / 'tools/radv-mesa-26.2.8-stable.patch'
fingerprint = hashlib.sha256(Path(__file__).read_bytes() + patch.read_bytes()).hexdigest()
if sys.argv[1:2] == ['--check']:
    stamp = Path(sys.argv[2])
    raise SystemExit(0 if stamp.is_file() and stamp.read_text().strip() == fingerprint else 1)
if sys.argv[1:2] == ['--digest']:
    print(fingerprint)
    raise SystemExit(0)
source = (Path(sys.argv[1]) if len(sys.argv) > 1 else
          root.parent / 'mihawk-vulkan-review/.deps/work/radv-src')
marker = source / '.eden-mesa-stable'
if marker.is_file() and marker.read_text().strip() == fingerprint:
    print('RADV Mesa 26.2.8 stable fixes: already applied')
    raise SystemExit(0)

# Files of the patch the export does not have (parts of Mesa it leaves out) are skipped; a new
# file goes where its folder exists.
text = patch.read_text()
excluded = []
for path in re.findall(r'^diff --git a/(\S+) b/\S+$', text, re.M):
    target = source / path
    if not target.exists() and not target.parent.is_dir():
        excluded.append(path)
command = ['git', 'apply', '--whitespace=nowarn', *(f'--exclude={p}' for p in excluded), str(patch)]
# The export lies inside the PS5_Vulkan checkout: git apply must not take that for its repository
# (it would read the paths from the checkout's root).
import os
environment = dict(os.environ, GIT_CEILING_DIRECTORIES=str(source.resolve().parent))
result = subprocess.run(command, cwd=source, capture_output=True, text=True, env=environment)
if result.returncode != 0:
    raise SystemExit(f'RADV Mesa 26.2.8 stable fixes did not apply:\n{result.stderr[-4000:]}')
marker.write_text(fingerprint + '\n')
print(f'RADV Mesa 26.2.8 stable fixes applied ({len(excluded)} files of the patch not in the export)')
