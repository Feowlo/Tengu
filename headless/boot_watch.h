// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// A game's start, watched until its first picture (boot_monitor.h shows what it finds). The core
// says here what ends a start for good: the game broke into the debugger (svcBreak), threw a
// fatal error or ended itself; a crash of its code comes from guest_fault.h. It also notes the
// last memory request the game was refused, which usually says why, and counts the signs that a
// slow start still moves: the game's file reads and the time its code runs on the guest cores.
//
// Every hook is one relaxed load of `booting` when it is reached; it is false from the game's
// first picture on, and outside a game. The frontend sets it (Begin, FirstFrame, End).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

namespace Eden::BootWatch {
enum class Kind : uint32_t { none, svc_break, fatal, exited, crashed };
// How the words of a start that failed begin (boot_monitor.h): "The game couldn't start because it
// ran out of memory (...)". The launcher shows such a notice as it is (eden_services.cpp).
inline constexpr const char* kStartFailed = "The game couldn't start because ";
// Where a game was started from, and so where leaving a start that failed goes (boot_monitor.h):
// EglantinePS5's Home page (also when it is not known), its Library page, or the PS5's home
// screen (a forwarded --rom launch: EglantinePS5 then closes). The values are the loading
// screen's (hud.h, Loading::notice_place).
enum class Place : uint32_t { home = 0, library = 1, ps5_home = 2 };
struct Failure {
    Kind kind = Kind::none;
    uint32_t result = 0;  // the error the game gave with it (a Result's raw value), 0 for none
    std::string detail;   // for the log
};
inline std::atomic<bool> booting{false};
inline std::atomic<bool> exited{false};       // the game ended itself while starting
inline std::atomic<uint64_t> activity{0};     // the game's file reads while starting
inline std::atomic<uint64_t> guest_run_ns{0}; // the time the game's code ran on the guest cores while starting
// A large file of the game being prepared while a read of the game's waits for it (nup_container.cpp:
// decoded, or its blocks found): how many reads wait, how far the preparing is towards the end of
// the read (thousandths), and how often it was seen to move while starting. The loading screen says
// so (hud.h), and a start that waits for it is not stuck (boot_monitor.h).
inline std::atomic<uint32_t> prepare_waits{0}, prepare_done{0};
inline std::atomic<uint64_t> prepare_moves{0};
inline std::mutex mutex;
inline Failure failure;                       // the first of a start (mutex)
// The last memory request refused while starting (mutex): what was asked (SetHeapSize,
// MapPhysicalMemory, nullptr for none), how much, and the Result it got.
struct Refusal {
    const char* request = nullptr;
    uint64_t size = 0;
    uint32_t result = 0;
};
inline Refusal refused;
// The last request refused for want of memory in the whole session, before the first picture or
// after it (mutex), and when (steady clock, milliseconds; 0: none): a game that fails just after
// one ran out of its console memory (memory_size.h).
struct MemoryRefusal {
    const char* request = nullptr;
    uint64_t size = 0;
    uint32_t result = 0;
    int64_t at_ms = 0;
};
inline MemoryRefusal out_of_memory;
inline std::atomic<bool> test_used{false};

inline int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
// A kernel refusal for want of memory: out of resource (103), out of memory (104), limit reached
// (132).
inline bool OutOfMemory(uint32_t result) {
    const uint32_t description = (result >> 9) & 0x1fff;
    return (result & 0x1ff) == 1 && (description == 103 || description == 104 || description == 132);
}

inline bool Booting() { return booting.load(std::memory_order_relaxed); }

// A new start (the frontend, before the game loads): nothing of the one before carries over.
inline void Begin() {
    {
        std::lock_guard lock(mutex);
        failure = {};
        refused = {};
        out_of_memory = {};
    }
    exited.store(false);
    test_used.store(false);
    activity.store(0);
    guest_run_ns.store(0);
    prepare_moves.store(0);
    booting.store(true);
}
// The game's first picture (graphics.cpp), or the end of the session.
inline void FirstFrame() { booting.store(false, std::memory_order_relaxed); }
inline void End() { booting.store(false); }

// The game read a file (fs_read_trace.h).
inline void Activity() {
    if (Booting()) activity.fetch_add(1, std::memory_order_relaxed);
}
// One read of the game's that waits for a large file to be prepared, for as long as it exists. The
// loading screen hears of it once the wait has lasted a little (most are over at once).
class PrepareWait {
public:
    PrepareWait() : began(NowMs()) {}
    ~PrepareWait() {
        if (shown) prepare_waits.fetch_sub(1, std::memory_order_relaxed);
    }
    PrepareWait(const PrepareWait&) = delete;
    PrepareWait& operator=(const PrepareWait&) = delete;
    // `done` of the `needed` bytes are ready; called whenever the preparing may have moved.
    void Update(uint64_t done, uint64_t needed) {
        if (!Booting() || done <= last) return;
        last = done;
        prepare_moves.fetch_add(1, std::memory_order_relaxed);
        if (!shown && NowMs() - began < 300) return;
        prepare_done.store(done >= needed ? 1000 : static_cast<uint32_t>(done * 1000 / needed), std::memory_order_relaxed);
        if (!shown) prepare_waits.fetch_add(1, std::memory_order_relaxed);
        shown = true;
    }

private:
    int64_t began;
    uint64_t last = 0;
    bool shown = false;
};
// For the loading screen: 0 when no read waits, else the thousandths ready plus one.
inline uint32_t Preparing() {
    return prepare_waits.load(std::memory_order_relaxed) == 0 ? 0 : 1 + prepare_done.load(std::memory_order_relaxed);
}
// A guest core ran the game's code this long (physical_core.cpp, only while starting): a start
// whose code runs is not stuck, whatever the host's own threads do meanwhile.
inline void GuestRan(uint64_t ns) { guest_run_ns.fetch_add(ns, std::memory_order_relaxed); }
// What ended the start. The first one is kept; nothing is kept once the game shows a picture
// (false then).
inline bool Fail(Kind kind, uint32_t result, std::string detail) {
    if (!Booting()) return false;
    std::lock_guard lock(mutex);
    if (failure.kind == Kind::none) failure = {kind, result, std::move(detail)};
    return true;
}
inline Failure TakeFailure() {
    std::lock_guard lock(mutex);
    return std::exchange(failure, {});
}
// The game ended itself (System::Exit): before its first picture that is a start that failed.
// True when it was taken so, and the session then waits for the boot monitor instead of ending.
inline bool Exited() {
    if (!Booting()) return false;
    exited.store(true);
    Fail(Kind::exited, 0, "the game ended itself (ExitProcess)");
    return true;
}
// A memory request the kernel refused (SetHeapSize, MapPhysicalMemory): kept while the game starts,
// and at any time when it was for want of memory.
inline void Refused(const char* request, uint64_t size, uint32_t result) {
    const bool memory = OutOfMemory(result);
    if (!memory && !Booting()) return;
    std::lock_guard lock(mutex);
    if (memory) out_of_memory = {request, size, result, NowMs()};
    if (Booting()) refused = {request, size, result};
}
inline Refusal LastRefused() {
    std::lock_guard lock(mutex);
    return refused;
}
inline MemoryRefusal LastOutOfMemory() {
    std::lock_guard lock(mutex);
    return out_of_memory;
}

// Development check: EDEN_TEST_BOOT_FAIL (env.txt) makes each start fail on purpose at the game's
// first heap request (svc_physical_memory.cpp), the way a real failure would reach the boot
// monitor: heap (the request is refused with 0xce01, as that of a digging game (3.2.0) was; the
// game then does what it does), break (svcBreak, then the thread stops as an abort's does), exit
// (the game ends itself, then the thread stops) or hang (the thread stops: the stall check's
// case; EDEN_BOOT_STALL_S shortens the wait). "Stops" is the guest thread suspended for good, as
// a guest fault leaves it: its core goes idle, as in a real hang. Off when unset.
enum class Test { none, heap, brk, exit, hang };
inline Test TestRequested() {
    static const Test test = [] {
        const char* value = std::getenv("EDEN_TEST_BOOT_FAIL");
        if (value == nullptr) return Test::none;
        if (std::strcmp(value, "heap") == 0) return Test::heap;
        if (std::strcmp(value, "break") == 0) return Test::brk;
        if (std::strcmp(value, "exit") == 0) return Test::exit;
        if (std::strcmp(value, "hang") == 0) return Test::hang;
        return Test::none;
    }();
    return test;
}
// Once a start, while it is starting.
inline Test TakeTest() {
    const Test test = TestRequested();
    if (test == Test::none || !Booting() || test_used.exchange(true)) return Test::none;
    return test;
}
} // namespace Eden::BootWatch
