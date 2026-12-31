#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The files the core keeps open (vfs_real.cpp) stay within the console's budget.

The PS5 runs out of file descriptors below the limit it reports. The cap MaxOpenFiles() gives there is taken from the
source, and the real RealVfsFilesystem opens 600 files under a real, lower descriptor limit with it: all must be read,
the first one again after it was closed for others, and none left open at the end. With the PC's cap (which follows the
reported limit) the same must run out: the control.
FMT_INCLUDE and BOOST_INCLUDE as for check-vfs-save-lock.sh."""
from pathlib import Path
import os
import subprocess
import tempfile
from eglantine_source import source as eglantine_source  # the core, part of this repository

root = Path(__file__).resolve().parents[1]
eden = root / 'Eglantine/src'


def include_folders():
    cache = Path((root / '.local/headless-cache').read_text().strip())
    fmt = os.environ.get('FMT_INCLUDE') or cache / 'cdeps/include'
    boost = Path(os.environ.get('BOOST_INCLUDE') or sorted((cache / 'source/.cache/cpm/boost').iterdir())[0])
    return [fmt, *(p for p in [boost, *sorted(boost.glob('libs/*/include'))] if (p / 'boost').is_dir())]


def policy(name, active):
    """MaxOpenFiles() as one configuration compiles it, under another name."""
    text = eglantine_source('src/core/file_sys/vfs/vfs_real.cpp', active)
    start = text.index('size_t MaxOpenFiles() {')
    return text[start:text.index('\n}\n', start) + 3].replace('MaxOpenFiles', name)


program = r'''
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>
#include <sys/resource.h>
#include "common/assert.h"
#include "common/logging.h"
#include "common/thread.h"
#include "core/file_sys/vfs/vfs_real.h"
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned, const char*, fmt::string_view, const fmt::format_args&) {}
}
namespace Common {
void SetCurrentThreadName(const char*) {}
}
void AssertFailSoftImpl() { std::abort(); }
void AssertFatalImpl() { std::abort(); }
static int ReportedLimit(int, struct rlimit* limit) { limit->rlim_cur = 8192; return 0; }
#define getrlimit ReportedLimit
POLICIES
#undef getrlimit
static std::size_t Open() {
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) ++count;
    return count;
}
int main(int, char** argv) {
    const std::string folder = argv[1];
    const auto name = [&](int i) { return folder + "/" + std::to_string(i); };
    for (int i = 0; i < 600; ++i) {
        std::FILE* file = std::fopen(name(i).c_str(), "wb");
        CHECK(file && std::fputc('A' + i % 26, file) != EOF && std::fclose(file) == 0);
    }
    struct rlimit limit {};
    CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    limit.rlim_cur = 256;
    CHECK(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    std::vector<std::FILE*> reserved; // what the rest of the app has open
    for (int i = 0; i < 64; ++i) reserved.push_back(std::fopen(name(0).c_str(), "rb"));
    CHECK(reserved.back() != nullptr);
    CHECK(ConsoleCap() <= 128 && HostCap() > 256);
    const std::size_t before = Open();
    const auto reads = [&](std::size_t cap, std::size_t* most) {
        FileSys::RealVfsFilesystem fs{cap};
        std::vector<FileSys::VirtualFile> files;
        int right = 0;
        for (int i = 0; i < 600; ++i) {
            files.push_back(fs.OpenFile(name(i)));
            CHECK(files.back());
            unsigned char byte = 0;
            right += files.back()->Read(&byte, 1, 0) == 1 && byte == 'A' + i % 26;
            if (right != i + 1) break;
            if (i % 50 == 49) *most = std::max(*most, Open() - before);
        }
        unsigned char byte = 0; // the first one was closed for the others long ago
        if (right == 600) CHECK(files.front()->Read(&byte, 1, 0) == 1 && byte == 'A');
        files.clear();
        CHECK(Open() == before);
        return right;
    };
    std::size_t most = 0, unused = 0;
    CHECK(reads(ConsoleCap(), &most) == 600);
    CHECK(most > 0 && most <= ConsoleCap() + 1);
    CHECK(reads(HostCap(), &unused) < 600);
    std::printf("VFS file budget: 600 files read with at most %zu open, reopened, all closed; the PC's cap runs out PASS\n", most);
}
'''.replace('POLICIES', policy('ConsoleCap', {'__PROSPERO__'}) + policy('HostCap', set()))
sources = [eden / name for name in ('common/fs/file.cpp', 'common/fs/fs.cpp', 'common/fs/fs_util.cpp', 'common/fs/path_util.cpp',
                                    'core/file_sys/vfs/vfs.cpp', 'core/file_sys/vfs/parallel_read.cpp',
                                    'core/file_sys/vfs/vfs_real.cpp')]
with tempfile.TemporaryDirectory(prefix='eden-vfs-budget-') as temporary:
    folder = Path(temporary)
    (folder / 'check.cpp').write_text(program)
    (folder / 'files').mkdir()
    includes = [a for p in include_folders() for a in ('-isystem', str(p))]
    objects = []
    for unit in [*sources, folder / 'check.cpp']:
        objects.append(str(folder / f'{unit.stem}.o'))
        subprocess.run(['clang++-18', '-std=c++20', '-O1', '-pthread', '-DFMT_HEADER_ONLY', '-Wno-braced-scalar-init', '-I' + str(eden),
                        '-I' + str(root), *includes, '-c', str(unit), '-o', objects[-1]], check=True)
    subprocess.run(['clang++-18', '-pthread', *objects, '-o', str(folder / 'check')], check=True)
    subprocess.run([str(folder / 'check'), str(folder / 'files')], check=True)
