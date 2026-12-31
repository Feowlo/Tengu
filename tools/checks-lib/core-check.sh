#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# For tools/run-checks: a check of the core built with only the sources it needs, not the whole library.
#   core-check.sh <check.cpp> <source or option>...      -> $OUT/check
# Paths are the tree's. What the sources need besides is dropped by the linker as long as nothing calls it; the log
# goes nowhere.
set -euo pipefail
flags=(-std=c++20 -O1 -g1 -w -fno-rtti -ffunction-sections -fdata-sections -DFMT_HEADER_ONLY -DARCHITECTURE_x86_64=1 -pthread
    -Iheadless -I. -IEglantine/src -isystem "$FMT_INCLUDE" -isystem "$JSON")
for folder in "$CPM"/boost/*/libs/*/include; do flags+=(-isystem "$folder"); done
units=()
link=()
for item in "$@"; do [[ $item == -fsanitize* ]] && link+=("$item"); if [[ $item == -* ]]; then flags+=("$item"); else units+=("$item"); fi; done
cat > "$OUT/log.cpp" <<'CPP'
#include <cstdlib>
#include "common/assert.h"
#include "common/logging.h"
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned, const char*, fmt::string_view, const fmt::format_args&) {}
}
void AssertFailSoftImpl() { std::abort(); }
void AssertFatalImpl() { std::abort(); }
CPP
objects=()
for unit in "${units[@]}" "$OUT/log.cpp"; do
    object="$OUT/${#objects[@]}.o"
    if [[ $unit == *.S ]]; then clang-18 -c "$unit" -o "$object"; else clang++-18 "${flags[@]}" -c "$unit" -o "$object"; fi
    objects+=("$object")
done
clang++-18 -fuse-ld=lld-18 -Wl,--gc-sections -pthread "${link[@]}" "${objects[@]}" -o "$OUT/check"
