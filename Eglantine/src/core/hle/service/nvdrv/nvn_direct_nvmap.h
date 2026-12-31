// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <mutex>

namespace Service::Nvidia::NvCore {
class Container;
}

namespace Service::Nvidia {

/// EglantinePS5: NVN direct mode replaces the game's NVN driver, which on the console makes an
/// nvmap handle for every memory pool. A video player names one (nvnTextureGetNvRmSurfaceNVX) and
/// maps it on its NVDEC and VIC channels, so the direct renderer makes them itself, in the live
/// nvdrv's container (core/nvn_hook.cpp). Set while nvdrv's module lives; null otherwise.
struct DirectNvMapAccess {
    std::mutex mutex;
    NvCore::Container* container{};
};
inline DirectNvMapAccess g_direct_nvmap;

} // namespace Service::Nvidia
