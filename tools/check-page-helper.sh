#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The launcher's local web page and its helper, run on this PC (headless/page_helper_check.cpp), and
# the helper's copying of the home screen's pictures (headless/home_art_check.cpp).
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=${1:-$root/build/host/page-helper}
mkdir -p "$out"
# The console's kernel log is a file here: the helper's standard output is its connection.
cat > "$out/klog.c" <<'C'
#include <stdio.h>
#include <stdlib.h>
int klog_puts(const char *text)
{
    FILE *log = fopen(getenv("PAGE_CHECK_LOG"), "a");
    if (log != NULL)
    {
        fprintf(log, "%s\n", text);
        fclose(log);
    }
    return 0;
}
C
flags=(-std=c11 -D_GNU_SOURCE -g -Wall -Wextra -Werror -static)
clang-18 "${flags[@]}" "$root/headless/page_helper/page_helper.c" "$out/klog.c" -o "$out/page-helper.elf"
clang-18 "${flags[@]}" -DPAGE_IDLE_SECONDS=1 "$root/headless/page_helper/page_helper.c" "$out/klog.c" -o "$out/page-helper-idle.elf"
python3 "$root/tools/validate-loader-elf.py" "$out/page-helper.elf"
clang++-18 -std=c++20 -g -Wall -Wextra -Werror -Wno-format-security -fsanitize=address,undefined -Wl,--wrap=bind \
    -I"$root/headless" "$root/headless/page_helper_check.cpp" "$root/headless/eglantineps5/art_upload.cpp" \
    -o "$out/page-helper-check" -pthread
rm -f "$out/log.txt"
PAGE_CHECK_LOG="$out/log.txt" "$out/page-helper-check" "$out/page-helper.elf" "$out/page-helper-idle.elf" "$out/log.txt"
# The pictures: the helper and the check with folders of their own in place of the console's.
art=$(mktemp -d)
trap 'rm -rf -- "$art"' EXIT
folders=("-DPAGE_ART_STAGING=\"$art/staging\"" "-DPAGE_ART_USER=\"$art/user\"" "-DPAGE_ART_TILES=\"$art/tiles\"" "-DPAGE_SOUNDS_FILE=\"$art/sounds.rco\"")
clang-18 "${flags[@]}" "${folders[@]}" "$root/headless/page_helper/page_helper.c" "$out/klog.c" -o "$out/page-helper-art.elf"
clang++-18 -std=c++20 -O2 -g -Wall -Wextra -Werror "${folders[@]}" -I"$root/headless" -isystem "${STB_DIR:-$root/Eglantine/externals/stb}" \
    -I"$root/headless/eglantineps5" "$root/headless/eglantineps5/pe/audio/console_sounds.cpp" "$root/headless/home_art_check.cpp" -o "$out/home-art-helper-check" -pthread
PAGE_CHECK_LOG="$out/log.txt" "$out/home-art-helper-check" "$root" "$art" "$out/page-helper-art.elf"
