#!/usr/bin/env python3
"""Host check of what a stopped app left (headless/leftovers.h): killed at each step of a download
and an install, started again, the folder tree compared. NLOHMANN_INCLUDE names a folder holding
nlohmann/json.hpp when the compiler has none of its own."""
from pathlib import Path
import os, subprocess, sys, tempfile, zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import libarchive_host

root = Path(__file__).resolve().parents[1]


def make(path, files):
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as archive:
        for name, data in files.items():
            archive.writestr(name, data)


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    zips, work, obj = tmp / 'zips', tmp / 'work', tmp / 'obj'
    for folder in (zips, work, obj):
        folder.mkdir()
    make(zips / 'first.zip', {'Blue/romfs/a.bin': 'blue one', 'Red/romfs/a.bin': 'red one'})
    make(zips / 'second.zip', {'Blue/romfs/a.bin': 'blue two', 'Green/romfs/a.bin': 'green two'})
    include = os.environ.get('NLOHMANN_INCLUDE')
    miniz = root / 'third_party' / 'miniz'
    objects = []
    for part in ('miniz', 'miniz_tdef', 'miniz_tinfl', 'miniz_zip'):
        objects.append(str(obj / f'{part}.o'))
        subprocess.run(['cc', '-O1', '-w', '-I', str(miniz), '-c', str(miniz / f'{part}.c'), '-o', objects[-1]], check=True)
    flags, archive = libarchive_host.build(obj)
    exe = obj / 'leftovers'
    subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers', '-pthread',
                    '-fsanitize=address,undefined', '-I', str(root / 'headless'), '-isystem', str(miniz),
                    *(['-isystem', include] if include else []), str(root / 'headless' / 'leftovers_check.cpp'),
                    *flags, *objects, *archive, '-o', str(exe)], check=True)
    subprocess.run([str(exe), str(work), str(zips)], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    print('leftovers: a stop at each step, then a start: the expected tree PASS')
