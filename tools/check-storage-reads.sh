#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Kept table nodes and large reads in parts (check-storage-reads.cpp), alone, with the thread and the address sanitizer.
# FMT_INCLUDE and BOOST_INCLUDE as for check-vfs-save-lock.sh.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cache=$(cat "$root/.local/headless-cache" 2>/dev/null || true)
FMT_INCLUDE=${FMT_INCLUDE:-$cache/cdeps/include}
BOOST_INCLUDE=${BOOST_INCLUDE:-$(ls -d "$cache"/source/.cache/cpm/boost/* | head -1)}
boost=()
for folder in "$BOOST_INCLUDE" "$BOOST_INCLUDE"/libs/*/include; do
    if [[ -d $folder/boost ]]; then boost+=(-isystem "$folder"); fi
done
out=$(mktemp -d "${TMPDIR:-/tmp}/storage-reads.XXXXXX")
trap 'rm -rf "$out"' EXIT
cat > "$out/stubs.cpp" <<'CPP'
#include <cstdlib>
#include "common/assert.h"
#include "common/logging.h"
#include "common/thread.h"
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned, const char*, fmt::string_view, const fmt::format_args&) {}
}
namespace Common {
void SetCurrentThreadName(const char*) {}
}
void AssertFailSoftImpl() { std::abort(); }
void AssertFatalImpl() { std::abort(); }
CPP
core=$root/Eglantine/src
sources=("$core"/common/fs/{file,fs,fs_util,path_util}.cpp "$core"/core/file_sys/vfs/{vfs,vfs_offset,parallel_read,block_cache}.cpp
         "$core"/core/file_sys/fssystem/{fssystem_bucket_tree,fssystem_indirect_storage}.cpp "$out/stubs.cpp" "$root/tools/check-storage-reads.cpp")
for sanitizer in thread address,undefined; do
    objects=()
    for file in "${sources[@]}"; do
        object="$out/${sanitizer%,*}-$(basename "$file").o"
        objects+=("$object")
        clang++-18 -std=c++20 -O1 -g -pthread -DFMT_HEADER_ONLY -Wall -Wno-unused-function -Wno-braced-scalar-init -fsanitize="$sanitizer" \
            -fno-sanitize-recover=all -fsized-deallocation -I"$core" -I"$root" -isystem "$FMT_INCLUDE" "${boost[@]}" -c "$file" -o "$object"
    done
    clang++-18 -pthread -fsanitize="$sanitizer" "${objects[@]}" -o "$out/check"
    echo "== $sanitizer"
    TSAN_OPTIONS=halt_on_error=1:detect_deadlocks=1 "$out/check" "$out"
done
