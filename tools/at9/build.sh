#!/usr/bin/env bash
# EglantinePS5 - builds the ATRAC9 encoder (at9enc) and its check (at9dec) for the PC.
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
#
# usage: tools/at9/build.sh [output directory]   (default: build/at9)
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
out=${1:-$root/build/at9}
lib=$root/third_party/libatrac9
mkdir -p "$out"
for tool in at9enc at9dec; do
    "${CC:-cc}" -std=gnu11 -O3 -w -I"$lib" "$root/tools/at9/$tool.c" "$lib"/*.c -lm -o "$out/$tool"
done
echo "$out/at9enc"
