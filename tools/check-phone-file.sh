#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# A file sent from the player's phone, run on this PC (headless/phone_file_check.cpp, tools/phone-page.js). Needs node (NODE: where).
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=${1:-$root/build/host/phone-file}
mkdir -p "$out"
launcher=$root/headless/eglantineps5
node=${NODE:-node}
known=$("$node" -e "
const c=require('crypto'),h=(k,t)=>c.createHmac('sha256',k).update(t).digest(),own=h('0123456789abcdef0123456789abcdef','file:'+'7'.repeat(32)).toString('hex');
const iv=Buffer.alloc(16);iv.writeUInt32LE(3,4);const x=c.createCipheriv('chacha20',h(own,'mix'),iv).update('a part of a file, longer than one block of sixty-four bytes: yes, it is');
const n=Buffer.alloc(8);n.writeUInt32LE(3);console.log(Buffer.concat([x,h(h(own,'seal'),Buffer.concat([n,x]))]).toString('hex'));")
head -c "${PHONE_FILE_BYTES:-21000001}" /dev/urandom > "$out/sent.bin"
clang-18 -O2 -g -fsanitize=address,undefined -c "$root/headless/update_check/self_update_sha256.c" -o "$out/sha256.o"
clang++-18 -std=c++20 -O2 -g -Wall -Wextra -Werror -Wno-format-security -fsanitize=address,undefined "-DKNOWN_PART=\"$known\"" \
    "-DNODE=\"$node\"" "-DPAGE_SCRIPT=\"$root/tools/phone-page.js\"" -I"$root/headless" -I"$launcher" -isystem "$root/third_party" \
    "$root/headless/phone_file_check.cpp" "$launcher/phone_file.cpp" "$launcher/art_upload.cpp" "$launcher/pe/core/strings.cpp" \
    "$out/sha256.o" -o "$out/phone-file-check" -pthread
"$out/phone-file-check" "$out/log.txt" "$out" "$out/sent.bin"
