#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The host file system under a slow save (check-vfs-save-lock.cpp), alone, with the thread and the address
# sanitizer. FMT_INCLUDE and BOOST_INCLUDE: the headers, by default those of the headless build's cache.
# BEFORE=<folder with another vfs_real.cpp and .h>: also how long the others waited with those.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cache=$(cat "$root/.local/headless-cache" 2>/dev/null || true)
FMT_INCLUDE=${FMT_INCLUDE:-$cache/cdeps/include}
BOOST_INCLUDE=${BOOST_INCLUDE:-$(ls -d "$cache"/source/.cache/cpm/boost/* | head -1)}
boost=()
for folder in "$BOOST_INCLUDE" "$BOOST_INCLUDE"/libs/*/include; do
    if [[ -d $folder/boost ]]; then boost+=(-isystem "$folder"); fi
done
seconds=${SECONDS_EACH:-5}
out=$(mktemp -d "${TMPDIR:-/tmp}/vfs-save-lock.XXXXXX")
trap 'rm -rf "$out"' EXIT
cat > "$out/stubs.cpp" <<'CPP'
#include <cstdlib>
#include "common/assert.h"
#include "common/logging.h"
#include "common/thread.h"
namespace Common {
void SetCurrentThreadName(const char*) {}
}
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned, const char*, fmt::string_view, const fmt::format_args&) {}
}
void AssertFailSoftImpl() { std::abort(); }
void AssertFatalImpl() { std::abort(); }
CPP
sources=(common/fs/file.cpp common/fs/fs.cpp common/fs/fs_util.cpp common/fs/path_util.cpp core/file_sys/vfs/vfs.cpp core/file_sys/vfs/parallel_read.cpp core/file_sys/vfs/vfs_real.cpp)
build() { # name, source folder of vfs_real, flags
    local name=$1 first=$2; shift 2
    mkdir -p "$out/$name"
    local objects=() file
    for file in "${sources[@]/#/$root/Eglantine/src/}" "$out/stubs.cpp" "$root/tools/check-vfs-save-lock.cpp"; do
        [[ $first != . && $file == */vfs_real.cpp ]] && file=$first/core/file_sys/vfs/vfs_real.cpp
        local object="$out/$name/$(basename "$file").o"
        objects+=("$object")
        clang++-18 -std=c++20 -O1 -g -pthread -DFMT_HEADER_ONLY -Wall -Wno-unused-function -Wno-braced-scalar-init "$@" -I"$first" -I"$root/Eglantine/src" -I"$root" \
            -isystem "$FMT_INCLUDE" "${boost[@]}" -c "$file" -o "$object"
    done
    clang++-18 -pthread "$@" "${objects[@]}" -Wl,--wrap=fwrite,--wrap=fclose -o "$out/$name/check"
}
run() { rm -rf "$out/files"; mkdir "$out/files"; "$@"; }
if [[ -n ${BEFORE:-} ]]; then
    mkdir -p "$out/before/core/file_sys/vfs"
    cp "$BEFORE"/vfs_real.{cpp,h} "$out/before/core/file_sys/vfs/"
    build old "$out/before"
    echo "== $BEFORE"; run "$out/old/check" latency "$out/files"
fi
build plain .
echo "== now"; run "$out/plain/check" latency "$out/files"
echo "== EDEN_VFS_SAVE_UNLOCKED=0"; EDEN_VFS_SAVE_UNLOCKED=0 run "$out/plain/check" latency "$out/files"
for sanitizer in thread address,undefined; do
    build "${sanitizer%,*}" . -fsanitize="$sanitizer" -fno-sanitize-recover=all
    for on in 1 0; do
        echo "== $sanitizer, EDEN_VFS_SAVE_UNLOCKED=$on"
        export EDEN_VFS_SAVE_UNLOCKED=$on TSAN_OPTIONS=halt_on_error=1:detect_deadlocks=1
        run "$out/${sanitizer%,*}/check" cases "$out/files"
        run "$out/${sanitizer%,*}/check" stress "$out/files" "$seconds"
    done
    unset EDEN_VFS_SAVE_UNLOCKED
done
echo "VFS save lock PASS"
