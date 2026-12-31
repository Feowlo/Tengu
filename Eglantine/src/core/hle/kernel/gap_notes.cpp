// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include <fmt/format.h>

#include "common/host_clock.h"
#include "core/arm/debug.h"
#include "core/hle/kernel/gap_notes.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/physical_core.h"

namespace Kernel::GapNotes {

namespace {

// The calls since the last present. A slot is taken once, by the first call of its kind, and stays that kind's.
struct Kind {
    std::atomic<const char*> service{nullptr};
    std::atomic<u32> command{0};
    std::atomic<u64> ns{0}, count{0};
};
constexpr std::size_t Kinds = 256;
std::array<Kind, Kinds> kinds;
std::atomic<u64> other_ns{0}, other_count{0}; // (kinds that found no slot)

// The looks of the frame.
struct Seen {
    u64 thread;
    unsigned times;
};
std::mutex looks_mutex; // held around the cores too: a core is not looked at once RemoveCore came back
std::vector<PhysicalCore*> cores;
std::vector<Seen> seen;             // by thread, in game code
std::map<u64, std::string> names;   // thread names, read once
std::array<unsigned, 8> waits{};    // the presenting thread's, by ThreadWaitReasonForDebugging; [7]: it runs or could
unsigned looks = 0;
std::atomic<const KThread*> presenter{nullptr};

std::string NameOf(u64 id) {
    const auto it = names.find(id);
    return it != names.end() && !it->second.empty() ? fmt::format("t{} {}", id, it->second) : fmt::format("t{}", id);
}

const char* WaitName(std::size_t reason) {
    static constexpr std::array<const char*, 8> Names{"waiting", "asleep",         "in a service call", "waiting for an event or thread",
                                                      "waiting for a signal", "waiting for an address", "suspended", "running or ready"};
    return Names[reason];
}

std::string LooksText() { // (looks_mutex)
    std::sort(seen.begin(), seen.end(), [](const Seen& a, const Seen& b) { return a.times > b.times; });
    std::string text = fmt::format("{} looks, 10 ms apart; threads in game code:", looks);
    for (std::size_t i = 0; i < std::min<std::size_t>(seen.size(), 5); ++i) {
        text += fmt::format(" {} {}x,", NameOf(seen[i].thread), seen[i].times);
    }
    text += seen.empty() ? " none; the presenting thread" : " the presenting thread";
    if (const KThread* const thread = presenter.load(std::memory_order_acquire); thread != nullptr && !cores.empty()) {
        text += " " + NameOf(thread->GetThreadId());
    }
    for (std::size_t i = 0; i < waits.size(); ++i) {
        if (waits[i] != 0) {
            text += fmt::format(" {} {}x,", WaitName(i), waits[i]);
        }
    }
    return text;
}

struct Took {
    const char* service;
    u32 command;
    u64 ns, count;
};

// What the calls took since the last time, and starts them over.
std::vector<Took> TakeCalls() {
    std::vector<Took> calls;
    for (Kind& kind : kinds) {
        const u64 count = kind.count.exchange(0, std::memory_order_relaxed);
        const u64 ns = kind.ns.exchange(0, std::memory_order_relaxed);
        if (count != 0) {
            calls.push_back({kind.service.load(std::memory_order_relaxed), kind.command.load(std::memory_order_relaxed), ns, count});
        }
    }
    if (const u64 count = other_count.exchange(0, std::memory_order_relaxed); count != 0) {
        calls.push_back({"others", 0, other_ns.exchange(0, std::memory_order_relaxed), count});
    }
    std::sort(calls.begin(), calls.end(), [](const Took& a, const Took& b) { return a.ns > b.ns; });
    return calls;
}

} // namespace

void AddCore(PhysicalCore* core) {
    std::scoped_lock lock{looks_mutex};
    cores.push_back(core);
}

void RemoveCore(PhysicalCore* core) {
    std::scoped_lock lock{looks_mutex};
    std::erase(cores, core);
    presenter.store(nullptr, std::memory_order_release); // (its kernel goes)
    names.clear();
}

void Presents(const KThread& thread) {
    presenter.store(&thread, std::memory_order_release);
}

void Call(const char* service, u32 command, s64 ns) {
    const std::size_t hash = (reinterpret_cast<std::uintptr_t>(service) >> 3) * 31 + command * 17;
    for (std::size_t i = 0; i < 8; ++i) {
        Kind& kind = kinds[(hash + i) % Kinds];
        const char* at = kind.service.load(std::memory_order_acquire);
        if (at == nullptr) {
            // (The command first: who sees the service sees it. Two kinds that race for a slot may both write it; the
            // loser's command shows on the winner's line once.)
            kind.command.store(command, std::memory_order_relaxed);
            if (kind.service.compare_exchange_strong(at, service, std::memory_order_acq_rel)) {
                at = service;
            }
        }
        if (at == service && kind.command.load(std::memory_order_relaxed) == command) {
            kind.ns.fetch_add(static_cast<u64>(std::max<s64>(ns, 0)), std::memory_order_relaxed);
            kind.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    other_ns.fetch_add(static_cast<u64>(std::max<s64>(ns, 0)), std::memory_order_relaxed);
    other_count.fetch_add(1, std::memory_order_relaxed);
}

CallScope::CallScope(const char* service_, u32 command_)
    : service{service_}, start{Common::HostClock::now().time_since_epoch().count()}, command{command_} {}

CallScope::~CallScope() {
    Call(service, command, Common::HostClock::now().time_since_epoch().count() - start);
}

static void Look() {
    std::scoped_lock lock{looks_mutex};
    if (cores.empty()) {
        return;
    }
    ++looks;
    for (PhysicalCore* const core : cores) {
        core->WithRunningThread([](const KThread& thread) {
            const u64 id = thread.GetThreadId();
            if (names.size() < 512 && names.find(id) == names.end()) {
                names[id] = Core::GetThreadName(&thread).value_or("");
            }
            const auto it = std::find_if(seen.begin(), seen.end(), [id](const Seen& one) { return one.thread == id; });
            if (it != seen.end()) {
                ++it->times;
            } else if (seen.size() < 64) {
                seen.push_back({id, 1});
            }
        });
    }
    if (const KThread* const thread = presenter.load(std::memory_order_acquire)) {
        const bool waits_now = (static_cast<u16>(thread->GetState()) & static_cast<u16>(ThreadState::Mask)) ==
                               static_cast<u16>(ThreadState::Waiting);
        ++waits[waits_now ? std::min<std::size_t>(static_cast<std::size_t>(thread->GetWaitReasonForDebugging()), 6) : 7];
    }
}

static void Take(char* out, std::size_t size) {
    std::vector<Took> calls = TakeCalls();
    std::scoped_lock lock{looks_mutex};
    if (out != nullptr && size != 0) {
        std::string text = LooksText() + " | service calls:";
        for (std::size_t i = 0; i < std::min<std::size_t>(calls.size(), 6); ++i) {
            text += fmt::format(" {} {} {}x {:.1f} ms,", calls[i].service, calls[i].command, calls[i].count,
                                static_cast<double>(calls[i].ns) / 1e6);
        }
        const std::size_t length = std::min(size - 1, text.size() - (text.back() == ',' ? 1 : 0));
        std::memcpy(out, text.data(), length);
        out[length] = '\0';
    }
    seen.clear();
    waits = {};
    looks = 0;
}

} // namespace Kernel::GapNotes

// (vka_hitch_gap.h)
extern "C" void eden_guest_gap_look() {
    Kernel::GapNotes::Look();
}
extern "C" void eden_guest_gap_take(char* out, std::size_t size) {
    Kernel::GapNotes::Take(out, size);
}
