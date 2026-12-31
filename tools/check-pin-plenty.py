#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""EDEN_CRAM_PIN_PLENTY_MIB (src/guest_memory_service.inc): when units of pinned slots keep their memory, and that a look begins at once, from the first
slot, when the pool falls under the mark. The service's own functions on a model pool."""
import pathlib, re, subprocess, sys, tempfile
source = pathlib.Path(__file__).parents[1] / 'src/guest_memory_service.inc'
text = re.sub(r'#include "(guest_memory/[^"]+)"[^\n]*\n', lambda m: (source.parent / m[1]).read_text(encoding='latin-1'),
              source.read_text(encoding='latin-1'))   # with its parts in their places
at = text.index('std::size_t pin_look_at = 0;')
code = text[at:text.index('void PinLook(', at)].replace('[[gnu::weak]] ', '')
program = r"""
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#define PS5_NATIVE
constexpr std::size_t MiB = 1u << 20;
std::size_t pieces, reserve; unsigned reports;
std::size_t PoolFreePieces() { return pieces; }
extern "C" std::size_t eden_pool_reserve_held(void) { return reserve; }
unsigned PinLevel() { return 2; }
void Report(const char*) { ++reports; }
std::size_t EnvOr(const char* name, std::size_t other) { const char* v = std::getenv(name); return v ? std::strtoull(v, nullptr, 0) : other; }
""" + code + r"""
int fails = 0;
void Want(bool ok, const char* what) { std::printf("%s: %s\n", ok ? "ok" : "FAILED", what); fails += !ok; }
PinPlenty At(std::size_t free_mib, std::size_t reserve_mib) { pieces = free_mib * MiB; reserve = reserve_mib * MiB; return PinPlentyLook(); }
int main() {
    PinPlenty p = At(4000, 256);
    Want(!p.keep_all && !p.keep_zero && reports == 0, "off when it is not set");
    setenv("EDEN_CRAM_PIN_PLENTY_MIB", "896", 1);
    p = At(3700, 256); Want(p.keep_all && p.keep_zero, "3.7 GiB free: all kept");
    p = At(1500, 256); Want(p.keep_all && !p.keep_zero, "1.5 GiB: units of zeroes go, the others stay");
    p = At(640, 256); Want(p.keep_all && !pin_catch_up, "896 MiB with the reserve: still kept");
    pin_kept = 450 * MiB; pin_look_at = 700;
    p = At(600, 256); Want(!p.keep_all && pin_catch_up && pin_look_at == 0 && pin_kept == 0, "under it: a quick look from the first slot, the headroom's goal whole again");
    pin_look_at = 300;
    p = At(800, 256); Want(!p.keep_all && pin_look_at == 300, "160 MiB more: still packed, the look goes on where it was");
    p = At(900, 256); Want(p.keep_all && !pin_catch_up, "256 MiB more: kept again");
    p = At(0, 256); Want(!p.keep_all && !pin_catch_up, "no count to be had: as before, and nothing kept to hurry for");
    return fails != 0;
}
"""
with tempfile.TemporaryDirectory() as folder:
    cpp, exe = pathlib.Path(folder, 'check.cpp'), pathlib.Path(folder, 'check')
    cpp.write_text(program, encoding='latin-1')
    subprocess.run(['clang++-18', '-std=c++20', '-O1', '-w', '-fsanitize=address,undefined', str(cpp), '-o', str(exe)], check=True)
    sys.exit(subprocess.run(['prlimit', '--core=1:1', str(exe)]).returncode)
