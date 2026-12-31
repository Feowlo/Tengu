// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>

#include "core/file_sys/vfs/block_cache.h" // EglantinePS5
#include "core/file_sys/vfs/vfs.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_read_throttle.h"
#include "core/hle/service/service.h"

namespace Service::FileSystem {

class IStorage final : public ServiceFramework<IStorage> {
public:
    explicit IStorage(Core::System& system_, FileSys::VirtualFile backend_);

private:
    FileSys::VirtualFile backend;
    const u64 block_key = FileSys::BlockCache::NewKey(); // (EglantinePS5: EDEN_FS_BLOCKS)

    ReadThrottle throttle;
    std::chrono::steady_clock::time_point next_read_tick{};

    void HoldBack(s64 bytes); // (EglantinePS5) waits as long as the throttle asks for before a read of `bytes`

    Result Read(
        OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_bytes,
        s64 offset, s64 length);
    Result GetSize(Out<u64> out_size);
#if defined(__PROSPERO__) // PS5
    // A large read goes to the guest's buffer in pieces (EDEN_FS_READ_PIECE_MIB): fs_i_storage.cpp.
    void ReadInPieces(HLERequestContext& ctx);
#else // PS5
#endif // PS5
};

} // namespace Service::FileSystem
