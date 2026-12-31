#!/usr/bin/env python3
"""Host check of headless/clashes.h (what can be on together): headless/clashes_check.cpp."""
from pathlib import Path
import os, subprocess, sys, tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import libarchive_host

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as temporary:
    where = Path(temporary)
    (where / 'mods').mkdir()
    flags, zstd = libarchive_host.zstd(where)
    subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++20', '-O1', '-pthread', '-Wall', '-Wextra', '-I', str(root / 'headless'),
                    str(root / 'headless' / 'clashes_check.cpp'), *flags, *zstd, '-o', str(where / 'check')], check=True)
    subprocess.run([str(where / 'check'), str(where / 'mods')], check=True)
