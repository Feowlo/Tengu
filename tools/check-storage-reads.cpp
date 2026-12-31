// SPDX-License-Identifier: GPL-3.0-or-later
// The reads of a game's files, two parts of them alone (built by check-storage-reads.sh):
//  - the table of an updated file (fssystem_bucket_tree.cpp, EDEN_FS_NODE_CACHE): what a tree made here answers, with
//    its nodes kept and without, against the plain list it was made from; and that keeping them saves reads.
//  - small reads from kept blocks (block_cache.cpp, EDEN_FS_BLOCKS): the bytes, off and on, several readers and files at
//    once, reads over the end; that reads close together need far fewer of the storage, and scattered ones no more bytes.
//  - large reads in parts (parallel_read.cpp, EDEN_FS_PARALLEL): the bytes, reads over the end, several readers at once.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "common/fs/file.h"
#include "core/file_sys/fssystem/fssystem_indirect_storage.h"
#include "core/file_sys/vfs/block_cache.h"
#include "core/file_sys/vfs/parallel_read.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #x); std::_Exit(1); } } while (0)

namespace {
std::atomic<unsigned long> reads{0};

class Bytes final : public FileSys::VfsFile {
public:
    explicit Bytes(std::vector<u8> data_) : data{std::move(data_)} {}
    std::string GetName() const override { return "bytes"; }
    std::size_t GetSize() const override { return data.size(); }
    bool Resize(std::size_t) override { return false; }
    FileSys::VirtualDir GetContainingDirectory() const override { return nullptr; }
    bool IsWritable() const override { return false; }
    bool IsReadable() const override { return true; }
    std::size_t Read(u8* out, std::size_t length, std::size_t offset) const override {
        reads.fetch_add(1, std::memory_order_relaxed);
        if (offset >= data.size()) return 0;
        const std::size_t got = std::min(length, data.size() - offset);
        std::memcpy(out, data.data() + offset, got);
        return got;
    }
    std::size_t Write(const u8*, std::size_t, std::size_t) override { return 0; }
    bool Rename(std::string_view) override { return false; }

private:
    std::vector<u8> data;
};

using Entry = FileSys::IndirectStorage::Entry;
using Tree = FileSys::BucketTree;
constexpr std::size_t Node = FileSys::IndirectStorage::NodeSize;
constexpr int PerSet = (Node - 16) / sizeof(Entry), PerOffsets = (Node - 16) / 8;

struct Table {
    std::vector<Entry> entries;
    s64 end = 0;
    FileSys::VirtualFile nodes, sets;
};

template <typename T>
void Put(std::vector<u8>& to, std::size_t at, const T& value) {
    std::memcpy(to.data() + at, &value, sizeof value);
}

// A table of `count` pieces as the console maker's tools write it: the entry sets, the offsets of the sets, and over those a
// first node, which also holds the offsets of the first sets after its own when it has room.
// (The pieces that stay as in the game's first version lie there where they lie now: reads run on over small changed ones.)
Table MakeTable(int count, u32 largest, std::mt19937& random) {
    Table table;
    s64 at = 0, changed = 0;
    for (int i = 0; i < count; ++i) {
        Entry entry{};
        const int storage = static_cast<int>(random() % 3 == 0);
        entry.SetVirtualOffset(at);
        entry.SetPhysicalOffset(storage == 0 ? at : changed);
        entry.storage_index = storage;
        table.entries.push_back(entry);
        const s64 size = 16 * (1 + random() % largest);
        at += size;
        changed += storage == 0 ? 0 : size;
    }
    table.end = at;
    const int sets = (count + PerSet - 1) / PerSet;
    std::vector<u8> bytes(static_cast<std::size_t>(sets) * Node);
    const auto start_of = [&](int set) { return set >= sets ? table.end : table.entries[set * PerSet].GetVirtualOffset(); };
    for (int set = 0; set < sets; ++set) {
        const int first = set * PerSet, here = std::min(PerSet, count - first);
        Put(bytes, set * Node, Tree::NodeHeader{set, here, start_of(set + 1)});
        for (int i = 0; i < here; ++i) Put(bytes, set * Node + 16 + i * sizeof(Entry), table.entries[first + i]);
    }
    table.sets = std::make_shared<Bytes>(std::move(bytes));
    std::vector<u8> nodes(FileSys::IndirectStorage::QueryNodeStorageSize(count));
    const int below = static_cast<int>(nodes.size() / Node) - 1;
    if (below == 0) {
        Put(nodes, 0, Tree::NodeHeader{0, sets, table.end});
        for (int i = 0; i < sets; ++i) Put(nodes, 16 + i * 8, start_of(i));
    } else {
        const int on_top = PerOffsets - below; // the first sets' offsets, after the nodes' own
        Put(nodes, 0, Tree::NodeHeader{0, below, table.end});
        for (int i = 0; i < on_top; ++i) Put(nodes, 16 + (below + i) * 8, start_of(i));
        for (int node = 0; node < below; ++node) {
            const int first = on_top + node * PerOffsets, here = std::min(PerOffsets, sets - first);
            Put(nodes, 16 + node * 8, start_of(first));
            Put(nodes, (node + 1) * Node, Tree::NodeHeader{node, here, start_of(first + here)});
            for (int i = 0; i < here; ++i) Put(nodes, (node + 1) * Node + 16 + i * 8, start_of(first + i));
        }
    }
    table.nodes = std::make_shared<Bytes>(std::move(nodes));
    return table;
}

// Content whose every byte tells the storage and the place it came from.
std::vector<u8> Content(int storage, s64 size) {
    std::vector<u8> data(static_cast<std::size_t>(size));
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<u8>((i * 131 + (i >> 8) * 7 + storage * 97) & 255);
    return data;
}

unsigned long TreeReads(const Table& table, const char* keep, int threads) {
    setenv("EDEN_FS_NODE_CACHE", keep, 1);
    // (The switch is looked at once a second.)
    std::this_thread::sleep_for(std::chrono::milliseconds{1100});
    s64 sizes[2] = {0, 0};
    for (std::size_t i = 0; i < table.entries.size(); ++i) {
        const Entry& entry = table.entries[i];
        const s64 next = i + 1 < table.entries.size() ? table.entries[i + 1].GetVirtualOffset() : table.end;
        sizes[entry.storage_index] = entry.GetPhysicalOffset() + next - entry.GetVirtualOffset();
    }
    const std::vector<u8> content[2] = {Content(0, sizes[0]), Content(1, sizes[1])};
    std::vector<u8> whole(static_cast<std::size_t>(table.end));
    for (std::size_t i = 0; i < table.entries.size(); ++i) {
        const Entry& entry = table.entries[i];
        const s64 from = entry.GetVirtualOffset();
        const s64 next = i + 1 < table.entries.size() ? table.entries[i + 1].GetVirtualOffset() : table.end;
        std::memcpy(whole.data() + from, content[entry.storage_index].data() + entry.GetPhysicalOffset(), next - from);
    }
    FileSys::IndirectStorage storage;
    CHECK(storage.Initialize(table.nodes, table.sets, static_cast<s32>(table.entries.size())).IsSuccess());
    storage.SetStorage(0, std::make_shared<Bytes>(content[0]));
    storage.SetStorage(1, std::make_shared<Bytes>(content[1]));
    reads = 0;
    const auto reader = [&](unsigned seed) {
        std::mt19937 random{seed};
        std::vector<u8> out(64 << 10);
        s64 at = 0;
        for (int i = 0; i < 300; ++i) {
            if (i % 10 == 0) at = static_cast<s64>(random() % static_cast<u32>(table.end)); // (mostly one after another, as games read)
            const std::size_t size = static_cast<std::size_t>(std::min<s64>(table.end - at, 1 + random() % out.size()));
            CHECK(storage.Read(out.data(), size, static_cast<std::size_t>(at)) == size);
            CHECK(std::memcmp(out.data(), whole.data() + at, size) == 0);
            at = (at + static_cast<s64>(size)) % table.end;
        }
    };
    std::vector<std::thread> others;
    for (int i = 1; i < threads; ++i) others.emplace_back(reader, 100 + i);
    reader(100);
    for (auto& other : others) other.join();
    return reads;
}

void Parallel(const std::string& path) {
    std::vector<u8> data((3 << 20) + 12345);
    std::mt19937 random{5};
    for (u8& byte : data) byte = static_cast<u8>(random());
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile};
    CHECK(file.IsOpen());
    for (const char* helpers : {"0", "3"}) {
        setenv("EDEN_FS_PARALLEL", helpers, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds{1100});
        const auto reader = [&](unsigned seed) {
            std::mt19937 mine{seed};
            std::vector<u8> out(1 << 20);
            for (int i = 0; i < 400; ++i) {
                const std::size_t at = mine() % (data.size() + 5000), size = 1 + mine() % out.size();
                const std::size_t there = at < data.size() ? std::min(size, data.size() - at) : 0;
                CHECK(FileSys::ReadAtInParallel(file, out.data(), size, static_cast<s64>(at)) == there);
                CHECK(std::memcmp(out.data(), data.data() + std::min(at, data.size()), there) == 0);
            }
        };
        std::vector<std::thread> readers;
        for (unsigned i = 0; i < 4; ++i) readers.emplace_back(reader, i);
        for (auto& one : readers) one.join();
    }
}

void Blocks(const char* kib, unsigned long most) { // (most: the reads a MiB in small pieces may take with blocks of that size)
    setenv("EDEN_FS_BLOCK_KIB", kib, 1);
    std::mt19937 random{7};
    std::vector<u8> one((8 << 20) + 777), two((1 << 20) + 5);
    for (u8& byte : one) byte = static_cast<u8>(random());
    for (u8& byte : two) byte = static_cast<u8>(random());
    const Bytes files[] = {Bytes{one}, Bytes{two}};
    const std::vector<u8>* const plain[] = {&one, &two};
    const u64 keys[] = {FileSys::BlockCache::NewKey(), FileSys::BlockCache::NewKey()};
    unsigned long small[3] = {};
    int run = 0;
    for (const char* blocks : {"0", "4", "32"}) {
        setenv("EDEN_FS_BLOCKS", blocks, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds{1100});
        const auto check = [&](int file, std::size_t at, std::size_t size, std::vector<u8>& out) {
            const auto& data = *plain[file];
            const std::size_t there = at < data.size() ? std::min(size, data.size() - at) : 0;
            CHECK(FileSys::BlockCache::Read(files[file], keys[file], out.data(), size, at) == there);
            CHECK(std::memcmp(out.data(), data.data() + std::min(at, data.size()), there) == 0);
        };
        const auto reader = [&](unsigned seed) {
            std::mt19937 mine{seed};
            std::vector<u8> out(100 << 10);
            for (int i = 0; i < 6000; ++i) {
                const int file = static_cast<int>(mine() % 2);
                const std::size_t size = mine() % 8 == 0 ? mine() % out.size() : mine() % 3000, all = plain[file]->size();
                check(file, mine() % 4 == 0 ? all - mine() % 5000 : mine() % (all / (1 + mine() % 40)), size, out);
            }
        };
        std::vector<std::thread> readers;
        for (unsigned i = 0; i < 4; ++i) readers.emplace_back(reader, i);
        for (auto& other : readers) other.join();

        // A table read piece after piece.
        std::vector<u8> out(1 << 10);
        unsigned long before = reads.load();
        for (std::size_t at = 2 << 20; at < (3 << 20); at += 700) check(0, at, 700, out);
        small[run++] = reads.load() - before;
        // Small reads each in a block of its own: as many reads as without.
        before = reads.load();
        const u64 fresh = FileSys::BlockCache::NewKey();
        for (std::size_t i = 0; i < 120; ++i) CHECK(FileSys::BlockCache::Read(files[0], fresh, out.data(), 600, ((i * 37) % 128) << 16) == 600);
        CHECK(reads.load() - before == 120);
    }
    std::printf("1498 small reads in a row: %lu of the storage without kept blocks, %lu with 4, %lu with 32\n", small[0], small[1], small[2]);
    CHECK(small[0] == 1498 && small[1] < most && small[2] < most);
}
} // namespace

int main(int, char** argv) {
    std::mt19937 random{1};
    // One set, one level of offsets, two levels (more sets than one node of offsets holds).
    for (const int count : {5, PerSet * 40 + 3, PerSet * (PerOffsets + 30) + 7}) {
        const Table table = MakeTable(count, count > 1'000'000 ? 2 : 64, random);
        const unsigned long before = TreeReads(table, "0", 1), kept = TreeReads(table, "8", 1), small = TreeReads(table, "1", 1);
        std::printf("a table of %d pieces: %lu reads without kept nodes, %lu with 8, %lu with 1\n", count, before, kept, small);
        CHECK(kept < before);
        TreeReads(table, "3", 4);
    }
    Parallel(std::string{argv[1]} + "/large.bin");
    Blocks("64", 60);
    Blocks("16", 200); // (64 blocks, each one missed read and one of the block)
    std::puts("storage reads PASS");
}
