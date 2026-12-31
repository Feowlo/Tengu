#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The checks that read .nup files with the emulator's own reader, without the rest of it: its reader and file layer are
built for this PC and linked with the check. Needs CPM_SOURCE_CACHE (tools/run-checks sets it).

  check-nup-versions.py <headless check>.cpp <work folder> [<more>.cpp in headless/]

With more: its readers of packages (.nsp, .xci, the NCAs in them) too."""
from pathlib import Path
import os, subprocess, sys, tempfile

import libarchive_host

root = Path(__file__).resolve().parents[1]
src = root / 'Eglantine' / 'src'
UNITS = ('core/file_sys/nup_container.cpp', 'core/file_sys/nup_blocks.cpp', 'core/file_sys/program_metadata.cpp',
         'core/file_sys/romfs.cpp', 'core/file_sys/fsmitm_romfsbuild.cpp', 'core/file_sys/vfs/vfs.cpp',
         'core/file_sys/vfs/vfs_vector.cpp', 'core/file_sys/vfs/vfs_offset.cpp', 'core/file_sys/vfs/vfs_concat.cpp',
         'core/file_sys/vfs/vfs_cached.cpp', 'common/hex_util.cpp', 'common/string_util.cpp', 'common/fs/path_util.cpp',
         'common/fs/file.cpp', 'common/fs/fs.cpp', 'common/fs/fs_util.cpp', 'common/fs/cache_use.cpp', 'common/settings.cpp',
         'common/settings_common.cpp', 'common/thread.cpp', 'common/cityhash.cpp', 'common/error.cpp',
         'core/file_sys/ips_layer.cpp')
PACKAGES = ('core/file_sys/*.cpp', 'core/file_sys/fssystem/*.cpp', 'core/file_sys/vfs/*.cpp', 'core/crypto/*.cpp',
            'common/lz4_compression.cpp', 'common/zstd_compression.cpp')


def main():
    check, work = root / 'headless' / sys.argv[1], Path(sys.argv[2])
    more_units = [root / 'headless' / name for name in sys.argv[3:]]
    reader = {src / unit for unit in UNITS}
    if more_units:
        reader |= {path for pattern in PACKAGES for path in src.glob(pattern)}
    cache = Path(os.environ['CPM_SOURCE_CACHE'])
    # One folder per package and version, its headers in include/ or at the top.
    headers = [str(path) for package in sorted(cache.iterdir()) for version in sorted(package.iterdir())
               for path in [p for p in (version / 'include', version) if p.is_dir()][:1]]
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        # Boost keeps a folder per library: seen here as one (that many paths do not fit).
        boost = tmp / 'boost'
        for part in sorted(cache.glob('boost/*/libs/**/include')):
            for folder, _, names in os.walk(part):
                there = boost / Path(folder).relative_to(part)
                there.mkdir(parents=True, exist_ok=True)
                for name in names:
                    if not (there / name).exists():
                        os.symlink(os.path.join(folder, name), there / name)
        flags = ['-std=c++20', '-O1', '-g', '-w', '-fno-rtti', '-ffunction-sections', '-fdata-sections', '-I', str(root / 'headless'),
                 '-I', str(root), '-I', str(src), '-isystem', str(boost)]
        for path in headers:
            flags += ['-isystem', path]
        more, zstd = libarchive_host.zstd(tmp)
        flags += more
        # The log is not part of the check.
        silent = tmp / 'log.cpp'
        silent.write_text('\n'.join([
            '#include "common/logging.h"', 'namespace Common::Log {',
            'void FmtLogMessageImpl(Class, Level, const char*, unsigned int, const char*, fmt::string_view,',
            '                       const fmt::format_args&) {}', '}', 'void AssertFailSoftImpl() {}',
            'void AssertFatalImpl() { __builtin_trap(); }', '']), encoding='utf-8')
        units = [check, silent, *more_units, *sorted(reader), sorted(cache.glob('fmt/*/src/format.cc'))[-1]]
        jobs, objects = [], []
        for unit in units:
            objects.append(str(tmp / f'{len(objects)}.o'))
            jobs.append(subprocess.Popen(['c++', *flags, '-c', str(unit), '-o', objects[-1]]))
            if len(jobs) >= 3 and jobs.pop(0).wait():
                sys.exit(f'{check.name}: a source file does not compile')
        if any([job.wait() for job in jobs]):
            sys.exit(f'{check.name}: a source file does not compile')
        subprocess.run(['cc', '-O1', '-c', str(root / 'headless/update_check/self_update_sha256.c'), '-o', str(tmp / 'sha.o')], check=True)
        exe = tmp / 'check'
        subprocess.run(['c++', '-Wl,--gc-sections', *objects, str(tmp / 'sha.o'), *zstd, *(['-l:libz.so.1', '-l:liblz4.so.1'] if more_units else []), '-lcrypto', '-pthread', '-o', str(exe)], check=True)
        work.mkdir(parents=True, exist_ok=True)
        subprocess.run([str(exe), str(work)], check=True)


main()
