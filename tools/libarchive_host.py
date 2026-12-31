"""third_party/libarchive built for a host test. The headers of liblzma and zstd are taken from
the system, or from the folder HOST_COMPRESSION_HEADERS names (the dependency prefix's include/)."""
from pathlib import Path
import os, shutil, subprocess

root = Path(__file__).resolve().parents[1]


def headers(obj):
    """An include folder with the headers the system lacks."""
    shim = obj / 'compression-include'
    shim.mkdir(exist_ok=True)
    extra = os.environ.get('HOST_COMPRESSION_HEADERS')
    for name in ('lzma.h', 'lzma', 'zstd.h', 'zstd_errors.h'):
        if extra and not (Path('/usr/include') / name).exists():
            there = Path(extra) / name
            (shutil.copytree if there.is_dir() else shutil.copy)(there, shim / name)
    return shim


def library(name, soname):
    linkable = any(Path(folder, f'lib{name}.so').exists() for folder in ('/usr/lib', '/usr/lib/x86_64-linux-gnu'))
    return f'-l{name}' if linkable else f'-l:{soname}'


def zstd(obj):
    """zstd alone: (compiler flags, libraries to link)"""
    return ['-isystem', str(headers(obj))], [library('zstd', 'libzstd.so.1')]


def build(obj):
    """(compiler flags, objects and libraries to link)"""
    source = root / 'third_party' / 'libarchive'
    shim = headers(obj)
    flags = ['-isystem', str(source / 'libarchive'), '-isystem', str(shim)]
    objects = []
    for unit in sorted((source / 'libarchive').glob('*.c')):
        objects.append(str(obj / f'la_{unit.stem}.o'))
        subprocess.run(['cc', '-O1', '-w', '-DHAVE_CONFIG_H', '-I', str(source), *flags, '-c', str(unit),
                        '-o', objects[-1]], check=True)
    libraries = []
    for name, soname in (('z', 'libz.so.1'), ('lzma', 'liblzma.so.5'), ('bz2', 'libbz2.so.1.0'), ('zstd', 'libzstd.so.1')):
        libraries.append(library(name, soname))
    return flags, objects + libraries
