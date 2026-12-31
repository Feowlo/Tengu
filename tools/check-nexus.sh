#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# What Nexus Mods answers, read on this PC (headless/nexus_check.cpp). NLOHMANN_INCLUDE as in check-cheats-files.py.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=${1:-$root/build/host/nexus}
mkdir -p "$out"
c++ -std=c++20 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$root/headless" ${NLOHMANN_INCLUDE:+-isystem "$NLOHMANN_INCLUDE"} \
    "$root/headless/nexus_check.cpp" -o "$out/nexus-check"
"$out/nexus-check"
