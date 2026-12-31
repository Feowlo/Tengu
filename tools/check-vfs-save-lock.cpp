// SPDX-License-Identifier: GPL-3.0-or-later
// The host file system (vfs_real.cpp) under a slow save: how long other files wait for it, and whether
// every file stays right with writers, readers, open/close churn past the cache limit, delete, rename
// and failed closes at once. Built by check-vfs-save-lock.sh; fwrite and fclose are wrapped by the linker.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "common/fs/file.h"
#include "core/file_sys/vfs/vfs_real.h"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using FileSys::OpenMode;
namespace stdfs = std::filesystem;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #x); std::_Exit(1); } } while (0)

// The slow storage: a write of a thread that asked for it stops halfway, a close before it flushes.
static thread_local int slow_write_ms = 0;
static std::atomic<int> slow_close_ms{0}, fail_closes{0}, closing{0};
extern "C" size_t __real_fwrite(const void*, size_t, size_t, FILE*);
extern "C" int __real_fclose(FILE*);
extern "C" size_t __wrap_fwrite(const void* data, size_t size, size_t count, FILE* file) {
    if (slow_write_ms == 0 || size != 1) return __real_fwrite(data, size, count, file);
    const size_t half = count / 2;
    size_t done = __real_fwrite(data, 1, half, file);
    std::this_thread::sleep_for(std::chrono::milliseconds(slow_write_ms));
    return done + __real_fwrite(static_cast<const char*>(data) + half, 1, count - half, file);
}
extern "C" int __wrap_fclose(FILE* file) {
    if (const int ms = slow_close_ms.exchange(0)) {
        closing = 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        closing = 0;
    }
    const int result = __real_fclose(file);
    int left = fail_closes.load();
    while (left > 0 && !fail_closes.compare_exchange_weak(left, left - 1)) {}
    return left > 0 ? EOF : result;
}

static std::string root;
static std::string At(const std::string& name) { return root + "/" + name; }
static void Put(const std::string& name, size_t size, u8 value) {
    std::vector<u8> data(size, value);
    FILE* f = std::fopen(At(name).c_str(), "wb");
    CHECK(f && __real_fwrite(data.data(), 1, size, f) == size && __real_fclose(f) == 0);
}
static bool Uniform(const std::vector<u8>& data, size_t size) {
    for (size_t i = 1; i < size; ++i) if (data[i] != data[0]) return false;
    return true;
}
static double Ms(Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); }

// How long each kind of access to another file takes while a save's writes take 100 ms each.
static void Latency() {
    FileSys::RealVfsFilesystem fs{64};
    Put("asset", 1 << 20, 7);
    Put("other_save", 4096, 8);
    for (int i = 0; i < 400; ++i) Put("fresh" + std::to_string(i), 16, 9);
    const auto asset = fs.OpenFile(At("asset"));
    const auto other = fs.OpenFile(At("other_save"), OpenMode::ReadWrite);
    const auto save = fs.CreateFile(At("save"));
    CHECK(asset && other && save);
    std::atomic<bool> stop{false};
    struct Kind { const char* name; std::function<void(int)> run; double longest = 0, total = 0; int count = 0; };
    std::vector<Kind> kinds;
    std::vector<u8> a(65536), b(4096), c(65536);
    kinds.push_back({"read of a read-only file", [&](int i) { CHECK(asset->Read(a.data(), a.size(), (i % 16) * 65536) == a.size() && a[9] == 7); }});
    kinds.push_back({"read of another writable file", [&](int) { CHECK(other->Read(b.data(), 4096, 0) == 4096 && b[9] == 8); }});
    kinds.push_back({"size of another file", [&](int) { CHECK(other->GetSize() == 4096); }});
    kinds.push_back({"open, read, close of a new file", [&](int i) { auto f = fs.OpenFile(At("fresh" + std::to_string(i % 400))); u8 v = 0; CHECK(f && f->Read(&v, 1, 3) == 1 && v == 9); }});
    kinds.push_back({"read of the save itself", [&](int) { CHECK(save->Read(c.data(), c.size(), 0) <= c.size()); }});
    std::vector<std::thread> threads;
    for (auto& kind : kinds) threads.emplace_back([&] {
        while (!stop) {
            const auto from = Clock::now();
            kind.run(kind.count++);
            const double ms = Ms(from);
            kind.longest = std::max(kind.longest, ms), kind.total += ms;
            std::this_thread::sleep_for(1ms);
        }
    });
    std::vector<u8> data(1 << 20, 1);
    slow_write_ms = 100;
    for (int i = 0; i < 15; ++i) { CHECK(save->Write(data.data(), data.size(), 0) == data.size()); std::this_thread::sleep_for(20ms); }
    slow_write_ms = 0;
    stop = true;
    for (auto& t : threads) t.join();
    std::printf("behind writes of 100 ms:\n");
    for (auto& kind : kinds) std::printf("  %-34s longest %7.2f ms  mean %6.2f ms  (%d)\n", kind.name, kind.longest, kind.total / kind.count, kind.count);

    // A written file's last user goes: its close is slow.
    auto last = fs.CreateFile(At("last"));
    CHECK(last->Write(data.data(), 100, 0) == 100);
    slow_close_ms = 200;
    std::thread closer([&] { last.reset(); });
    while (!closing) std::this_thread::yield();
    auto from = Clock::now();
    CHECK(asset->Read(a.data(), a.size(), 0) == a.size());
    std::printf("behind a close of 200 ms:\n  %-34s         %7.2f ms\n", "read of another file", Ms(from));
    from = Clock::now();
    const auto again = fs.OpenFile(At("last"));
    CHECK(again && again->GetSize() == 100);
    std::printf("  %-34s         %7.2f ms\n", "open of the file being closed", Ms(from));
    closer.join();
}

// One thing at a time, with a known answer.
static void Cases() {
    std::vector<u8> data(1 << 20, 1), got(1 << 20);
    {   // Evicted in the middle of a write: the only slot is taken by a file in use.
        FileSys::RealVfsFilesystem fs{1};
        Put("b", 100, 5);
        const auto a = fs.CreateFile(At("a"));
        const auto b = fs.OpenFile(At("b"));
        std::thread writer([&] { slow_write_ms = 150; CHECK(a->Write(data.data(), data.size(), 0) == data.size()); });
        std::this_thread::sleep_for(50ms);
        CHECK(b->Read(got.data(), 100, 0) == 100 && got[99] == 5);
        writer.join();
        CHECK(a->Read(got.data(), got.size(), 0) == got.size() && got == data);
        CHECK(b->Read(got.data(), 100, 0) == 100 && a->GetSize() == data.size());
    }
    {   // The close fails: by the last user, and by the cache for another file's sake.
        FileSys::RealVfsFilesystem fs{1};
        stdfs::create_directories(At("s1")); stdfs::create_directories(At("s2"));
        const auto one = fs.OpenDirectory(At("s1"), OpenMode::ReadWrite), two = fs.OpenDirectory(At("s2"), OpenMode::ReadWrite);
        const auto failed_one = one->WatchWritebackErrors(), failed_two = two->WatchWritebackErrors();
        auto f = one->CreateFile("f");
        CHECK(f->Write(data.data(), 10, 0) == 10 && f->Flush());
        fail_closes = 1;
        CHECK(fs.OpenFile(At("b"))->Read(got.data(), 1, 0) == 1); // evicts f
        CHECK(fail_closes == 0 && failed_one->load() && !failed_two->load());
        CHECK(!f->Flush());
        CHECK(f->Flush());
        auto g = two->CreateFile("g");
        CHECK(g->Write(data.data(), 10, 0) == 10);
        fail_closes = 1;
        g.reset();
        CHECK(fail_closes == 0 && failed_two->load());
        const auto failed_again = two->WatchWritebackErrors();
        g = two->CreateFile("g");
        CHECK(g->Write(data.data(), 10, 0) == 10);
        fail_closes = 1;
        CHECK(g->Rename("g2") && failed_again->load() && !g->Flush());
    }
    {   // Delete, rename and create wait for a write of that file, and keep what they should.
        FileSys::RealVfsFilesystem fs{8};
        for (int what = 0; what < 3; ++what) {
            auto f = fs.CreateFile(At("w"));
            std::atomic<bool> written{false};
            std::thread writer([&] { slow_write_ms = 100; CHECK(f->Write(data.data(), data.size(), 0) == data.size()); written = true; });
            std::this_thread::sleep_for(30ms);
            if (what == 0) CHECK(fs.DeleteFile(At("w")) && !fs.OpenFile(At("w")));
            if (what == 1) CHECK(fs.MoveFile(At("w"), At("w2")) && fs.OpenFile(At("w2"))->GetSize() == data.size() && !fs.OpenFile(At("w")));
            if (what == 2) CHECK(fs.CreateFile(At("w"))->GetSize() == 0);
            writer.join();
            CHECK(written);
            f.reset();
            if (what == 2) CHECK(stdfs::file_size(At("w")) == 0);
        }
        // An old handle's buffered end does not land in the file that replaces it.
        auto old = fs.CreateFile(At("r"));
        CHECK(old->Write(data.data(), 100, 5000) == 100);
        auto now = fs.CreateFile(At("r"));
        old.reset();
        CHECK(now->GetSize() == 0);
    }
    std::printf("cases passed\n");
}

static void Stress(int seconds) {
    constexpr int Assets = 40, Saves = 3;
    constexpr size_t Block = 65536;
    FileSys::RealVfsFilesystem fs{8};
    for (int i = 0; i < Assets; ++i) Put("asset" + std::to_string(i), 9000 + i, static_cast<u8>(i));
    std::vector<FileSys::VirtualFile> saves;
    for (int i = 0; i < Saves; ++i) { Put("live" + std::to_string(i), Block, 0); saves.push_back(fs.OpenFile(At("live" + std::to_string(i)), OpenMode::ReadWrite)); }
    Put("shared", 1000, 1);
    Put("game", 3000, 1);
    std::atomic<bool> stop{false};
    std::atomic<unsigned long long> writes{0}, reads{0}, opens{0}, moves{0};
    std::vector<std::thread> threads;
    // One writer a file: the block is one value, and it only goes up.
    for (int i = 0; i < Saves; ++i) threads.emplace_back([&, i] {
        std::vector<u8> data(Block);
        for (int n = 1; !stop; ++n) {
            std::memset(data.data(), n, Block);
            slow_write_ms = n % 7 == 0 ? 3 : 0;
            CHECK(saves[i]->Write(data.data(), Block, 0) == Block);
            if (n % 5 == 0) CHECK(saves[i]->Flush());
            if (n % 11 == 0) CHECK(saves[i]->Resize(Block));
            ++writes;
        }
    });
    for (int t = 0; t < 2; ++t) threads.emplace_back([&, t] { // the same files
        std::vector<u8> data(Block);
        for (int n = t; !stop; ++n) {
            CHECK(saves[n % Saves]->Read(data.data(), Block, 0) == Block && Uniform(data, Block));
            CHECK(saves[n % Saves]->GetSize() == Block);
            ++reads;
        }
    });
    for (int t = 0; t < 3; ++t) threads.emplace_back([&, t] { // other files, five times more than the cache holds
        std::minstd_rand random(t + 1);
        std::vector<FileSys::VirtualFile> held(6);
        std::vector<u8> data(10000);
        while (!stop) {
            const int i = random() % Assets;
            auto& f = held[random() % held.size()];
            f = fs.OpenFile(At("asset" + std::to_string(i)));
            CHECK(f && f->GetSize() == 9000u + i);
            CHECK(f->Read(data.data(), data.size(), 0) == 9000u + i && data[0] == static_cast<u8>(i) && Uniform(data, 9000 + i));
            ++opens;
        }
    });
    // One path opened, written in the stream's buffer and closed by some, read by others: who opens it
    // after a write reads that write, also while the writer's handle is being closed.
    std::mutex shared_order;
    std::atomic<u32> shared_written{0};
    CHECK(fs.OpenFile(At("shared"), OpenMode::ReadWrite)->Write(std::vector<u8>(1000).data(), 1000, 0) == 1000);
    for (int t = 0; t < 2; ++t) threads.emplace_back([&] {
        std::vector<u32> data(250);
        while (!stop) {
            std::unique_lock one{shared_order}; // (one writer at a time; the readers do not wait for it)
            const u32 n = shared_written + 1;
            std::fill(data.begin(), data.end(), n);
            auto f = fs.OpenFile(At("shared"), OpenMode::ReadWrite);
            CHECK(f && f->Write(reinterpret_cast<const u8*>(data.data()), 1000, 0) == 1000);
            shared_written = n;
            if (n % 3 == 0) slow_close_ms = 1;
            one.unlock();
            f.reset();
            std::this_thread::sleep_for(100us);
        }
    });
    for (int t = 0; t < 2; ++t) threads.emplace_back([&] {
        std::vector<u32> data(250);
        while (!stop) {
            const u32 least = shared_written;
            auto f = fs.OpenFile(At("shared"), OpenMode::ReadWrite);
            CHECK(f && f->GetSize() == 1000 && f->Read(reinterpret_cast<u8*>(data.data()), 1000, 0) == 1000);
            CHECK(data[0] >= least && std::count(data.begin(), data.end(), data[0]) == 250);
            f.reset();
            std::this_thread::sleep_for(50us);
        }
    });
    // A save as games make it: a new file, the old one deleted, the new one renamed.
    threads.emplace_back([&] {
        std::vector<u8> data(3000);
        for (int n = 2; !stop; ++n) {
            std::memset(data.data(), n, data.size());
            auto f = fs.CreateFile(At("game.tmp"));
            CHECK(f);
            slow_write_ms = n % 5 == 0 ? 2 : 0;
            CHECK(f->Write(data.data(), 1500, 0) == 1500 && f->Write(data.data(), 1500, 1500) == 1500);
            if (n % 2) f.reset();
            CHECK(fs.DeleteFile(At("game")));
            if (f) CHECK(f->Rename("game")); else CHECK(fs.MoveFile(At("game.tmp"), At("game")));
            ++moves;
        }
    });
    threads.emplace_back([&] {
        std::vector<u8> data(4000);
        while (!stop) {
            auto f = fs.OpenFile(At("game"), OpenMode::ReadWrite);
            if (!f) continue;
            const size_t got = f->Read(data.data(), data.size(), 0);
            // (0: deleted before it was read, and never opened)
            CHECK((got == 0 || got == 3000) && Uniform(data, got));
        }
    });
    // A file deleted under its writers.
    threads.emplace_back([&] {
        std::vector<u8> data(20000, 3);
        while (!stop) {
            auto f = fs.CreateFile(At("doomed"));
            CHECK(f);
            std::thread other([&] { for (int i = 0; i < 5; ++i) f->Write(data.data(), data.size(), i * 100); });
            fs.DeleteFile(At("doomed"));
            other.join();
            CHECK(!fs.OpenFile(At("doomed")));
        }
    });
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    stop = true;
    for (auto& t : threads) t.join();
    saves.clear();
    for (int i = 0; i < Saves; ++i) CHECK(stdfs::file_size(At("live" + std::to_string(i))) == Block);
    int open_here = 0;
    for (const auto& e : stdfs::directory_iterator("/proc/self/fd")) {
        std::error_code error;
        open_here += stdfs::read_symlink(e.path(), error).string().starts_with(root);
    }
    CHECK(open_here == 0);
    std::printf("stress passed: %llu writes, %llu reads of written files, %llu opens, %llu renames\n", writes.load(), reads.load(), opens.load(), moves.load());
}

int main(int argc, char** argv) {
    CHECK(argc >= 3);
    root = argv[2];
    const std::string what = argv[1];
    if (what == "latency") Latency();
    if (what == "cases") Cases();
    if (what == "stress") Stress(argc > 3 ? std::atoi(argv[3]) : 5);
}
