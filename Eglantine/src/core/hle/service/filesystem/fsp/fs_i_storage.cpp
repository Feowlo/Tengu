#if defined(EDEN_DEV_PROFILE) // PS5 development build
#include "headless/performance.h"
#else // PS5
#endif // PS5
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/vfs/block_cache.h" // EglantinePS5
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/filesystem/fsp/fs_read_note.h" // EglantinePS5
#include "core/hle/service/filesystem/fsp/fs_read_trace.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/memory.h"

namespace Service::FileSystem {

IStorage::IStorage(Core::System& system_, FileSys::VirtualFile backend_)
    : ServiceFramework{system_, "IStorage"}, backend(std::move(backend_)) {
    throttle = ReadThrottle::For(Settings::CurrentProgramIsSwitch2(),
                                 FileSys::GetBaseTitleID(system.GetApplicationProcessProgramID()));
    static const FunctionInfo functions[] = {
#if defined(__PROSPERO__) // PS5
        {0, &IStorage::ReadInPieces, "Read"},
#else // PS5
        {0, D<&IStorage::Read>, "Read"},
#endif // PS5
        {1, nullptr, "Write"},
        {2, nullptr, "Flush"},
        {3, nullptr, "SetSize"},
        {4, D<&IStorage::GetSize>, "GetSize"},
        {5, nullptr, "OperateRange"},
    };
    RegisterHandlers(functions);
}

// (EglantinePS5: one place for both ways of reading, and the speed asked for at each read: EDEN_FS_CARD_MBPS)
void IStorage::HoldBack(s64 bytes) {
    const ReadThrottle held = throttle.Now();
    if (held.bytes_per_second <= 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < next_read_tick) {
        std::this_thread::sleep_for(next_read_tick - now);
    }
    next_read_tick = std::chrono::steady_clock::now() + held.Delay(bytes);
}

Result IStorage::Read(
    OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_bytes,
    s64 offset, s64 length) {
    LOG_DEBUG(Service_FS, "called, offset={:#x}, length={}", offset, length);

    R_UNLESS(length >= 0, FileSys::ResultInvalidSize);
    R_UNLESS(offset >= 0, FileSys::ResultInvalidOffset);

    HoldBack(std::min(length, static_cast<s64>(out_bytes.size())));

    // Read the data from the Storage backend
    const ReadTraceScope trace{ReadTraceSource::Storage, length};
#if defined(EDEN_DEV_PROFILE) // PS5 development build
    const auto fs_start = ::Eden::Performance::NowNs();
    const auto fs_read = FileSys::BlockCache::Read(*backend, block_key, out_bytes.data(), length, offset);
    if (fs_read != static_cast<std::size_t>(length))
        LOG_ERROR(Service_FS, "EDEN_FS_SHORT_STORAGE offset={:#x} length={} read={} size={}", offset, length, fs_read, backend->GetSize());
    ::Eden::Performance::AddSince(::Eden::Performance::guest_fs_storage, fs_start);
    ::Eden::Performance::guest_fs_storage_bytes.fetch_add(static_cast<unsigned long long>(length), std::memory_order_relaxed);
#else // PS5
    FileSys::BlockCache::Read(*backend, block_key, out_bytes.data(), length, offset);
#endif // PS5

    R_SUCCEED();
}

#if defined(__PROSPERO__) // PS5
// EglantinePS5 (EDEN_FS_READ_PIECE_MIB, default 4; 0: every read through the wrapper, as before). The wrapper gives
// Read a buffer of the host's heap as large as the guest's (cmif_serialization.h, OutBuffer), copies the guest's bytes
// into it first, and copies all of it back afterwards. A racing game streams a course in with single reads of 48,
// 56 and 116 MiB: each took a block that size from the pool the game, the driver and the heap share (the heap's large
// blocks: "Direct allocation failed ... bytes=121634816", then the block in pieces), and made the guest's whole buffer
// be read (slots that were packed or idle brought back for nothing). Both long sessions that ended with the pool dry
// ended 1 to 3 s after such a block was taken (soak3 at 2 h 17 min: 116 MiB at 7845 s; soakheap1 at 51 min: 56 MiB),
// and the heap's spaces kept the holes (EDEN_HEAP_SITES: 7.2 + 2.6 GiB allocated here in 51 minutes).
// A read of EDEN_FS_READ_PIECE_MIN_KB (256: the size from which the heap takes a block from its shared spaces, not
// from a thread's arena) or more now goes through one buffer of a piece that the serving thread keeps: read from the
// backend, written to the guest (the emulator's own write: it faults the guest's memory in), piece after piece. What
// the backend does not fill stays as the guest had it, as before. EDEN_FS_READ_PIECES on stderr, every 4096 such
// reads and for the first 4.
void IStorage::ReadInPieces(HLERequestContext& ctx) {
    static const std::size_t piece = [] {
        const char* const value = std::getenv("EDEN_FS_READ_PIECE_MIB");
        const unsigned long long mib = value != nullptr && *value != 0 ? std::strtoull(value, nullptr, 10) : 4;
        return static_cast<std::size_t>(std::min<unsigned long long>(mib, 64)) << 20;
    }();
    const auto& descriptors = ctx.BufferDescriptorB();
    const std::size_t room = !descriptors.empty() ? static_cast<std::size_t>(descriptors[0].Size()) : 0;
    static const std::size_t least = [] {
        const char* const value = std::getenv("EDEN_FS_READ_PIECE_MIN_KB");
        return static_cast<std::size_t>(value != nullptr && *value != 0 ? std::strtoull(value, nullptr, 10) : 256) << 10;
    }();
    if (piece == 0 || room < least) {
        const std::size_t noted = ReadNoteOn() && !descriptors.empty() ? ReadNoteLength(ctx, 1, room) : 0;
        const u64 noted_at = noted != 0 ? descriptors[0].Address() : 0;
        (this->*D<&IStorage::Read>)(ctx);
        if (noted != 0) {
            NoteRead(ctx.GetMemory(), noted_at, noted);
        }
        return;
    }
    IPC::RequestParser rp{ctx};
    const s64 offset = rp.Pop<s64>();
    const s64 length = rp.Pop<s64>();
    Result result = ResultSuccess;
    if (length < 0) {
        result = FileSys::ResultInvalidSize;
    } else if (offset < 0) {
        result = FileSys::ResultInvalidOffset;
    } else {
        const std::size_t total = std::min(static_cast<std::size_t>(length), room);
        HoldBack(static_cast<s64>(total));
        const ReadTraceScope trace{ReadTraceSource::Storage, length};
#if defined(EDEN_DEV_PROFILE) // PS5 development build
        const auto fs_start = ::Eden::Performance::NowNs();
#else // PS5
#endif // PS5
        thread_local std::unique_ptr<u8[]> buffer;
        if (!buffer) {
            buffer = std::make_unique_for_overwrite<u8[]>(piece);
        }
        auto& memory = ctx.GetMemory();
        const u64 address = descriptors[0].Address();
        std::size_t done = 0;
        while (done < total) {
            const std::size_t want = std::min(piece, total - done);
            const std::size_t got = backend->Read(buffer.get(), want, static_cast<std::size_t>(offset) + done);
            if (got != 0) {
                memory.WriteBlock(address + done, buffer.get(), std::min(got, want));
            }
            done += std::min(got, want);
            if (got < want) {
                break;
            }
        }
        NoteRead(memory, address, done);
#if defined(EDEN_DEV_PROFILE) // PS5 development build
        if (done != static_cast<std::size_t>(length))
            LOG_ERROR(Service_FS, "EDEN_FS_SHORT_STORAGE offset={:#x} length={} read={} size={}", offset, length, done, backend->GetSize());
        ::Eden::Performance::AddSince(::Eden::Performance::guest_fs_storage, fs_start);
        ::Eden::Performance::guest_fs_storage_bytes.fetch_add(static_cast<unsigned long long>(length), std::memory_order_relaxed);
#else // PS5
#endif // PS5
        static std::atomic<unsigned long long> reads{0}, bytes{0}, largest{0};
        const unsigned long long n = reads.fetch_add(1, std::memory_order_relaxed) + 1;
        const unsigned long long all = bytes.fetch_add(done, std::memory_order_relaxed) + done;
        unsigned long long most = largest.load(std::memory_order_relaxed);
        while (done > most && !largest.compare_exchange_weak(most, done, std::memory_order_relaxed)) {
        }
        if (n <= 4 || n % 4096 == 0) {
            std::fprintf(stderr, "EDEN_FS_READ_PIECES reads=%llu MiB=%llu largest_MiB=%llu piece_MiB=%zu last_MiB=%zu"
                         "\n", n, all >> 20, std::max<unsigned long long>(most, done) >> 20, piece >> 20, done >> 20);
        }
    }
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(result);
}
#else // PS5
#endif // PS5

Result IStorage::GetSize(Out<u64> out_size) {
    *out_size = backend->GetSize();

    LOG_DEBUG(Service_FS, "called, size={}", *out_size);

    R_SUCCEED();
}

} // namespace Service::FileSystem
