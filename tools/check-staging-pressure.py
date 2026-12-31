#!/usr/bin/env python3
"""The staging buffers let go under memory pressure (vk_staging_buffer_pool.cpp, vk_staging_buffer_entries.h): those the
GPU is done with, never one in flight or handed out deferred."""
from pathlib import Path
import subprocess
import tempfile
from eglantine_source import EGLANTINE, source as eglantine_source  # the core, part of this repository

source = eglantine_source('src/video_core/renderer_vulkan/vk_staging_buffer_pool.cpp')


def method(name):
    start = source.index('void StagingBufferPool::' + name + '() {')
    return source[start:source.index('\n}\n', start) + 3]


code = r"""
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>
#include "video_core/renderer_vulkan/vk_staging_buffer_entries.h"
struct StagingBufferPool {
    struct StagingBuffer {
        u64 index;
        u64 tick;
        bool retired = false;
    };
    using StagingBuffers = Vulkan::StagingBufferEntries<StagingBuffer>;
    using StagingBuffersCache = std::array<StagingBuffers, 3>;
    u64 completed = 10;
    bool IsFree(u64 tick) const { return tick <= completed; }
    StagingBuffersCache device_local_cache, upload_cache, download_cache;
    void ReleaseIdleBuffers();
    void ReleaseCompleted();
};
""" + method('ReleaseCompleted') + method('ReleaseIdleBuffers') + r"""
int main() {
    StagingBufferPool pool;
    const auto each = [&](auto&& f) {
        for (auto* cache : {&pool.device_local_cache, &pool.upload_cache, &pool.download_cache})
            for (auto& level : *cache) f(level);
    };
    each([](auto& level) {
        level.entries = {{1, 9}, {3, 11}, {4, 10}};
        level.deferred.emplace(2, StagingBufferPool::StagingBuffer{2, 1}); // handed out: its old tick says nothing
        level.iterate_index = 3;
        level.delete_index = 2;
    });
    for (int pressure = 0; pressure < 2; ++pressure) { // the second time finds nothing more
        pool.ReleaseCompleted();
        each([](auto& level) {
            assert(level.entries.size() == 1 && level.entries[0].index == 3);
            assert(level.deferred.size() == 1 && level.deferred.contains(2));
            assert(level.iterate_index <= level.entries.size() && level.delete_index < level.entries.size());
        });
    }
    pool.completed = 11;
    pool.ReleaseCompleted();
    each([](auto& level) {
        assert(level.entries.empty() && level.deferred.size() == 1);
        assert(level.RetireDeferred(2, 12)); // given back, and used by the GPU until 12
        assert(!level.RetireDeferred(2, 12));
    });
    pool.ReleaseCompleted();
    each([](auto& level) { assert(level.entries.size() == 1 && level.deferred.empty()); });
    pool.completed = 12;
    pool.ReleaseCompleted();
    each([](auto& level) {
        assert(level.entries.empty() && level.deferred.empty());
        assert(level.iterate_index == 0 && level.delete_index == 0);
    });
}
"""
with tempfile.TemporaryDirectory(prefix='eglantine-staging-pressure-') as directory:
    source_path = Path(directory) / 'check.cpp'
    executable = Path(directory) / 'check'
    source_path.write_text(code)
    subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I' + str(EGLANTINE / 'src'), str(source_path), '-o', str(executable)], check=True)
    subprocess.run([str(executable)], check=True, timeout=10)
print('Staging pressure: PASS completed-only reclamation, deferred/in-flight references, cache cursors and repeated cleanup')
