// SPDX-FileCopyrightText: Copyright 2026 Tengu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "core/arm/arm_interface.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/physical_core.h"
#include "core/hle/kernel/svc_types.h"
#include "core/memory.h"

namespace Kernel::Svc {

/// EDEN_WAIT_TRACE=<thread name> (a diagnostic): the waits of 5 ms and more that thread asks for, 60 of them after the
/// first 400: the call, its time limit and the places in the game it comes from; once the code around these places,
/// as files beside the log. Read there where a frame's wait gets its length.
inline void TraceTimedWait(Core::System& system, const char* call, s64 timeout_ns, u64 what) {
    static const char* const wanted = std::getenv("EDEN_WAIT_TRACE");
    if (wanted == nullptr || *wanted == '\0' || timeout_ns < 5'000'000) {
        return;
    }
    static std::atomic<int> seen{0};
    if (seen.load(std::memory_order_relaxed) >= 460) {
        return;
    }
    auto& kernel = system.Kernel();
    KThread& thread = GetCurrentThread(kernel);
    KProcess* const process = thread.GetOwnerProcess();
    if (process == nullptr || process != kernel.ApplicationProcess() ||
        Core::GetThreadName(&thread).value_or("") != wanted) {
        return; // (services' threads wait too: they have no name to read)
    }
    const int number = seen.fetch_add(1);
    if (number < 400 || number >= 460) {
        return;
    }
    const Core::ArmInterface* const arm = process->GetArmInterface(kernel.CurrentPhysicalCoreIndex());
    if (arm == nullptr) {
        return;
    }
    Svc::ThreadContext ctx;
    arm->GetContext(ctx);
    auto& memory = process->GetMemory();
    std::vector<u64> places{ctx.lr};
    for (u64 fp = ctx.fp; places.size() < 14 && fp != 0 && memory.IsValidVirtualAddressRange(fp, 16);
         fp = memory.Read64(fp)) {
        places.push_back(memory.Read64(fp + 8) & 0x7FFFFFFFFFULL);
    }
    std::string text;
    for (const u64 place : places) {
        text += fmt::format(" {:#x}", place);
    }
    LOG_INFO(Kernel_SVC, "Wait trace {}: {} for {} us on {:#x}, from{}", number, call, timeout_ns / 1000, what, text);
    // EDEN_WAIT_TRACE_AT=<n>: the address kept n bytes above the innermost frame, and the 2 KiB it points to: what the
    // wait's length was made from (one after the other in one file, 2,048 bytes a wait).
    static const u64 at = [] {
        const char* value = std::getenv("EDEN_WAIT_TRACE_AT");
        return value != nullptr ? std::strtoull(value, nullptr, 0) : 0ULL;
    }();
    if (at != 0 && memory.IsValidVirtualAddressRange(ctx.fp + at, 8)) {
        const u64 data = memory.Read64(ctx.fp + at);
        std::vector<u8> bytes(0x800);
        if (memory.IsValidVirtualAddressRange(data, bytes.size()) && memory.ReadBlock(data, bytes.data(), bytes.size())) {
            if (std::FILE* const file = std::fopen("/data/Tengu/logs/wait-data.bin", number == 400 ? "wb" : "ab")) {
                std::fwrite(bytes.data(), 1, bytes.size(), file);
                std::fclose(file);
            }
        }
    }
    if (number != 400) {
        return;
    }
    for (size_t i = 0; i < places.size(); ++i) {
        constexpr u64 Size = 0x20000;
        const u64 start = (places[i] & ~u64{0xFFF}) - Size / 2;
        std::vector<u8> code(Size);
        if (places[i] == 0 || !memory.IsValidVirtualAddressRange(start, Size) ||
            !memory.ReadBlock(start, code.data(), Size)) {
            continue;
        }
        if (std::FILE* const file = std::fopen(fmt::format("/data/Tengu/logs/wait-code-{}.bin", i).c_str(), "wb")) {
            std::fwrite(code.data(), 1, Size, file);
            std::fclose(file);
        }
        LOG_INFO(Kernel_SVC, "Wait trace: place {} at {:#x}, code from {:#x}", i, places[i], start);
    }
}

} // namespace Kernel::Svc
