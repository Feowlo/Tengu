// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for one_file_size.h with made-up files: equal ones counted once, what each update adds, the compressed size
// against every file really compressed, a stop and a failed read.
#include "one_file_size.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))
using namespace Eden::OneFile;

int main() {
    std::mt19937 dice(7);
    std::vector<std::string> data;
    std::vector<Item> items;
    const auto add = [&](unsigned package, std::string content) {
        items.push_back({content.size(), package});
        data.push_back(std::move(content));
    };
    const auto made = [&](std::size_t size, unsigned range) {
        std::string out(size, '\0');
        for (char& c : out) c = static_cast<char>(dice() % range);
        return out;
    };
    // A base; an update with two files changed (one of the same size) and one new; an update that keeps one of those.
    std::vector<std::string> base;
    for (int i = 0; i < 60; ++i) base.push_back(made(100'000 + dice() % 900'000, i % 3 ? 12 : 256));
    base.push_back("");
    for (const auto& file : base) add(0, file);
    std::vector<std::string> first = base;
    first[3] = made(base[3].size(), 256);
    first[4] = made(777'777, 12);
    first.push_back(made(500'001, 256));
    for (const auto& file : first) add(1, file);
    std::vector<std::string> second = first;
    second[5] = made(600'003, 256);
    for (const auto& file : second) add(2, file);

    std::uint64_t base_bytes = 0, real = 0;
    std::set<std::string> once;
    for (const auto& file : base) base_bytes += file.size();
    for (const auto& file : data)
        if (once.insert(file).second) {
            std::string packed(ZSTD_compressBound(file.size()), '\0');
            real += std::min(ZSTD_compress(packed.data(), packed.size(), file.data(), file.size(), kLevel), file.size());
        }
    bool bad = false;
    const Read read = [&](std::size_t i, unsigned char* to, std::size_t size, std::uint64_t at) {
        CHECK(at + size <= data[i].size());
        std::memcpy(to, data[i].data() + at, size);
        return !bad;
    };
    std::uint64_t last = 0, total = 0;
    Watcher watch;
    watch.progress = [&](std::uint64_t done, std::uint64_t of) { CHECK(done >= last && done <= of); last = done; total = of; };
    const Size size = Measure(items, read, watch);
    const std::uint64_t table = items.size() * kRecord;
    CHECK(size.whole && last == total && size.packages.size() == 3);
    CHECK(size.packages[0].added == base_bytes && size.packages[0].bytes == base_bytes);
    CHECK(size.packages[1].added == base[3].size() + 777'777 + 500'001);
    CHECK(size.packages[2].added == 600'003);
    CHECK(size.shared == base_bytes + size.packages[1].added + size.packages[2].added + table);
    const double off = std::abs(static_cast<double>(size.packed) - static_cast<double>(real + table)) / static_cast<double>(real);
    std::printf("shared %llu, compressed %llu, really %llu (%.1f %% off)\n", static_cast<unsigned long long>(size.shared),
                static_cast<unsigned long long>(size.packed), static_cast<unsigned long long>(real), off * 100);
    CHECK(off < 0.08);

    bad = true;
    CHECK(!Measure(items, read, {}).whole);
    bad = false;
    int asked = 0;
    watch.progress = {};
    watch.stop = [&] { return ++asked > 20; };
    CHECK(!Measure(items, read, watch).whole);
    CHECK(Measure({}, read, {}).whole);
    std::puts("one_file_size PASS");
    return 0;
}
