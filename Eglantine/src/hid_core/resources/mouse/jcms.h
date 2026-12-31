// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "common/common_types.h"
#include "common/typed_address.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_types.h"
#include "hid_core/resources/mouse/jcms_input.h"
#include "hid_core/resources/ring_lifo.h"

namespace Service::HID {

/// EglantinePS5 (EDEN_JOYCON2_SENSOR, off but for a party game, main.cpp): the mouse sensors of the Joy-Con 2 ("JCMS", hid
/// commands 3110-3113). A program gives hid a transfer memory with 3110 and reads one ring of states from it per
/// controller and hand. A party game takes a Joy-Con for a Joy-Con 2 only if its sensor's state says
/// "connected". The sensors reported here are connected with their Joy-Con; they lie on no surface and never move
/// unless something says so through JcmsInput (jcms_input.h).
///   1: for every connected Joy-Con;  2: only for the sensors the program started (3112)
class Jcms {
public:
    static constexpr u64 MemorySize = 0x4000;

    /// Made once for each game that starts: the switch can differ from one to the next.
    Jcms() {
        const char* const value = std::getenv("EDEN_JOYCON2_SENSOR");
        mode = value == nullptr ? 0 : *value == '1' ? 1 : *value == '2' ? 2 : 0;
        JcmsInput::in_use = false;
        JcmsInput::sport = JcmsInput::UnknownSport;
    }
    ~Jcms() {
        JcmsInput::in_use = false;
    }

    static int Mode() {
        return mode.load(std::memory_order_relaxed);
    }

    void Open(Common::ProcessAddress address, Kernel::KProcess* owner_) {
        std::scoped_lock lock{mutex};
        memory = address;
        owner = owner_;
        sensors = {};
        static constexpr std::array<u8, MemorySize> zeroes{};
        const bool written = owner->GetMemory().WriteBlock(memory, zeroes.data(), zeroes.size());
        std::fprintf(stderr, "EDEN_JCMS opened mode=%d memory=%#llx written=%d\n", Mode(),
                     static_cast<unsigned long long>(GetInteger(address)), written ? 1 : 0);
    }

    void Close() {
        std::scoped_lock lock{mutex};
        owner = nullptr;
        JcmsInput::in_use = false;
        std::fprintf(stderr, "EDEN_JCMS closed\n");
    }

    /// handle: the controller (0-7) in the low byte, the hand (0 left, 1 right) in the next
    void SetStarted(u32 handle, bool started) {
        const u32 pad = handle & 0xFF;
        const u32 hand = handle >> 8;
        if (pad >= Pads || hand >= 2) {
            return;
        }
        std::scoped_lock lock{mutex};
        auto& sensor = sensors[pad * 2 + hand];
        if (sensor.started != started && notes < 64) {
            ++notes;
            std::fprintf(stderr, "EDEN_JCMS pad=%u hand=%u %s\n", pad, hand, started ? "started" : "stopped");
        }
        sensor.started = started;
        JcmsInput::in_use = owner != nullptr && std::ranges::any_of(sensors, &Sensor::started);
    }

    void OnUpdate(Core::HID::HIDCore& hid_core, s64 now_ns) {
        std::scoped_lock lock{mutex};
        if (owner == nullptr) {
            return;
        }
        for (u32 index = 0; index < sensors.size(); ++index) {
            auto& sensor = sensors[index];
            const bool wanted = Mode() == 1 || sensor.started;
            const bool connected = wanted && IsJoyConConnected(hid_core, index / 2, index % 2);
            if (!connected && !sensor.connected) {
                continue; // (nothing to say, or "not connected" was written already)
            }
            if (connected != sensor.connected && notes < 64) {
                ++notes;
                std::fprintf(stderr, "EDEN_JCMS pad=%u hand=%u connected=%d started=%d\n", index / 2, index % 2,
                             connected ? 1 : 0, sensor.started ? 1 : 0);
            }
            sensor.connected = connected;
            // The movement since the entry before; none is reported off the surface.
            const auto& input = JcmsInput::sensors[index];
            const s32 x = input.x.load(std::memory_order_relaxed);
            const s32 y = input.y.load(std::memory_order_relaxed);
            const bool on_surface = connected && input.on_surface.load(std::memory_order_relaxed);
            const s32 delta_x = on_surface ? x - sensor.x : 0;
            const s32 delta_y = on_surface ? y - sensor.y : 0;
            sensor.x = x;
            sensor.y = y;
            if (on_surface != sensor.on_surface && notes < 64) {
                ++notes;
                std::fprintf(stderr, "EDEN_JCMS pad=%u hand=%u on_surface=%d moved so far=%d,%d\n", index / 2, index % 2,
                             on_surface ? 1 : 0, x, y);
            }
            sensor.on_surface = on_surface;
            auto& lifo = sensor.lifo;
            lifo.WriteNextEntry({.sampling_number = ++sensor.samples,
                                 .delta_x = delta_x,
                                 .delta_y = delta_y,
                                 .attributes = (connected ? 1U : 0U) | (on_surface ? 2U : 0U)});
            lifo.timestamp = now_ns;
            // The entry first, then the header that names it: the program reads without a lock.
            const u64 base = GetInteger(memory) + index * sizeof(Ring);
            const u64 entry = offsetof(Ring, entries) + static_cast<u64>(lifo.buffer_tail) * sizeof(lifo.entries[0]);
            auto& guest = owner->GetMemory();
            guest.WriteBlock(base + entry, &lifo.ReadCurrentEntry(), sizeof(lifo.entries[0]));
            guest.WriteBlock(base, &lifo, offsetof(Ring, entries));
        }
    }

private:
    static constexpr u32 Pads = 8;

    struct State {
        u64 reserved0{};
        s64 sampling_number{};
        s32 delta_x{};
        s32 delta_y{};
        u32 attributes{}; // bit 0: connected, bit 1: on a surface
        u32 reserved1{};
    };
    static_assert(sizeof(State) == 0x20);
    using Ring = Lifo<State, 17>;
    static_assert(sizeof(Ring) == 0x2C8 && sizeof(Ring) * Pads * 2 <= MemorySize);

    struct Sensor {
        Ring lifo{};
        s64 samples{};
        s32 x{}, y{}; // JcmsInput's totals at the last entry
        bool started{};
        bool connected{};
        bool on_surface{};
    };

    static bool IsJoyConConnected(Core::HID::HIDCore& hid_core, u32 pad, u32 hand) {
        const auto* const controller = hid_core.GetEmulatedControllerByIndex(pad);
        if (controller == nullptr || !controller->IsConnected()) {
            return false;
        }
        switch (controller->GetNpadStyleIndex()) {
        case Core::HID::NpadStyleIndex::JoyconDual:
            return true;
        case Core::HID::NpadStyleIndex::JoyconLeft:
            return hand == 0;
        case Core::HID::NpadStyleIndex::JoyconRight:
            return hand == 1;
        default:
            return false;
        }
    }

    static inline std::atomic<int> mode{};
    std::mutex mutex;
    Common::ProcessAddress memory{};
    Kernel::KProcess* owner{};
    std::array<Sensor, Pads * 2> sensors{};
    u32 notes{};
};

} // namespace Service::HID
