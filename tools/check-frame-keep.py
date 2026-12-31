#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The frame path's blocks (EDEN_POOL_FRAME_MIB, src/guest_memory_service.inc): a renderer's request gets just the blocks its allocation lacks, none when
there are too few, and no block is lost or given twice with the keeper filling and several threads asking. The service's own functions on a model pool."""
import pathlib, re, subprocess, sys, tempfile
source = pathlib.Path(__file__).parents[1] / 'src/guest_memory_service.inc'
text = re.sub(r'#include "(guest_memory/[^"]+)"[^\n]*\n', lambda m: (source.parent / m[1]).read_text(encoding='latin-1'),
              source.read_text(encoding='latin-1'))   # with its parts in their places
def part(begin, end):
    at = text.index(begin)
    return text[at:text.index(end, at)]
code = part('constexpr std::size_t FrameKeepMost', 'void EmptyReserve() noexcept {') + part('bool FrameKeepServe(', '#endif')
program = r"""
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
constexpr std::size_t SparseSlot = 2u << 20, MiB = 1u << 20;
void Spin(std::atomic_flag& f) { while (f.test_and_set(std::memory_order_acquire)) std::this_thread::yield(); }
std::mutex m; std::set<std::int64_t> pool; std::size_t total;
std::int64_t sceKernelGetDirectMemorySize() { return 0; }
int sceKernelAllocateDirectMemory(std::int64_t, std::int64_t, std::size_t, std::size_t, int, std::int64_t* out) {
    const std::lock_guard l{m}; if (pool.empty()) return -1; *out = *pool.begin(); pool.erase(pool.begin()); return 0;
}
int sceKernelReleaseDirectMemory(std::int64_t at, std::size_t) { const std::lock_guard l{m}; return pool.insert(at).second ? 0 : -1; }
std::size_t PoolFreePieces() { const std::lock_guard l{m}; return pool.size() * SparseSlot; }
""" + code + r"""
int fails = 0;
void Want(bool ok, const char* what) { std::printf("%s: %s\n", ok ? "ok" : "FAILED", what); fails += !ok; }
int main() {
    setenv("EDEN_POOL_FRAME_MIB", "128", 1);
    for (int i = 0; i < 100; ++i) pool.insert(i);
    while (FrameKeepFill(PoolFreePieces(), 48 * MiB) != 0) {}
    Want(frame_keep_count == 64 && pool.size() == 36, "filled to 128 MiB, 48 MiB and more left in the pool");
    pool.clear();
    Want(FrameKeepServe((10 + 16) * MiB, 0) && PoolFreePieces() == 12 * MiB, "10 MiB asked for with an empty pool: 12 given");
    Want(!FrameKeepServe((8 + 16) * MiB, 0) && frame_keep_count == 58, "room in the pool and nothing freed: not these blocks' to help");
    Want(FrameKeepServe((8 + 16) * MiB, 2 * MiB) && frame_keep_count == 58, "enough came back just now: none given");
    pool.clear();
    Want(!FrameKeepServe((200 + 16) * MiB, 0) && frame_keep_count == 58, "more than there is: none given");
    (void)FrameKeepGive(FrameKeepMost * SparseSlot, false); pool.clear();
    for (int i = 0; i < 80; ++i) pool.insert(i);
    std::vector<std::thread> threads; std::atomic<bool> stop{false};
    threads.emplace_back([&] { while (!stop) FrameKeepFill(PoolFreePieces(), 8 * MiB); });
    for (int t = 0; t < 3; ++t) threads.emplace_back([&, t] { for (int i = 0; i < 20000; ++i) { if (t) FrameKeepServe((t * 6 + 16) * MiB, 0); else FrameKeepGive(SparseSlot, false); } });
    for (int t = 1; t < 4; ++t) threads[t].join();
    stop = true; threads[0].join();
    (void)FrameKeepGive(FrameKeepMost * SparseSlot, false);
    Want(pool.size() == 80, "four threads: every block is in the pool again, once");
    return fails != 0;
}
"""
with tempfile.TemporaryDirectory() as folder:
    cpp, exe = pathlib.Path(folder, 'check.cpp'), pathlib.Path(folder, 'check')
    cpp.write_text(program, encoding='latin-1')
    subprocess.run(['clang++-18', '-std=c++20', '-O1', '-w', '-pthread', '-fsanitize=thread', str(cpp), '-o', str(exe)], check=True)
    sys.exit(subprocess.run(['prlimit', '--core=1:1', str(exe)]).returncode)
