// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>

#include "common/common_types.h"

namespace Service::HID {

template <typename State>
struct AtomicStorage {
    s64 sampling_number;
    State state;
};

template <typename State, std::size_t max_buffer_size>
struct Lifo {
    s64 timestamp{};
    s64 total_buffer_count = static_cast<s64>(max_buffer_size);
    s64 buffer_tail{};
    s64 buffer_count{};
    std::array<AtomicStorage<State>, max_buffer_size> entries{};

    const AtomicStorage<State>& ReadCurrentEntry() const {
        return entries[buffer_tail];
    }

    const AtomicStorage<State>& ReadPreviousEntry() const {
        return entries[GetPreviousEntryIndex()];
    }

    std::size_t GetPreviousEntryIndex() const {
        return static_cast<size_t>((buffer_tail + max_buffer_size - 1) % max_buffer_size);
    }

    std::size_t GetNextEntryIndex() const {
        return static_cast<size_t>((buffer_tail + 1) % max_buffer_size);
    }

    void WriteNextEntry(const State& new_state) {
        // (EglantinePS5) The entry is written whole before the tail names it. The guest reads this
        // memory from other threads with no lock: with the tail moved first, a read in between took
        // the slot's old contents, the state of max_buffer_size samples ago (17 ms at the 1 ms npad
        // update), as the newest one. A button let go was down again for that frame.
        const std::size_t next = GetNextEntryIndex();
        entries[next].sampling_number = new_state.sampling_number << 1;
        entries[next].state = new_state;
#if defined(__GNUC__) || defined(__clang__)
        // A release store: the compiler keeps the entry's stores before it.
        __atomic_store_n(&buffer_tail, static_cast<s64>(next), __ATOMIC_RELEASE);
#else
        std::atomic_thread_fence(std::memory_order_release);
        buffer_tail = static_cast<s64>(next);
#endif
        if (buffer_count < static_cast<s64>(max_buffer_size) - 1) {
            buffer_count++;
        }
    }
};

} // namespace Service::HID
