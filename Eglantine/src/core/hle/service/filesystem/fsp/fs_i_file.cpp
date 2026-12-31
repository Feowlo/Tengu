#if defined(EDEN_DEV_PROFILE) // PS5 development build
#include "headless/performance.h"
#else // PS5
#endif // PS5
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/file_sys/errors.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/hle/service/filesystem/fsp/fs_read_note.h" // EglantinePS5
#include "core/hle/service/filesystem/fsp/fs_read_trace.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/memory.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace Service::FileSystem {

IFile::IFile(Core::System& system_, FileSys::VirtualFile file_)
    : ServiceFramework{system_, "IFile"}, backend{std::make_unique<FileSys::Fsa::IFile>(file_)} {
    // clang-format off
    static const FunctionInfo functions[] = {
#if defined(__PROSPERO__) // PS5
        {0, &IFile::ReadInPieces, "Read"},
#else // PS5
        {0, D<&IFile::Read>, "Read"},
#endif // PS5
        {1, D<&IFile::Write>, "Write"},
        {2, D<&IFile::Flush>, "Flush"},
        {3, D<&IFile::SetSize>, "SetSize"},
        {4, D<&IFile::GetSize>, "GetSize"},
        {5, nullptr, "OperateRange"},
        {6, nullptr, "OperateRangeWithBuffer"},
    };
    // clang-format on
    RegisterHandlers(functions);
}

Result IFile::Read(
    FileSys::ReadOption option, Out<s64> out_size, s64 offset,
    const OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_buffer,
    s64 size) {
    LOG_DEBUG(Service_FS, "called, option={}, offset={:#x}, length={}", option.value, offset,
              size);

    // Read the data from the Storage backend
    const ReadTraceScope trace{ReadTraceSource::File, size};
#if defined(EDEN_DEV_PROFILE) // PS5 development build
    const auto fs_start = ::Eden::Performance::NowNs();
    const Result fs_result =
        backend->Read(reinterpret_cast<size_t*>(out_size.Get()), offset, out_buffer.data(), size);
    ::Eden::Performance::AddSince(::Eden::Performance::guest_fs_file, fs_start);
    ::Eden::Performance::guest_fs_file_bytes.fetch_add(static_cast<unsigned long long>(*out_size.Get()), std::memory_order_relaxed);
    // Few per boot (save data): every read with its result.
    LOG_WARNING(Service_FS, "EDEN_FS_FILE_READ offset={:#x} size={} read={} result={:#x} ns={}", offset, size, *out_size.Get(), fs_result.raw, ::Eden::Performance::NowNs() - fs_start);
    R_RETURN(fs_result);
#else // PS5
    R_RETURN(
        backend->Read(reinterpret_cast<size_t*>(out_size.Get()), offset, out_buffer.data(), size));
#endif // PS5
}

#if defined(__PROSPERO__) // PS5
// EglantinePS5 (EDEN_FS_FILE_PIECE_MIB, default 4; 0: every read through the wrapper, as before). As IStorage's Read
// (fs_i_storage.cpp, EDEN_FS_READ_PIECE_MIB): the wrapper (cmif_serialization.h, OutBuffer) gives Read a buffer of the
// host's heap as large as the guest's. With IStorage's reads in pieces, a racing game still took a block of 48, 56 or
// 116 MiB about once a race, mid-race ("Direct allocation failed ... bytes=58720256" every time: the pool has no such
// block then, and the heap's fallback takes its pieces from what the game and the driver need), and each was followed
// by a second at 50-60% speed (soak5). A read of EDEN_FS_FILE_PIECE_MIN_KB (256) or more now goes through one buffer of a
// piece that the serving thread keeps: read from the backend, written to the guest, piece after piece; out_size is what
// was read. EDEN_FS_FILE_PIECES on stderr, every 1024 such reads and for the first 4.
void IFile::ReadInPieces(HLERequestContext& ctx) {
    static const std::size_t piece = [] {
        const char* const value = std::getenv("EDEN_FS_FILE_PIECE_MIB");
        const unsigned long long mib = value != nullptr && *value != 0 ? std::strtoull(value, nullptr, 10) : 4;
        return static_cast<std::size_t>(std::min<unsigned long long>(mib, 64)) << 20;
    }();
    static const std::size_t least = [] {
        const char* const value = std::getenv("EDEN_FS_FILE_PIECE_MIN_KB");
        return static_cast<std::size_t>(value != nullptr && *value != 0 ? std::strtoull(value, nullptr, 10) : 256) << 10;
    }();
    const auto& descriptors = ctx.BufferDescriptorB();
    const std::size_t room = !descriptors.empty() ? static_cast<std::size_t>(descriptors[0].Size()) : 0;
    if (piece == 0 || room < least) {
        const std::size_t noted = ReadNoteOn() && !descriptors.empty() ? ReadNoteLength(ctx, 2, room) : 0;
        const u64 noted_at = noted != 0 ? descriptors[0].Address() : 0;
        (this->*D<&IFile::Read>)(ctx);
        if (noted != 0) {
            NoteRead(ctx.GetMemory(), noted_at, noted);
        }
        return;
    }
    IPC::RequestParser rp{ctx};
    [[maybe_unused]] const u64 option = rp.Pop<u64>(); // (ReadOption, then padding; the backend reads with None, as Read)
    const s64 offset = rp.Pop<s64>();
    const s64 size = rp.Pop<s64>();
    Result result = ResultSuccess;
    std::size_t done = 0;
    if (size < 0) {
        result = FileSys::ResultInvalidSize;
    } else {
        const std::size_t total = std::min(static_cast<std::size_t>(size), room);
        const ReadTraceScope trace{ReadTraceSource::File, size};
        thread_local std::unique_ptr<u8[]> buffer;
        if (!buffer) {
            buffer = std::make_unique_for_overwrite<u8[]>(piece);
        }
        auto& memory = ctx.GetMemory();
        const u64 address = descriptors[0].Address();
        while (done < total) {
            const std::size_t want = std::min(piece, total - done);
            std::size_t got = 0;
            const Result read = backend->Read(&got, offset + static_cast<s64>(done), buffer.get(), want);
            if (read.IsError()) {
                if (done == 0) {
                    result = read; // (an error on the first piece is the read's, as before; later: what was read)
                }
                break;
            }
            got = std::min(got, want);
            if (got != 0) {
                memory.WriteBlock(address + done, buffer.get(), got);
            }
            done += got;
            if (got < want) {
                break;
            }
        }
        NoteRead(memory, address, done);
        static std::atomic<unsigned long long> reads{0}, bytes{0}, largest{0};
        const unsigned long long n = reads.fetch_add(1, std::memory_order_relaxed) + 1;
        const unsigned long long all = bytes.fetch_add(done, std::memory_order_relaxed) + done;
        unsigned long long most = largest.load(std::memory_order_relaxed);
        while (done > most && !largest.compare_exchange_weak(most, done, std::memory_order_relaxed)) {
        }
        if (n <= 4 || n % 1024 == 0 || done >= (std::size_t{32} << 20)) {
            std::fprintf(stderr, "EDEN_FS_FILE_PIECES reads=%llu MiB=%llu largest_MiB=%llu piece_MiB=%zu last_MiB=%zu\n", n,
                         all >> 20, std::max<unsigned long long>(most, done) >> 20, piece >> 20, done >> 20);
        }
    }
    if (result.IsError()) {
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(result);
        return;
    }
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(result);
    rb.Push(static_cast<u64>(done));
}
#else // PS5
#endif // PS5

Result IFile::Write(
    const InBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> buffer,
    FileSys::WriteOption option, s64 offset, s64 size) {
    LOG_DEBUG(Service_FS, "called, option={}, offset={:#x}, length={}", option.value, offset,
              size);

    R_RETURN(backend->Write(offset, buffer.data(), size, option));
}

Result IFile::Flush() {
    LOG_DEBUG(Service_FS, "called");

    R_RETURN(backend->Flush());
}

Result IFile::SetSize(s64 size) {
    LOG_DEBUG(Service_FS, "called, size={}", size);

    R_RETURN(backend->SetSize(size));
}

Result IFile::GetSize(Out<s64> out_size) {
    LOG_DEBUG(Service_FS, "called");

    R_RETURN(backend->GetSize(out_size));
}

} // namespace Service::FileSystem
