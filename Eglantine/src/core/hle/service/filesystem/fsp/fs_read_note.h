// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// EglantinePS5 (measurement, EDEN_MEM_ROOM=1; src/guest_memory_service.inc "What could go without the swap store"): what
// a read of the game's files filled in the guest's memory is told to the memory service, which keeps a hash of each page
// to see later how much of it is still the file's own bytes. Nothing without the switch.

#include <algorithm>
#include <cstddef>

#include "common/common_types.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/memory.h"

extern "C" int eden_mem_room_on(void) noexcept __attribute__((weak));
extern "C" void eden_mem_room_read(const void* host, std::size_t bytes) noexcept __attribute__((weak));

namespace Service::FileSystem {

inline bool ReadNoteOn() {
    static const bool on = eden_mem_room_on != nullptr && eden_mem_room_read != nullptr && eden_mem_room_on() != 0;
    return on;
}

// [address, address + bytes) of the guest's memory was just filled from a file.
inline void NoteRead(Core::Memory::Memory& memory, u64 address, std::size_t bytes) {
    if (!ReadNoteOn()) {
        return;
    }
    const u8* run = nullptr;
    std::size_t length = 0;
    while (bytes != 0) {
        const std::size_t piece = std::min<std::size_t>(bytes, 0x1000 - (address & 0xFFF));
        const u8* const host = memory.GetPointerSilent(address);
        if (run != nullptr && host == run + length) {
            length += piece;
        } else {
            if (run != nullptr) {
                eden_mem_room_read(run, length);
            }
            run = host;
            length = piece;
        }
        address += piece;
        bytes -= piece;
    }
    if (run != nullptr) {
        eden_mem_room_read(run, length);
    }
}

// The bytes a Read command asks for: its last argument, after `skip` 8-byte ones. (Read before the command is served: the
// answer is written over it.)
inline std::size_t ReadNoteLength(HLERequestContext& ctx, int skip, std::size_t room) {
    IPC::RequestParser rp{ctx};
    for (int i = 0; i < skip; ++i) {
        (void)rp.Pop<u64>();
    }
    const s64 length = rp.Pop<s64>();
    return length > 0 ? std::min(static_cast<std::size_t>(length), room) : 0;
}

} // namespace Service::FileSystem
