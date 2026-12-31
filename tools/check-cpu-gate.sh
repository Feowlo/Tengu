#!/bin/sh
# The compile threads' turns (vka_perf.c DM_VK_CPU_GATE, DM_VK_STALL_WIDE) on the host: tools/check-cpu-gate.c with the gate's own code cut out of vka_perf.c.
set -e
here=$(cd "$(dirname "$0")" && pwd)
dir=$(mktemp -d)
sed -n '/^\/\/ ---------- While a draw waits for them/,/^static _Atomic uint64_t g_wait_c/p' \
    "$here/../Eglantine/src/video_core/nvn_direct/bananative/dm/gfx/vk_android/vka_perf.c" | sed '$d' > "$dir/gate.inc"
cp "$here/../Eglantine/src/video_core/nvn_direct/bananative/dm/gfx/vk_android/vka_stall_guest.h" "$dir/"
"${CC:-cc}" -O1 -g -Wall -Wno-unused-function -I"$dir" -o "$dir/check" "$here/check-cpu-gate.c" -pthread
"$dir/check" && result=0 || result=$?
rm -rf "$dir"
exit $result
