#!/bin/bash
# The direct renderer's DLSS stand-in with a history (vka_dlss.c, temporal_upscale.frag) against a supersampled picture: tools/check-dlss-temporal.c on
# this PC's Vulkan, Mesa's software driver unless VK_ICD_FILENAMES names another. usage: tools/check-dlss-temporal.sh [folder for pictures]
# CPM: the folder with the Vulkan headers' package (vulkanheaders/*/include)
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
src=$root/Eglantine/src; nvn=$src/video_core/nvn_direct; dm=$nvn/bananative/dm
headers=$(ls -d "${CPM:-$HOME/.cache/cpm}"/vulkanheaders/*/include 2>/dev/null | tail -1)
[ -n "$headers" ] || { echo "no Vulkan headers under ${CPM:-$HOME/.cache/cpm}"; exit 1; }
dir=$(mktemp -d); trap 'rm -rf "$dir"' EXIT
mkdir -p "$dir/video_core/host_shaders"
for f in full_screen_triangle.vert temporal_upscale.frag; do   # as host_shaders/CMakeLists.txt makes them
    n=${f/./_}; v=$(echo "${n}_spv" | tr a-z A-Z)
    glslangValidator -V --quiet -DUseUniformBlock=1 --variable-name "$v" -o "$dir/video_core/host_shaders/${n}_spv.h" "$src/video_core/host_shaders/$f" --target-env spirv1.3
done
"${CC:-cc}" -std=gnu2x -O2 -g -w -D__ANDROID__ -D_GNU_SOURCE -I"$dir" -I"$headers" -I"$src" -I"$nvn/bananative/shim" -I"$nvn" -I"$nvn/gen" -I"$nvn/bananative/gen" \
    -I"$dm/gfx/nvn/include" -I"$dm/gfx/nvn" -I"$dm/host" -I"$dm/gfx/vk_android" -o "$dir/check" "$root/tools/check-dlss-temporal.c" "$dm/gfx/vk_android/vka_dlss.c" -lm -ldl -pthread
export VK_ICD_FILENAMES=${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} LP_NUM_THREADS=${LP_NUM_THREADS:-3}
nice "$dir/check" "$@"
