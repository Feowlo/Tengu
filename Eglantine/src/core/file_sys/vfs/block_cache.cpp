// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "core/file_sys/vfs/block_cache.h"
#include "core/file_sys/vfs/vfs.h"

namespace FileSys::BlockCache {

namespace {

using Clock = std::chrono::steady_clock;

struct Block {
    u64 key;
    std::size_t index; // its place in the file, in blocks
    std::size_t got;   // its bytes: fewer than a block at the file's end
    u64 used;
    std::shared_ptr<u8[]> bytes; // (a reader copies from it without the lock)
};

struct Seen {
    u64 key;
    std::size_t index;
};

struct Counts {
    u64 small, bytes, onward, near, kept, blocks;
};

class Cache {
public:
    std::size_t Read(const VfsFile& file, u64 key, u8* data, std::size_t length, std::size_t offset) {
        std::unique_lock lock{mutex};
        Look();
        if (length == 0 || length > size / 4) {
            lock.unlock();
            return file.Read(data, length, offset);
        }
        ++counts.small;
        counts.bytes += length;
        counts.onward += key == last_key && offset == last_end ? 1 : 0;
        last_key = key;
        last_end = offset + length;

        const std::size_t block_size = size, index = offset / block_size, within = offset % block_size;
        if (within + length > block_size) { // (over a block's end: read as it is)
            lock.unlock();
            return file.Read(data, length, offset);
        }
        if (const auto held = Find(key, index); held != nullptr) {
            const std::size_t got = held->got;
            const std::shared_ptr<u8[]> bytes = held->bytes;
            ++counts.kept;
            lock.unlock();
            return Copy(data, bytes.get(), got, within, length);
        }
        const bool near = SeenLately(key, index);
        counts.near += near ? 1 : 0;
        if (!near || keep == 0) {
            lock.unlock();
            return file.Read(data, length, offset);
        }
        lock.unlock();

        const std::shared_ptr<u8[]> bytes{new u8[block_size]};
        const std::size_t got = std::min(file.Read(bytes.get(), block_size, index * block_size), block_size);
        if (got < within + length) { // (the file's end, or a read that failed: the file itself answers)
            return file.Read(data, length, offset);
        }
        lock.lock();
        if (keep != 0 && size == block_size && Find(key, index) == nullptr) {
            while (blocks.size() >= keep) {
                blocks.erase(std::min_element(blocks.begin(), blocks.end(),
                                              [](const Block& a, const Block& b) { return a.used < b.used; }));
            }
            blocks.push_back({key, index, got, ++clock, bytes});
            ++counts.blocks;
        }
        lock.unlock();
        return Copy(data, bytes.get(), got, within, length);
    }

private:
    static std::size_t Copy(u8* data, const u8* bytes, std::size_t got, std::size_t within, std::size_t length) {
        const std::size_t there = within < got ? std::min(length, got - within) : 0;
        std::memcpy(data, bytes + within, there);
        return there;
    }

    Block* Find(u64 key, std::size_t index) { // (mutex)
        for (Block& block : blocks) {
            if (block.index == index && block.key == key) {
                block.used = ++clock;
                return &block;
            }
        }
        return nullptr;
    }

    bool SeenLately(u64 key, std::size_t index) { // (mutex) and noted, if not
        for (const Seen& one : seen) {
            if (one.index == index && one.key == key) {
                return true;
            }
        }
        seen[next_seen++ % seen.size()] = {key, index};
        return false;
    }

    void Look() { // (mutex) the switches and the line, once a second
        const auto now = Clock::now();
        if (now < look_again) {
            return;
        }
        look_again = now + std::chrono::seconds{1};
        if (counts.small >= 256) {
            std::fprintf(stderr,
                         "EDEN_FS_SMALL reads=%llu KiB=%llu onward=%llu near=%llu from_blocks=%llu blocks_read=%llu held=%zu "
                         "of %zu x %zuKiB\n",
                         static_cast<unsigned long long>(counts.small), static_cast<unsigned long long>(counts.bytes >> 10),
                         static_cast<unsigned long long>(counts.onward), static_cast<unsigned long long>(counts.near),
                         static_cast<unsigned long long>(counts.kept), static_cast<unsigned long long>(counts.blocks),
                         blocks.size(), keep, size >> 10);
        }
        counts = {};
        const char* const many = std::getenv("EDEN_FS_BLOCKS");
        const char* const kib = std::getenv("EDEN_FS_BLOCK_KIB");
        keep = many != nullptr ? std::min<std::size_t>(std::strtoull(many, nullptr, 10), 256) : 64;
        const std::size_t wanted =
            std::clamp<std::size_t>(kib != nullptr ? std::strtoull(kib, nullptr, 10) : 16, 16, 256) << 10;
        if (wanted != size) {
            size = wanted;
            blocks.clear();
            seen.fill({});
        }
        while (blocks.size() > keep) {
            blocks.pop_back();
        }
    }

    std::mutex mutex;
    std::vector<Block> blocks;
    std::array<Seen, 64> seen{}; // (key 0: none)
    std::size_t next_seen{0};
    u64 clock{0};
    std::size_t keep{0}, size{64 << 10};
    u64 last_key{0};
    std::size_t last_end{0};
    Counts counts{};
    Clock::time_point look_again{};
};

} // namespace

u64 NewKey() {
    static std::atomic<u64> next{0};
    return next.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::size_t Read(const VfsFile& file, u64 key, u8* data, std::size_t length, std::size_t offset) {
    static Cache cache;
    return cache.Read(file, key, data, length, offset);
}

} // namespace FileSys::BlockCache
