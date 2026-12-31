#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The driver's shader cache identity from what the driver is built from, not from the app.

RADV names its compiled pipelines' cache (the on-disk cache in the data folder's cache) after the
build ID of the binary its code is in (disk_cache_get_function_identifier). The PS5 driver is linked
into eboot.bin, so every app build, even one that changed nothing in the driver, started with an
empty driver cache: every pipeline compiled again the first time it was used (multi-second stalls in
the first race after each update). The identity is now a digest of the pinned Mesa revision and
every tools/patch-radv-*.py and driver patch: a change to the driver still starts a new cache.
Patch the build export, never the Mesa source checkout.
"""
import hashlib
import json
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
fingerprint = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()


def driver_identity() -> str:
    digest = hashlib.sha256()
    deps = json.loads((root / 'tools/deps.json').read_text())
    for item in deps['items']:
        if item['name'] in ('ps5-mesa', 'ps5-vulkan-tools'):
            digest.update(f"{item['name']}={item['commit']}\n".encode())
    inputs = sorted(root.glob('tools/patch-radv-*.py')) + sorted(root.glob('tools/radv-*.patch')) + [
        root / 'tools/build-radv-dependencies.sh', root / 'tools/isolate-radv.py']
    for path in inputs:
        if path.is_file():
            digest.update(path.name.encode() + b'\n' + path.read_bytes())
    return digest.hexdigest()[:32]


if sys.argv[1:2] == ['--check']:
    stamp = Path(sys.argv[2])
    raise SystemExit(0 if stamp.is_file() and stamp.read_text().strip() == fingerprint else 1)
if sys.argv[1:2] == ['--digest']:
    print(fingerprint)
    raise SystemExit(0)

source = (Path(sys.argv[1]) if len(sys.argv) > 1 else
          root.parent / 'mihawk-vulkan-review/.deps/work/radv-src')
path = source / 'src/amd/vulkan/radv_physical_device.c'
text = path.read_text()
old = '''   if (!disk_cache_get_function_identifier(radv_device_get_cache_uuid, &ctx))
      return -1;'''
marker = 'EglantinePS5 driver cache identity'
if marker in text:
    print('patch-radv-cache-id: already applied')
    raise SystemExit(0)
assert text.count(old) == 1, 'radv_device_get_cache_uuid changed upstream'
new = f'''   /* {marker} (tools/patch-radv-cache-id.py): the driver's build inputs, not the
    * build ID of eboot.bin it is linked into, so app-only updates keep the compiled pipelines. */
#if defined(__PROSPERO__)
   {{
      static const char eden_driver_identity[] = "eden-radv-{driver_identity()}";
      _mesa_blake3_update(&ctx, eden_driver_identity, sizeof(eden_driver_identity) - 1);
   }}
#else
{old}
#endif'''
path.write_text(text.replace(old, new))
print('patch-radv-cache-id: applied')
