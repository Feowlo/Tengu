#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Large files written by the page helper (headless/disk_writer.h, headless/page_helper/file_writer.h), with the real
# helper program on this PC: headless/disk_writer_check.cpp, and headless/nup_slim_check.cpp with that helper.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=${1:-$root/build/host/disk-writer}
mkdir -p "$out"
printf '#include <stdio.h>\nint klog_puts(const char *text) { (void)text; return 0; }\n' > "$out/klog.c"
clang-18 -std=c11 -D_GNU_SOURCE -g -Wall -Wextra -Werror -static "$root/headless/page_helper/page_helper.c" "$out/klog.c" \
    -o "$out/page-helper.elf"
python3 "$root/tools/validate-loader-elf.py" "$out/page-helper.elf"
cc -O1 -c "$root/headless/update_check/self_update_sha256.c" -o "$out/sha256.o"
flags=(-std=c++20 -O1 -g -Wall -Wextra -Wno-missing-field-initializers "-fsanitize=${SANITIZE:-address,undefined}"
    -fno-sanitize-recover=undefined -I"$root/headless" ${ZSTD_INCLUDE:+-isystem "$ZSTD_INCLUDE"})
c++ "${flags[@]}" "$root/headless/disk_writer_check.cpp" "$out/sha256.o" -pthread -l:libzstd.so.1 -o "$out/check"
"$out/check" "$out/page-helper.elf" "$out/place"
c++ "${flags[@]}" "$root/headless/nup_slim_check.cpp" "$out/sha256.o" -pthread -o "$out/nup-check"
rm -rf "$out/nup" && mkdir "$out/nup"
"$out/nup-check" "$out/nup" "$out/page-helper.elf"
