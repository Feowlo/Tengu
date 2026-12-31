// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

#include "common/common_types.h"

namespace Service {

/// NVN direct mode builds memory pools from Switch 2 native image handles
/// (nvnMemoryPoolBuilderSetNativeHandleNVX): the live graphics session's (nx2:gsv) lookup of a
/// handle's guest range, address and size, as gsv 428 answers it. Empty while no session lives.
struct Nx2NativeImageLookup {
    std::mutex mutex;
    const void* owner{};
    std::function<std::optional<std::pair<u64, u64>>(u32 handle)> range;
    /// The images asked about with gsv 428 / 426. NVIDIA's multimedia library for programs of both generations hands NVN a handle of
    /// its own NvRm library (counted from 1) in place of the image's, right after it asked about the image: a handle nobody asked
    /// about stands for the decoder's image asked about last, and from then on every one does (the two count over the same numbers).
    std::set<u32> asked;
    u32 last_decoder{};
    bool own_handles{};

    void Asked(u32 handle, bool decoder) {
        std::scoped_lock lk{mutex};
        asked.insert(handle);
        if (decoder) {
            last_decoder = handle;
        }
    }
    /// (with the mutex held)
    [[nodiscard]] u32 ImageOf(u32 handle) {
        own_handles |= last_decoder != 0 && !asked.contains(handle);
        return own_handles ? last_decoder : handle;
    }
};
inline Nx2NativeImageLookup g_nx2_native_image_lookup;

} // namespace Service
