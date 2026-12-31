// SPDX-License-Identifier: GPL-3.0-or-later
// Block list: the code blocks a game's last sessions compiled, compiled again on a spare CPU while
// the next session starts, so the game finds them ready instead of pausing to compile them at
// its first use of each (the dips when a game enters new areas).
//
// The JIT records the location of every block it publishes (headless/dynarmic/jit_group.h,
// history). When a game stops, its list is saved in <user>/cache/jit/<program ID>.blocks:
//
//   "EJL1", the game's build ID (32 bytes), the number of entries (64-bit), then one 64-bit
//   value per block: the block's mode bits (the top byte of the JIT's location descriptor) and
//   its address as an offset from where the game's code starts.
//
// Addresses are offsets because the code is loaded at a different address every session. Only
// blocks in the game's own modules are kept (the code mapped when it starts): code a game maps
// later, such as plug-in modules, lands at another address every session, and the game may be
// mapping it while a block there is read. A list is used only for the build it was saved from. A
// session's own blocks come first, in the order it used them; blocks only earlier sessions used
// follow, so the list grows to cover every part of the game that was played.
//
// Compiling ahead never makes the game wait (a guest core that wants to compile goes first) and
// never fills the code cache: it stops while each region keeps a reserve (jit_impl.inc,
// EdenPrecompile). The blocks are ordinary JIT blocks, invalidated like any other.
//
// Measured on the console in a large open-world game (the same seven-minute walk twice): 518,130
// blocks listed (4 MB); 503,120 compiled ahead in 7.8 s on the spare CPU; the guest cores then
// compiled 426 blocks during play instead of 138,262, and the 5-second window in which gameplay
// starts ran at 30.0 FPS instead of 22.3.
//
// Off unless "block_list" is true under "performance" in the settings file (Settings >
// Performance > Compile ahead; settings_store.h) or a file named block-list.txt is in the app
// folder; in a development build dev-settings jit_list=on/off goes before the settings. It has
// run in one game on the console so far. Only for 64-bit games: the shared JIT the list hangs on
// does not cover 32-bit ones.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <sys/stat.h>

#ifndef EDEN_JIT_LIST_FORMAT_ONLY  // a host check includes only the file format
#include "performance.h"
#include "storage_paths.h"

extern "C" void* eden_jit_list_open();
extern "C" void eden_jit_list_close(void* handle);
extern "C" int eden_jit_precompile(void* handle, unsigned long long location);
extern "C" std::size_t eden_jit_history(void* handle, unsigned long long* out, std::size_t capacity);
extern "C" std::size_t eden_jit_history_from(void* handle, std::size_t from, unsigned long long* out, std::size_t capacity);
extern "C" void* eden_jit_spec_open(void* handle, unsigned long long low, unsigned long long high, unsigned depth, unsigned long long budget_bytes);
extern "C" void eden_jit_spec_close(void* spec);
extern "C" int eden_jit_spec_step(void* spec);
extern "C" void eden_jit_spec_counters(void* spec, unsigned long long out[6]);
extern "C" void eden_jit_compile_stats_flush();
#endif

namespace Eden::JitList {
inline std::atomic<bool> enabled{false};

// EglantinePS5 (boot time): the boot list, EDEN_JIT_LIST_BOOT_S=<seconds> (default 45; 0 = off). With the block
// list off, a session saves the blocks it compiled in its first <seconds> (from the game's start), in the order
// it first ran them, to <user>/cache/jit/<program ID>.boot-blocks once those seconds have passed (a session that
// is killed later still leaves it), and the next session compiles exactly those ahead on the spare CPU while
// the game boots. In a racing game's boot the guest core that runs it spent
// 11-14% of its time compiling (bench-bs-1p, 7-12 s) while it was the boot's only busy core. Unlike the block
// list, nothing the boot did not run is compiled ahead and no earlier session's blocks pile up, so the code
// regions hold no more than what the boot itself compiles. Same file format as .blocks.
inline double BootSeconds() {
    static const double seconds = [] {
        const char* value = std::getenv("EDEN_JIT_LIST_BOOT_S");
        const double asked = value != nullptr ? std::atof(value) : 0.0;   // (default off since pgo-use168: warm 2P 91.9 % with it, 97.7 % without; first launch 66 %)
        return asked > 0.0 && asked < 3600.0 ? asked : 0.0;
    }();
    return seconds;
}

using BuildId = std::array<unsigned char, 32>;
using Value = unsigned long long;
inline constexpr Value kAddressMask = (Value{1} << 56) - 1;
inline constexpr Value kSingleStep = Value{1} << 57;
inline constexpr Value kSpan = Value{1} << 32;
inline constexpr std::size_t kLimit = 1'500'000;  // entries kept in a file (12 MB)

// EglantinePS5 (race intro): the window list, EDEN_JIT_LIST_WINDOW_S=<from>:<to> (seconds from the game's start; default
// off, e.g. 45:125). Warm 2P runs of a racing game lose most at the race intro (the 600 presents ending ~75 s): the
// guest's frames there wait on blocks compiled for the first time (critical paths: 20-41 ms of compiles a run in the frames
// over 33 ms, bench-slw-2p / bench-fqw-2p), which no session keeps. A session saves the blocks first published between
// <from> and <to>, in the order of first use, then the entries of the list it loaded that it did not publish there, at most
// EDEN_JIT_LIST_WINDOW_MAX (default 65536: 512 KiB), to <user>/cache/jit/<program ID>.window-blocks once <to> has passed
// (a session killed later still leaves it); the next session compiles that list ahead on the spare CPU from
// EDEN_JIT_LIST_WINDOW_AT_S (default <from> - 15, at least 0: the menus before the course loads, cores mostly idle). Unlike
// the boot list (434k blocks, which half filled the code regions; pgo-use168 sb1-2p dipped late in the race), it holds only
// what that part of the game ran, capped. Independent of the block list and the boot list; same file format. Its lines:
// "EDEN_JIT_LIST window ..." (loaded / precompiled / saved, with how many blocks the window published beyond the list).
struct WindowSpec {
    bool on = false;
    double from = 0.0, to = 0.0, at = 0.0;
    std::size_t max = 0;
};
inline const WindowSpec& Window() {
    static const WindowSpec spec = [] {
        WindowSpec w;
        // Default "45:125" since pgo-use204 (warm 2P lowest windows 98.1 / 97.8 / 98.2 with it against 97.1 / 97.4 without; compiles on the late
        // frames' critical paths ~2 ms against ~20); EDEN_JIT_LIST_WINDOW_S=0 turns it off (part of the cold measurement's settings).
        const char* value = std::getenv("EDEN_JIT_LIST_WINDOW_S");
        if (value == nullptr) value = "45:125";
        double from = 0.0, to = 0.0;
        if (std::sscanf(value, "%lf:%lf", &from, &to) == 2 && from >= 0.0 && to > from && to < 3600.0) {
            w.on = true;
            w.from = from;
            w.to = to;
        }
        const char* at = std::getenv("EDEN_JIT_LIST_WINDOW_AT_S");
        w.at = at != nullptr && *at ? std::max(0.0, std::atof(at)) : std::max(0.0, w.from - 15.0);
        const char* max = std::getenv("EDEN_JIT_LIST_WINDOW_MAX");
        w.max = std::min<std::size_t>(max != nullptr && *max ? std::strtoull(max, nullptr, 10) : 65536, kLimit);
        if (w.max == 0) w.on = false;
        return w;
    }();
    return spec;
}

// EglantinePS5: the burst list, EDEN_JIT_LIST_BURST=<blocks a second> (default 8000; 0: off). An area change may
// come at any time: an adventure game's first one, ~196 s into a run, compiles 95,000 blocks in 1.3 s on all six guest cores
// (about a third of their time in frames of 278, 338 and 111 ms), and the window list ends at 125 s. From the window's end
// on (45 s without a window list) the published blocks are counted four times a second; the steps with a fourth of
// EDEN_JIT_LIST_BURST or more, and the step before each, are a burst. 3 s after a burst its blocks, then those of the list
// loaded, at most EDEN_JIT_LIST_BURST_MAX (default 131072: 1 MiB, ~35 MiB of code; the newest bursts are kept), are saved
// to <user>/cache/jit/<program ID>.burst-blocks. The next session compiles them ahead behind the window list's, before the
// window begins (the window list keeps what is published in its window). A FIRST visit gains nothing. Its lines:
// "EDEN_JIT_LIST burst ..." (loaded / precompiled / saved). Measured 2026-12-27 in that game: pauses over 0.1 s 6 -> 2,
// the slowest ten seconds 85.5 -> 91.5 % of full speed.
struct BurstSpec {
    std::size_t rate = 0, max = 0;
};
inline const BurstSpec& Burst() {
    static const BurstSpec spec = [] {
        BurstSpec b;
        const char* rate = std::getenv("EDEN_JIT_LIST_BURST");
        const char* max = std::getenv("EDEN_JIT_LIST_BURST_MAX");
        b.rate = rate != nullptr && *rate ? std::strtoull(rate, nullptr, 10) : 8000;
        b.max = std::min<std::size_t>(max != nullptr && *max ? std::strtoull(max, nullptr, 10) : 131072, kLimit);
        if (b.max == 0) b.rate = 0;
        return b;
    }();
    return spec;
}

// Which part of the history came in bursts. Step takes the history's size, four times a second.
class BurstRanges {
public:
    struct Range {
        std::size_t first, last;  // [first, last) of the history
    };
    BurstRanges(std::size_t rate, std::size_t max) : step_(std::max<std::size_t>(rate / 4, 1)), max_(max) {}

    // True when a burst ended 3 s ago and is to be saved.
    bool Step(std::size_t size) {
        if (!begun_) {
            begun_ = true;
            before_ = last_ = size;
            return false;
        }
        const bool burst = size - last_ >= step_;
        if (burst) {
            if (!ranges_.empty() && ranges_.back().last >= before_)
                ranges_.back().last = size;
            else
                ranges_.push_back({before_, size});
            Trim();
            quiet_ = 0;
            unsaved_ = true;
        }
        before_ = last_;
        last_ = size;
        if (burst || !unsaved_ || ++quiet_ < 12) return false;
        unsaved_ = false;
        return true;
    }
    bool Unsaved() const { return unsaved_; }
    const std::vector<Range>& Ranges() const { return ranges_; }

private:
    void Trim() {  // the newest `max_` blocks
        std::size_t total = 0;
        for (const Range& range : ranges_) total += range.last - range.first;
        while (total > max_) {
            Range& oldest = ranges_.front();
            const std::size_t cut = std::min(total - max_, oldest.last - oldest.first);
            oldest.first += cut;
            total -= cut;
            if (oldest.first == oldest.last) ranges_.erase(ranges_.begin());
        }
    }
    std::vector<Range> ranges_;
    std::size_t step_, max_, before_ = 0, last_ = 0;
    unsigned quiet_ = 0;
    bool begun_ = false, unsaved_ = false;
};

// EglantinePS5 (cold race start): speculation, EDEN_JIT_SPEC=1 (default 0). Nothing is saved and nothing is loaded: a
// thread on the spare CPU compiles the blocks that the code the game is compiling right now leads to (the targets of its
// direct branches, the return addresses of its calls: src/dynarmic .../a64_interface.cpp, "EDEN_JIT_SPEC"), so that a first
// session finds part of a race start's new code compiled, as later sessions find the window list's. Only code in the
// game's own modules. EDEN_JIT_SPEC_DEPTH=<n> (default 1): how many branches beyond what a core compiled;
// EDEN_JIT_SPEC_MB=<n> (default 64): the speculative code's limit, after which the thread ends; EDEN_JIT_SPEC_FROM_S=<s>
// (default 0): seconds from the game's start before it begins. Its line, every 10 s while it works and at its end:
// "EDEN_JIT_SPEC roots=<locations the cores left> compiled=<blocks> kib=<their code> already=<found compiled or given
// up> busy=.. overrun=.. ended=..".
// Host test (scratchpad jitc2/jitrun: compression, image coding and a physics loop on 2 to 6 guest cores, 3300 blocks):
// the cores compiled 30 % fewer blocks themselves at depth 1 (1.3 times the code), 32 % at depth 3 (1.6 times), 47 %
// when they mostly ran code they had; the time they spent compiling fell by 13-33 %, less than the count because a
// core's own compilations took 10-25 % longer beside the thread's (which use the cores' emitters and regions); the
// guest's run time did not change with 4 or 6 cores and was longer with 2 cores that did little but compile.
struct SpecSpec {
    bool on = false;
    unsigned depth = 1;
    unsigned long long bytes = 0;
    double from = 0.0;
};
inline const SpecSpec& Spec() {
    static const SpecSpec spec = [] {
        SpecSpec s;
        const char* value = std::getenv("EDEN_JIT_SPEC");
        s.on = value != nullptr && value[0] == '1';
        const char* depth = std::getenv("EDEN_JIT_SPEC_DEPTH");
        s.depth = depth != nullptr && *depth ? static_cast<unsigned>(std::clamp(std::atoi(depth), 1, 64)) : 1;
        const char* mb = std::getenv("EDEN_JIT_SPEC_MB");
        s.bytes = std::min<unsigned long long>(mb != nullptr && *mb ? std::strtoull(mb, nullptr, 10) : 64, 1024) << 20;
        const char* from = std::getenv("EDEN_JIT_SPEC_FROM_S");
        s.from = from != nullptr && *from ? std::max(0.0, std::atof(from)) : 0.0;
        if (s.bytes == 0) s.on = false;
        return s;
    }();
    return spec;
}

// The entries for the locations a session published, first use first, without repeats; then
// those of `earlier` (a loaded list) that the session did not use. `image` is the size of the
// game's own modules from code_start; blocks outside them are left out.
inline std::vector<Value> Encode(const std::vector<Value>& locations, Value code_start, Value image,
                                 const std::vector<Value>& earlier = {}) {
    std::vector<Value> entries;
    std::unordered_set<Value> seen;
    entries.reserve(std::min(kLimit, locations.size() + earlier.size()));
    seen.reserve(std::min(kLimit, locations.size() + earlier.size()));
    image = std::min(image, kSpan);
    const auto add = [&](Value entry) {
        if (entries.size() < kLimit && (entry & kAddressMask) < image && seen.insert(entry).second)
            entries.push_back(entry);
    };
    for (const Value location : locations) {
        const Value address = location & kAddressMask;
        if ((location & kSingleStep) || address < code_start) continue;
        add((location & ~kAddressMask) | (address - code_start));
    }
    for (const Value entry : earlier) add(entry);
    return entries;
}

// The location an entry names in a session whose code starts at code_start.
inline Value Decode(Value entry, Value code_start) {
    return (entry & ~kAddressMask) | ((code_start + (entry & kAddressMask)) & kAddressMask);
}

inline bool Save(const std::string& path, const BuildId& build, const std::vector<Value>& entries) {
    const std::string fresh = path + ".new";
    std::FILE* file = std::fopen(fresh.c_str(), "wb");
    if (!file) return false;
    const std::uint64_t count = entries.size();
    bool ok = std::fwrite("EJL1", 1, 4, file) == 4 && std::fwrite(build.data(), 1, build.size(), file) == build.size() &&
              std::fwrite(&count, sizeof(count), 1, file) == 1;
    static_assert(sizeof(Value) == 8);
    ok = ok && (entries.empty() || std::fwrite(entries.data(), 8, entries.size(), file) == entries.size());
    ok = std::fclose(file) == 0 && ok;
    if (!ok || std::rename(fresh.c_str(), path.c_str()) != 0) {
        std::remove(fresh.c_str());
        return false;
    }
    return true;
}

// Empty when there is no list, it is another build's, or it is damaged.
inline std::vector<Value> Load(const std::string& path, const BuildId& build) {
    std::vector<Value> entries;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return entries;
    char magic[4]{};
    BuildId saved{};
    std::uint64_t count = 0;
    if (std::fread(magic, 1, 4, file) == 4 && std::memcmp(magic, "EJL1", 4) == 0 &&
        std::fread(saved.data(), 1, saved.size(), file) == saved.size() && saved == build &&
        std::fread(&count, sizeof(count), 1, file) == 1 && count <= kLimit) {
        entries.resize(count);
        if (count && std::fread(entries.data(), 8, count, file) != count) entries.clear();
    }
    std::fclose(file);
    return entries;
}

#ifndef EDEN_JIT_LIST_FORMAT_ONLY
// One game session: Start once the game is loaded and its JITs exist, Finish before they go.
// `image` is the size of the game's own modules from code_start.
class Session {
public:
    void Start(Value program, const BuildId& build, Value code_start, Value image) {
        boot_ = !enabled.load(std::memory_order_relaxed) && BootSeconds() > 0.0;
        listed_ = enabled.load(std::memory_order_relaxed) || boot_;
        window_ = Window().on;
        spec_ = Spec().on;
        burst_ = Burst().rate != 0;
        if (!listed_ && !window_ && !spec_ && !burst_) return;
        handle_ = eden_jit_list_open();
        if (!handle_) {
            std::puts("EDEN_JIT_LIST unavailable (a 32-bit game, or no shared application JIT)");
            return;
        }
        started_ = std::chrono::steady_clock::now();
        const std::string folder = Eden::UserDir() + "/cache/jit";
        (void)mkdir((Eden::UserDir() + "/cache").c_str(), 0777);
        (void)mkdir(folder.c_str(), 0777);
        build_ = build;
        code_start_ = code_start;
        image_ = std::min(image, kSpan);
        if (window_) StartWindow(folder, program);
        if (burst_) StartBurst(folder, program);
        StartAhead();
        if (spec_) StartSpec();
        if (!listed_) return;
        char name[32];
        std::snprintf(name, sizeof(name), boot_ ? "/%016llX.boot-blocks" : "/%016llX.blocks", program);
        path_ = folder + name;
        earlier_ = Load(path_, build);
        if (boot_) {
            // The session's own boot: the blocks it published by then, in order, saved once its seconds have passed.
            boot_timer_ = std::jthread([this](std::stop_token stop) {
                const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(BootSeconds());
                while (!stop.stop_requested() && std::chrono::steady_clock::now() < until)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (stop.stop_requested() || !handle_) return;
                const auto saving = std::chrono::steady_clock::now();
                std::vector<Value> locations(eden_jit_history(handle_, nullptr, 0));
                locations.resize(std::min(locations.size(), eden_jit_history(handle_, locations.data(), locations.size())));
                const std::vector<Value> entries = Encode(locations, code_start_, image_);
                const bool saved = !entries.empty() && Save(path_, build_, entries);
                std::printf("EDEN_JIT_LIST boot list saved=%d entries=%zu ms=%lld\n", saved, entries.size(),
                            static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - saving).count()));
                std::fflush(stdout);
            });
        }
        // A list saved before only the game's own modules were kept may name code outside them.
        std::erase_if(earlier_, [this](Value entry) { return (entry & kAddressMask) >= image_; });
        std::printf("EDEN_JIT_LIST loaded=%zu code_start=%llx image=%llx%s\n", earlier_.size(), code_start, image_,
                    boot_ ? " (boot list, EDEN_JIT_LIST_BOOT_S)" : "");
        if (earlier_.empty()) return;
        worker_ = std::jthread([this](std::stop_token stop) {
#ifdef PS5_NATIVE
            Eden::Performance::RegisterWorker("JitList");  // a spare CPU, off the guest cores
#endif
            const auto start = std::chrono::steady_clock::now();
            std::size_t compiled = 0, ready = 0, busy = 0, at = 0;
            int ended = 0;
            while (at < earlier_.size() && !stop.stop_requested()) {
                const int result = eden_jit_precompile(handle_, Decode(earlier_[at], code_start_));
                if (result == 2) {
                    // Every region with room has its core compiling: let them, then try again.
                    ++busy;
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                    continue;
                }
                if (result < 0) {
                    ended = result;
                    break;
                }
                compiled += result == 1;
                ready += result == 0;
                ++at;
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
            std::printf("EDEN_JIT_LIST precompiled=%zu already=%zu of=%zu busy=%zu ended=%d ms=%lld\n", compiled, ready,
                        earlier_.size(), busy, ended, static_cast<long long>(ms));
            std::fflush(stdout);
        });
    }

    void Finish() {
        for (std::jthread* thread : {&worker_, &boot_timer_, &ahead_worker_, &window_timer_, &burst_timer_, &spec_worker_}) {
            if (thread->joinable()) {
                thread->request_stop();
                thread->join();
            }
        }
        if (!handle_) return;
        eden_jit_compile_stats_flush();  // (EDEN_JIT_COMPILE_STATS=1: the line for the last blocks)
        // The window list of a session that ends inside its window: what it published so far (the threads are gone).
        if (window_ && window_marked_ && !window_saved_) SaveWindow();
        if (burst_ && burst_ranges_.Unsaved()) SaveBurst();
        if (!listed_) {
            eden_jit_list_close(handle_);
            handle_ = nullptr;
            return;
        }
        const auto start = std::chrono::steady_clock::now();
        std::vector<Value> locations(eden_jit_history(handle_, nullptr, 0));
        locations.resize(std::min(locations.size(), eden_jit_history(handle_, locations.data(), locations.size())));
        eden_jit_list_close(handle_);
        handle_ = nullptr;
        if (boot_) return;  // (the boot list was saved when the boot's seconds ended: the timer thread)
        const std::vector<Value> entries = Encode(locations, code_start_, image_, earlier_);
        const bool saved = !entries.empty() && Save(path_, build_, entries);
        std::printf("EDEN_JIT_LIST saved=%d entries=%zu session=%zu earlier=%zu ms=%lld\n", saved, entries.size(),
                    locations.size(), earlier_.size(),
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start).count()));
    }

    ~Session() { Finish(); }

    // (EglantinePS5) Whether Start read a list an earlier session saved (the cache/jit group is in use).
    bool LoadedEarlier() const { return !earlier_.empty() || !window_earlier_.empty() || !burst_earlier_.empty(); }

private:
    // Sleeps until `seconds` after the session's start: false when asked to stop first.
    bool SleepUntil(const std::stop_token& stop, double seconds) const {
        const auto until = started_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                          std::chrono::duration<double>(seconds));
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return !stop.stop_requested();
    }

    // The window list (Window above): the saved one loaded, compiled ahead from its time on, and the window recorded.
    void StartWindow(const std::string& folder, Value program) {
        char name[40];
        std::snprintf(name, sizeof(name), "/%016llX.window-blocks", program);
        window_path_ = folder + name;
        window_earlier_ = Load(window_path_, build_);
        std::erase_if(window_earlier_, [this](Value entry) { return (entry & kAddressMask) >= image_; });
        if (window_earlier_.size() > Window().max) window_earlier_.resize(Window().max);
        std::printf("EDEN_JIT_LIST window loaded=%zu from=%.0f to=%.0f at=%.0f max=%zu (EDEN_JIT_LIST_WINDOW_S)\n",
                    window_earlier_.size(), Window().from, Window().to, Window().at, Window().max);
        std::fflush(stdout);
        window_timer_ = std::jthread([this](std::stop_token stop) {
            if (!SleepUntil(stop, Window().from)) return;
            window_first_ = eden_jit_history_from(handle_, 0, nullptr, 0);
            window_marked_ = true;
            if (!SleepUntil(stop, Window().to)) return;
            SaveWindow();
        });
    }

    // The burst list (Burst above): the saved one loaded, and this session's bursts recorded.
    void StartBurst(const std::string& folder, Value program) {
        char name[40];
        std::snprintf(name, sizeof(name), "/%016llX.burst-blocks", program);
        burst_path_ = folder + name;
        burst_earlier_ = Load(burst_path_, build_);
        std::erase_if(burst_earlier_, [this](Value entry) { return (entry & kAddressMask) >= image_; });
        if (burst_earlier_.size() > Burst().max) burst_earlier_.resize(Burst().max);
        std::printf("EDEN_JIT_LIST burst loaded=%zu rate=%zu max=%zu (EDEN_JIT_LIST_BURST)\n", burst_earlier_.size(), Burst().rate,
                    Burst().max);
        std::fflush(stdout);
        burst_timer_ = std::jthread([this](std::stop_token stop) {
            if (!SleepUntil(stop, window_ ? Window().to : 45.0)) return;
            while (!stop.stop_requested()) {
                if (burst_ranges_.Step(eden_jit_history_from(handle_, 0, nullptr, 0))) SaveBurst();
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }

    // This session's bursts, the newest first, then the loaded list's others, saved. The timer thread, or Finish after it.
    void SaveBurst() {
        const auto saving = std::chrono::steady_clock::now();
        std::vector<Value> locations;
        const auto& ranges = burst_ranges_.Ranges();
        for (auto range = ranges.rbegin(); range != ranges.rend(); ++range) {
            const std::size_t at = locations.size(), count = range->last - range->first;
            locations.resize(at + count);
            // (in parts: the group's lock is held for each copy)
            for (std::size_t done = 0; done < count; done += 4096)
                eden_jit_history_from(handle_, range->first + done, locations.data() + at + done, std::min<std::size_t>(4096, count - done));
        }
        std::vector<Value> entries = Encode(locations, code_start_, image_, burst_earlier_);
        if (entries.size() > Burst().max) entries.resize(Burst().max);
        const bool saved = !entries.empty() && Save(burst_path_, build_, entries);
        std::printf("EDEN_JIT_LIST burst saved=%d entries=%zu published=%zu bursts=%zu loaded=%zu ms=%lld\n", saved, entries.size(),
                    locations.size(), ranges.size(), burst_earlier_.size(),
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - saving).count()));
        std::fflush(stdout);
    }

    // The thread that compiles the window list, then the burst list, ahead.
    void StartAhead() {
        if (window_earlier_.empty() && burst_earlier_.empty()) return;
        ahead_worker_ = std::jthread([this](std::stop_token stop) {
#ifdef PS5_NATIVE
            Eden::Performance::RegisterWorker("JitList");  // a spare CPU, off the guest cores
#endif
            if (!SleepUntil(stop, window_ ? Window().at : 30.0)) return;
            if (!window_earlier_.empty()) CompileAhead(stop, "window", window_earlier_, 0.0);
            // (what is published in the window goes into its list: the burst list's are done before it)
            if (!burst_earlier_.empty()) CompileAhead(stop, "burst", burst_earlier_, window_ ? Window().from : 0.0);
        });
    }

    // `until`: seconds after the session's start at which it ends (0: none; "ended=1").
    void CompileAhead(const std::stop_token& stop, const char* what, const std::vector<Value>& list, double until) const {
        const auto start = std::chrono::steady_clock::now();
        const auto end = started_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(until));
        std::size_t compiled = 0, ready = 0, busy = 0, at = 0;
        int ended = 0;
        while (at < list.size() && !stop.stop_requested()) {
            if (until > 0.0 && std::chrono::steady_clock::now() >= end) {
                ended = 1;
                break;
            }
            const int result = eden_jit_precompile(handle_, Decode(list[at], code_start_));
            if (result == 2) {
                ++busy;  // every region with room has its core compiling: let them, then try again
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                continue;
            }
            if (result < 0) {
                ended = result;
                break;
            }
            compiled += result == 1;
            ready += result == 0;
            ++at;
        }
        std::printf("EDEN_JIT_LIST %s precompiled=%zu already=%zu of=%zu busy=%zu ended=%d ms=%lld\n", what, compiled, ready,
                    list.size(), busy, ended,
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start).count()));
        std::fflush(stdout);
    }

    // Speculation (Spec above): the thread that compiles where the cores' new code leads, until the session ends, its
    // code's limit is reached or the regions are at their reserve.
    void StartSpec() {
        std::printf("EDEN_JIT_SPEC on depth=%u mb=%llu from=%.0f (EDEN_JIT_SPEC)\n", Spec().depth, Spec().bytes >> 20, Spec().from);
        std::fflush(stdout);
        spec_worker_ = std::jthread([this](std::stop_token stop) {
#ifdef PS5_NATIVE
            Eden::Performance::RegisterWorker("JitList");  // a spare CPU, off the guest cores
#endif
            if (!SleepUntil(stop, Spec().from)) return;
            void* const spec = eden_jit_spec_open(handle_, code_start_, code_start_ + image_, Spec().depth, Spec().bytes);
            if (!spec) return;
            unsigned long long shown = 0;
            const auto report = [&](int ended) {
                unsigned long long c[6]{};
                eden_jit_spec_counters(spec, c);
                if (c[0] == shown && ended == 0) return;
                shown = c[0];
                std::printf("EDEN_JIT_SPEC roots=%llu compiled=%llu kib=%llu already=%llu busy=%llu overrun=%llu ended=%d\n", c[0], c[1],
                            c[2] >> 10, c[3], c[4], c[5], ended);
                std::fflush(stdout);
            };
            auto reported = std::chrono::steady_clock::now();
            unsigned idle = 0;
            int ended = 1;  // (1: the session ended)
            while (!stop.stop_requested()) {
                const int result = eden_jit_spec_step(spec);
                if (result < 0) {
                    ended = result;
                    break;
                }
                if (result == 1) {
                    idle = 0;
                    continue;
                }
                // Nothing waits, or every region is busy: a short spin, so that new code is met at once while it keeps
                // coming, then sleeps (the cores are running code they have).
                if (++idle < 2000) {
                    for (int i = 0; i < 16; ++i) __builtin_ia32_pause();
                    continue;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                if (const auto now = std::chrono::steady_clock::now(); now - reported >= std::chrono::seconds(10)) {
                    reported = now;
                    report(0);
                }
            }
            report(ended);
            eden_jit_spec_close(spec);
        });
    }

    // The blocks published since the window began (at most the list's cap of them, first use first), then the loaded
    // list's others, saved. The timer thread at the window's end, or Finish after the threads are gone.
    void SaveWindow() {
        const auto saving = std::chrono::steady_clock::now();
        const std::size_t total = eden_jit_history_from(handle_, window_first_, nullptr, 0);
        std::vector<Value> locations(std::min(total > window_first_ ? total - window_first_ : 0, Window().max));
        const std::size_t now = eden_jit_history_from(handle_, window_first_, locations.data(), locations.size());
        locations.resize(std::min(locations.size(), now > window_first_ ? now - window_first_ : 0));
        const std::vector<Value> own = Encode(locations, code_start_, image_);
        std::unordered_set<Value> loaded(window_earlier_.begin(), window_earlier_.end());
        std::size_t beyond = 0;
        for (const Value entry : own) beyond += loaded.count(entry) == 0;
        std::vector<Value> entries = Encode(locations, code_start_, image_, window_earlier_);
        if (entries.size() > Window().max) entries.resize(Window().max);
        const bool saved = !entries.empty() && Save(window_path_, build_, entries);
        window_saved_ = true;
        std::printf("EDEN_JIT_LIST window saved=%d entries=%zu published=%zu beyond_list=%zu loaded=%zu ms=%lld\n", saved,
                    entries.size(), own.size(), beyond, window_earlier_.size(),
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - saving).count()));
        std::fflush(stdout);
    }

    void* handle_ = nullptr;
    std::string path_;
    BuildId build_{};
    Value code_start_ = 0;
    Value image_ = 0;
    std::vector<Value> earlier_;
    bool boot_ = false;
    bool listed_ = false;  // the block list or the boot list
    std::chrono::steady_clock::time_point started_{};
    std::jthread boot_timer_;
    std::jthread worker_;
    // The window list (EDEN_JIT_LIST_WINDOW_S)
    bool window_ = false;
    std::string window_path_;
    std::vector<Value> window_earlier_;
    std::size_t window_first_ = 0;  // the history's size when the window began
    bool window_marked_ = false, window_saved_ = false;
    std::jthread window_timer_;
    std::jthread ahead_worker_;
    // The burst list (EDEN_JIT_LIST_BURST)
    bool burst_ = false;
    std::string burst_path_;
    std::vector<Value> burst_earlier_;
    BurstRanges burst_ranges_{Burst().rate, Burst().max};
    std::jthread burst_timer_;
    bool spec_ = false;  // speculation (EDEN_JIT_SPEC)
    std::jthread spec_worker_;
};
#endif
} // namespace Eden::JitList
