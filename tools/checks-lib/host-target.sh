#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# For tools/run-checks: builds targets of the emulator's host (Linux) configuration in $LIBS, two files at a time.
#   host-target.sh <target>...
# As tools/build-headless-host.sh configures it, but from the run's copy of the tree ($EG_CHECKS_BASE/cache/source
# is that copy) and offline: the packages are those of the console build's cache.
set -euo pipefail
source=$EG_CHECKS_BASE/cache/source
port=$EG_CHECKS_BASE/work/tree
export PATH=${PATH#"$EG_CHECKS_BASE/bin:"}
unset LIBRARY_PATH
if [[ ! -f $LIBS/build.ninja ]]; then
    options=()
    # No OpenSSL or zlib development packages: the console dependencies' headers, this PC's libraries.
    if [[ ! -f /usr/include/openssl/evp.h && -n ${CURL_INCLUDE:-} ]]; then
        options+=(-DOPENSSL_INCLUDE_DIR="$CURL_INCLUDE" -DOPENSSL_CRYPTO_LIBRARY="$EG_CHECKS_BASE/lib/libcrypto.so"
            -DOPENSSL_SSL_LIBRARY="$EG_CHECKS_BASE/lib/libssl.so")
    fi
    # FFmpeg's build asks for autoconf without using it.
    command -v autoconf > /dev/null || options+=(-DAUTOCONF=/bin/false)
    if command -v ccache > /dev/null; then options+=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache); fi
    cmake -S "$source" -B "$LIBS" -G Ninja -Wno-dev \
        -DFETCHCONTENT_FULLY_DISCONNECTED=OFF -DCPM_USE_LOCAL_PACKAGES=OFF \
        -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18 \
        -DCMAKE_BUILD_TYPE=Release -DENABLE_LTO=OFF -DCMAKE_EXE_LINKER_FLAGS= -DEDEN_HOST_ASAN=OFF \
        -DCMAKE_PROJECT_lichii_INCLUDE="$port/headless/inject.cmake" \
        -DENABLE_QT=OFF -DLICHII_CMD=OFF -DLICHII_ROOM=OFF -DLICHII_ROOM_STANDALONE=OFF \
        -DLICHII_TESTS=OFF -DBUILD_TESTING=OFF -DENABLE_OPENGL=OFF -DENABLE_CUBEB=OFF \
        -DENABLE_WEB_SERVICE=OFF -DENABLE_LIBUSB=OFF -DLICHII_CRASH_DUMPS=OFF \
        -DLICHII_USE_EXTERNAL_FFMPEG=ON -DENABLE_WERROR=OFF -Dzstd_FORCE_BUNDLED=ON -DBoost_FORCE_BUNDLED=ON -Dfmt_FORCE_BUNDLED=ON \
        -DDYNARMIC_ENABLE_NO_EXECUTE_SUPPORT=ON -DDYNARMIC_IGNORE_ASSERTS=OFF \
        -DSDL_UNIX_CONSOLE_BUILD=ON -DSDL_X11=OFF -DSDL_WAYLAND=OFF \
        -DSDL_OPENGL=OFF -DSDL_OPENGLES=OFF -DSDL_RENDER=OFF -DSDL_GPU=OFF "${options[@]}" || { rm -f "$LIBS/build.ninja"; exit 1; }
fi
ninja -C "$LIBS" -j "${EG_CHECKS_JOBS:-2}" "$@"
