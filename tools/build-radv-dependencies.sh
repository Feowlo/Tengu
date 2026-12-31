#!/usr/bin/env bash
# Build isolated, pinned RADV dependencies; never deploy or replace the old SDK.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
refs=$(dirname "$root")
export PS5_MESA_FORK="$refs/mihawk-mesa-review"
export PS5_PAYLOAD_SDK_FORK="$refs/mihawk-sdk-review"
vulkan="$refs/mihawk-vulkan-review"
# The three checkouts must sit at the revisions tools/deps.json pins (the only place they are set).
pin() { python3 -c 'import json, sys; print(next(i["commit"] for i in json.load(open(sys.argv[1]))["items"] if i["name"] == sys.argv[2]))' "$root/tools/deps.json" "$1"; }
for check in "ps5-vulkan-tools $vulkan" "ps5-mesa $PS5_MESA_FORK" "ps5-payload-sdk-fork $PS5_PAYLOAD_SDK_FORK"; do
    read -r name path <<< "$check"
    [[ $(git -C "$path" rev-parse HEAD) == "$(pin "$name")" ]] ||
        { echo "$path is not at the $name revision pinned in tools/deps.json" >&2; exit 1; }
done
# Memory-bounded parallel jobs (tools/build-jobs.sh) unless RADV_BUILD_JOBS says otherwise: hosted CI runners have a few cores
# and too little memory for 24 compilers (.github/workflows/release.yml sets it).
jobs=${RADV_BUILD_JOBS:-$("$root/tools/build-jobs.sh")}
[[ $jobs =~ ^[1-9][0-9]*$ ]] || { echo "RADV_BUILD_JOBS must be a positive number: $jobs" >&2; exit 2; }
export BUILD_JOBS=$jobs CMAKE_BUILD_PARALLEL_LEVEL=$jobs
mkdir -p "$root/build/radv-tools"
# Upstream calls ninja directly; enforce the same bounded parallelism everywhere.
ninja=$(command -v ninja) || { echo 'ninja not found' >&2; exit 1; }
printf '#!/bin/sh\nexec %s -j%s "$@"\n' "$ninja" "$jobs" > "$root/build/radv-tools/ninja"
chmod +x "$root/build/radv-tools/ninja"
export NINJA="$root/build/radv-tools/ninja"
command -v ccache >/dev/null
# Cross compilers do not get Meson's automatic native ccache detection.
# Keep this two-line build-only adaptation reproducible on a fresh checkout.
python3 - "$vulkan/tooling/radv/ps5-cross.ini" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
s = p.read_text()
for lang, compiler in [('c', 'prospero-clang'), ('cpp', 'prospero-clang++')]:
    plain = f"{lang} = sdk / 'bin/{compiler}'"
    cached = f"{lang} = ['ccache', sdk / 'bin/{compiler}']"
    assert plain in s or cached in s, 'Unexpected upstream cross compiler configuration'
    s = s.replace(plain, cached)
p.write_text(s)
PY
bash "$vulkan/tools/setup-native-dependencies.sh"
# Always patch a clean export. build-radv.sh re-exports the pinned Mesa only when the tree's
# .revision differs, and the patch scripts below are not all idempotent: run over an already
# patched tree, patch-radv-trim.py's destroy hooks went in twice, every destroyed image was
# counted out twice, and the trim gave back memory live textures were on (white scenes, GPU
# page faults in the device-memory region, the process ended).
rm -f "$vulkan/.deps/work/radv-src/.revision" "$vulkan/.deps/native/radv-release/PROVENANCE.txt"
bash "$vulkan/tools/build-radv.sh" release
python3 "$root/tools/patch-radv-wsi.py"
# Mesa's 26.2.1-26.2.8 stable fixes, after the WSI script (it writes some files from the checkout).
python3 "$root/tools/patch-radv-stable.py"
python3 "$root/tools/patch-radv-disk-cache.py"
python3 "$root/tools/patch-radv-memory-report.py"
python3 "$root/tools/patch-radv-pieces.py"
python3 "$root/tools/patch-radv-trim.py"
python3 "$root/tools/patch-radv-sparse-trim.py"
python3 "$root/tools/patch-radv-retire.py"
python3 "$root/tools/patch-radv-gs-compute.py"
python3 "$root/tools/patch-radv-scratch.py"
python3 "$root/tools/patch-radv-free-log.py"
python3 "$root/tools/patch-radv-submit-clock.py"
python3 "$root/tools/patch-radv-mesh-sgprs.py"
python3 "$root/tools/patch-radv-cache-id.py"
python3 "$root/tools/patch-radv-no-vgt.py"
# (after patch-radv-scratch.py, which edits vk_pipeline_cache.c too) the pipeline cache saved object by object
python3 "$root/tools/patch-radv-pcache-stream.py"
# (after patch-radv-pcache-stream.py, which edits vk_pipeline_cache.c too) a thread may keep its lookups off Mesa's disk cache
python3 "$root/tools/patch-radv-pcache-nodisk.py"
# (after patch-radv-wsi.py, which edits radv_ps5_winsys.c too) the queue poll reads the GPU's marker first
python3 "$root/tools/patch-radv-queue-poll.py"
# the NIR optimisation loop stops after 48 rounds or 2 s (an adventure game's movie shaders never left it)
python3 "$root/tools/patch-radv-opt-cap.py"
# (after patch-radv-opt-cap.py, whose loop it edits) very large shaders: functions optimised before they are inlined, fewer rounds
python3 "$root/tools/patch-radv-big-shader.py"
# (after patch-radv-submit-clock.py, which edits radv_ps5_cs.c too) command streams give oversized buffers back
python3 "$root/tools/patch-radv-cs-shrink.py"
# (after patch-radv-stable.py and patch-radv-cache-id.py, which edit the same files) ACO schedules
# small-workgroup compute shaders for fewer waves and more registers with EDEN_ACO_CS_SCHED=1 (off by default:
# measured no gain on an adventure game's networks)
python3 "$root/tools/patch-radv-cs-sched.py"
# a key Mesa's disk cache does not hold is a miss at once, not after the write in progress (~1 s on the console)
python3 "$root/tools/patch-radv-cache-miss.py"
# (after patch-radv-cache-miss.py, which edits mesa_cache_db.c too) the disk cache writes all that waits in one write a file
python3 "$root/tools/patch-radv-cache-batch.py"
# a shader without memory fails its pipeline and is not stored as a finished one
python3 "$root/tools/patch-radv-no-memory.py"
# blocks for shader code of 2 MiB at most: 8 MiB in one run are not to be had when a game fills the memory
python3 "$root/tools/patch-radv-shader-arena.py"
# scratch buffers (large private arrays) of 8 waves per compute unit, not 32: ~36 MiB a queue instead of ~145
python3 "$root/tools/patch-radv-scratch-waves.py"
# (last: after the trim, retire and free-log scripts, which write what it edits) memory events in the alive record
python3 "$root/tools/patch-radv-mem-log.py"
# ProsperoEden's patch-radv-transfer-split.py (splitting before transfers and barriers) is not
# taken: with it, a racing game hung the GPU under memory pressure (PR #77).
bash "$vulkan/tools/build-radv.sh" release
sha256sum "$vulkan/.deps/work/radv-src/src/vulkan/wsi/wsi_common_videoout.c" \
    > "$vulkan/.deps/native/radv-release/EDEN_WSI_SHA256"

python3 "$root/tools/patch-radv-disk-cache.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_DISK_CACHE_SHA256"
python3 "$root/tools/patch-radv-memory-report.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_MEMORY_REPORT_SHA256"
python3 "$root/tools/patch-radv-pieces.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_MEMORY_PIECES_SHA256"
python3 "$root/tools/patch-radv-trim.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_MEMORY_TRIM_SHA256"
python3 "$root/tools/patch-radv-gs-compute.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_GS_COMPUTE_SHA256"
python3 "$root/tools/patch-radv-scratch.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_SCRATCH_SHA256"
python3 "$root/tools/patch-radv-retire.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_RETIRE_SHA256"
python3 "$root/tools/patch-radv-free-log.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_FREE_LOG_SHA256"
python3 "$root/tools/patch-radv-submit-clock.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_SUBMIT_CLOCK_SHA256"
python3 "$root/tools/patch-radv-stable.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_MESA_STABLE_SHA256"
python3 "$root/tools/patch-radv-sparse-trim.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_SPARSE_TRIM_SHA256"
python3 "$root/tools/patch-radv-mesh-sgprs.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_MESH_SGPRS_SHA256"
python3 "$root/tools/patch-radv-cache-id.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_CACHE_ID_SHA256"
python3 "$root/tools/patch-radv-no-vgt.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_NO_VGT_SHA256"
python3 "$root/tools/patch-radv-pcache-stream.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_PCACHE_STREAM_SHA256"
python3 "$root/tools/patch-radv-pcache-nodisk.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_PCACHE_NODISK_SHA256"
python3 "$root/tools/patch-radv-queue-poll.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_QUEUE_POLL_SHA256"
python3 "$root/tools/patch-radv-opt-cap.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_OPT_CAP_SHA256"
python3 "$root/tools/patch-radv-big-shader.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_BIG_SHADER_SHA256"
python3 "$root/tools/patch-radv-cs-shrink.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_CS_SHRINK_SHA256"
python3 "$root/tools/patch-radv-cs-sched.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_CS_SCHED_SHA256"
python3 "$root/tools/patch-radv-cache-miss.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_CACHE_MISS_SHA256"
python3 "$root/tools/patch-radv-cache-batch.py" --digest \n    > "$vulkan/.deps/native/radv-release/EDEN_CACHE_BATCH_SHA256"
python3 "$root/tools/patch-radv-no-memory.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_NO_MEMORY_SHA256"
python3 "$root/tools/patch-radv-shader-arena.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_SHADER_ARENA_SHA256"
python3 "$root/tools/patch-radv-scratch-waves.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_SCRATCH_WAVES_SHA256"
python3 "$root/tools/patch-radv-mem-log.py" --digest \
    > "$vulkan/.deps/native/radv-release/EDEN_MEM_LOG_SHA256"
