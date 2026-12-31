#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Input recordings and their replay (headless/input_tape.h, input_replay.h) against a pretend game, with the
# address and undefined-behaviour sanitizers (check-input-tape.cpp).
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/input-tape.XXXXXX")
trap 'rm -rf "$out"' EXIT
"${CXX:-clang++-18}" -std=c++20 -O1 -g -Wall -Wextra -Wno-missing-field-initializers -fsanitize=address,undefined \
    -fno-sanitize-recover=all -I"$root" -I"$root/third_party" "$root/tools/check-input-tape.cpp" -o "$out/check"
"$out/check"
echo "Input tape PASS"
