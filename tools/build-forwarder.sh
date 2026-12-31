#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the two programs of a PS5 home screen tile (docs/FORWARDER.md) into build/forwarder:
#   eboot.bin            the forwarder (headless/home_forwarder/forwarder.c): a native app built the
#                        way the boilerplate builds its own, with its startup code and link script
#   forward-launch.elf   its launch helper (launch_helper.c), a payload for the console's ELF loader
# tools/package-headless-native.sh runs this and copies both to the app's forwarder/ folder, from
# where EglantinePS5 copies them into every tile it makes. Needs make prepare (the packaging tool).
set -euo pipefail
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
template="$root/../ps5-native-app-boilerplate"
sdk="$template/.deps/native/ps5-payload-sdk"
native="$template/tooling/native"
builder="$root/build/host/ps5-native-tool"
source="$root/headless/home_forwarder"
out="$root/build/forwarder"
test -x "$builder" || { echo 'Run tools/build-native-tool.sh first (make prepare).' >&2; exit 1; }
test -f "$sdk/target/lib/libkernel.so"
mkdir -p "$out/obj"
# The compiler flags of tools/ps5.cmake.
target=(-target x86_64-sie-ps5 -fvisibility-nodllstorageclass=default -isysroot "$sdk"
    -fno-stack-protector -fno-plt -femulated-tls -O2 -Wall -Wextra
    -ffunction-sections -fdata-sections)
clang-18 "${target[@]}" -isystem "$sdk/target/include" -std=c11 -Werror \
    -c "$source/forwarder.c" -o "$out/obj/forwarder.o"
clang++-18 "${target[@]}" -isystem "$sdk/target/include/c++/v1" -isystem "$sdk/target/include" \
    -std=c++20 -fno-exceptions -fno-rtti -c "$native/app_crt.cpp" -o "$out/obj/app_crt.o"
# Linked as the boilerplate links an app: every import binds to the SDK's stub of a console module.
"$sdk/bin/prospero-lld" -T "$native/ps5-pie.ld" --eh-frame-hdr \
    --version-script "$root/tools/app-symbols.map" -e _start -o "$out/llvm-pie.elf" \
    "$out/obj/app_crt.o" "$out/obj/forwarder.o" --as-needed "$sdk"/target/lib/*.so
"$builder" link --in "$out/llvm-pie.elf" --out "$out/eboot.elf" \
    --stub-dir "$sdk/target/lib" --module-sdk 0x02000009 \
    --companion-sdk 0x08050001 --file-name eboot.elf
"$builder" self --sign --in "$out/eboot.elf" --out "$out/eboot.bin" --magic 0x1D3D154F
"$builder" self --inspect --file "$out/eboot.bin" > "$out/fself-inspection.txt"
llvm-readobj-18 --dyn-symbols --needed-libs "$out/llvm-pie.elf" > "$out/imports.txt"

make -s -C "$source" PS5_PAYLOAD_SDK="$sdk" OUTPUT="$out/forward-launch.elf"
python3 "$root/tools/validate-loader-elf.py" "$out/forward-launch.elf"
echo "== Built $out/eboot.bin and $out/forward-launch.elf"
