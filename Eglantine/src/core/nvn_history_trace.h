// SPDX-FileCopyrightText: Copyright 2026 Tengu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/cpu_features.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/memory.h"

namespace Core::NvnHook {

// EglantinePS5: EDEN_NVN_HISTORY_TRACE=<n> (a diagnostic, for games that pace their frames by the
// history): from present n on, 60 answers with their times against now in us, and once the game's
// code around the call and its callers (as files beside the log: read there how the next frame's time is made).
inline void TraceFrameHistory(Core::System& system, Core::Memory::Memory& memory, u64 lr, u64 fp, s32 count,
                       const std::array<u64, 5>* infos, int listed) {
    static const u64 from = [] {
        const char* value = std::getenv("EDEN_NVN_HISTORY_TRACE");
        return value != nullptr ? std::strtoull(value, nullptr, 10) : 0ULL;
    }();
    static std::atomic<int> left{60};
    if (from == 0 || listed == 0 || infos[0][1] < from ||
        left.load(std::memory_order_relaxed) <= 0 || left.fetch_sub(1) <= 0) {
        return;
    }
    const s64 now = static_cast<s64>(system.CoreTiming().GetClockTicks());
    const auto us = [now](u64 tick) {
        return tick == 0 ? 0.0 : static_cast<double>(static_cast<s64>(tick) - now) * 1e6 / static_cast<double>(Common::g_wall_clock.GetGuestCNTFRQ());
    };
    std::string text;
    for (int i = 0; i < listed; ++i) {
        text += fmt::format("; {} {} queued {:.0f} shown {:.0f}", infos[i][1], infos[i][0], us(infos[i][2]), us(infos[i][3]));
    }
    LOG_INFO(Core, "NVN direct: history asked by t{} for {} from {:#x} at tick {} (us from now){}",
             Kernel::GetCurrentThread(system.Kernel()).GetThreadId(), count, lr, now, text);
    static std::atomic<bool> dumped{false};
    if (!dumped.exchange(true)) {
        constexpr u64 Size = 0x40000;
        for (int depth = 0; depth < 10 && lr != 0; ++depth) {
            const u64 start = (lr & ~u64{0xFFF}) - Size / 2;
            std::vector<u8> code(Size);
            if (memory.IsValidVirtualAddressRange(start, Size) && memory.ReadBlock(start, code.data(), Size)) {
                const std::string path = fmt::format("/data/Tengu/logs/history-code-{}.bin", depth);
                if (std::FILE* const file = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(code.data(), 1, Size, file);
                    std::fclose(file);
                }
            }
            LOG_INFO(Core, "NVN direct: history caller {}: returns to {:#x}, code from {:#x}", depth, lr, start);
            if (fp == 0 || !memory.IsValidVirtualAddressRange(fp, 16)) {
                break;
            }
            lr = memory.Read64(fp + 8) & 0x7FFFFFFFFFULL; // (without the pointer's signature)
            fp = memory.Read64(fp);
        }
    }
}

} // namespace Core::NvnHook
