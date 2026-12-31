// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/hex_util.h"
#include "core/file_sys/nup_blocks.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/read_times.h" // EglantinePS5

#include <cctype>
#include <set>
#include <functional>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <thread>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <openssl/evp.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "common/fs/cache_use.h"
#include "common/fs/file.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "common/swap.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "headless/boot_watch.h"

namespace FileSys {
namespace {

u64 CurrentProcessId() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<u64>(getpid());
#endif
}

bool ProcessAlive(u64 pid) {
#ifdef _WIN32
    const HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

// Removes spill files of processes that ended without deleting them (a crash or a forced
// stop on Windows, where an open file cannot be unlinked), and files of older builds that
// named them without the owner's process ID once they are an hour old.
// (EglantinePS5) The part files kept copies are written to as well ("<sha256>.<pid>-<random>.part"; older builds'
// "<sha256>.<random>.part" have no owner): a run that ended before its member was decoded left them for good.
void RemoveSpillsOfEndedRuns(const std::filesystem::path& dir) {
    std::error_code ec;
    u64 removed = 0;
    u64 bytes = 0;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const auto file_name = entry.path().filename().string();
        const bool part = file_name.ends_with(".part");
        if ((!part && !file_name.ends_with(".tmp")) || !entry.is_regular_file(ec)) {
            continue;
        }
        // The owner's process ID starts a temporary file's name, and follows the hash in a part file's.
        const auto hash_end = part ? file_name.find('.') : std::string::npos;
        const auto name = hash_end != std::string::npos ? file_name.substr(hash_end + 1) : file_name;
        const auto dash = name.find('-');
        const auto owner = name.substr(0, dash);
        bool leftover;
        if (dash != std::string::npos && dash <= 10 && !owner.empty() &&
            std::ranges::all_of(owner, [](char c) { return c >= '0' && c <= '9'; })) {
            const u64 pid = std::stoull(owner);
            leftover = pid != CurrentProcessId() && !ProcessAlive(pid);
        } else {
            const auto written = entry.last_write_time(ec);
            leftover = !ec && now - written > std::chrono::hours{1};
        }
        if (!leftover) {
            continue;
        }
        const auto size = entry.file_size(ec);
        if (std::filesystem::remove(entry.path(), ec)) {
            ++removed;
            bytes += ec ? 0 : size;
        }
    }
    if (removed != 0) {
        LOG_INFO(Loader, "Removed {} NUP temporary files ({} MiB) left by earlier runs", removed,
                 bytes >> 20);
    }
}

constexpr u32 NoDir = 0xFFFFFFFF;
constexpr std::size_t SuperblockSize = 0x80;
constexpr std::size_t PackageRecordSize = 0x40;
constexpr std::size_t DirRecordSize = 0x18;
constexpr std::size_t FileRecordSize = 0x50;
constexpr std::size_t TocHeaderSize = 0x30;
constexpr std::size_t TlvHeaderSize = 0x8;
constexpr u32 TocMagic = 0x01434F54; // "TOC\x01" little-endian
constexpr u8 CodecRaw = 0;
constexpr std::array<u8, 4> ZstdMagic{0x28, 0xB5, 0x2F, 0xFD};
constexpr u8 CodecZstd = 1;
constexpr u8 PackageFlagStandaloneUpdate = 0x01;
constexpr u32 MaxDirDepth = 128;

#pragma pack(push, 1)
struct Superblock {
    std::array<u8, 4> magic;
    u16_le header_size;
    u16_le header_version;
    u64_le toc_offset;
    u64_le toc_size;
    std::array<u8, 0x20> toc_sha256;
    u64_le blob_offset;
    u64_le file_size;
    u32_le package_count;
    u32_le flags;
    std::array<u8, 0x10> uuid;
    std::array<u8, 0x20> reserved;
};
static_assert(sizeof(Superblock) == SuperblockSize);

struct TocHeader {
    u32_le magic;
    u32_le package_count;
    u64_le dir_count;
    u64_le file_count;
    u64_le pool_offset;
    u64_le pool_size;
    u64_le reserved;
};
static_assert(sizeof(TocHeader) == TocHeaderSize);

struct PackageRecord {
    u64_le title_id; // 0x00
    u32_le root_dir; // 0x08
    u32_le exefs_dir; // 0x0C
    u32_le romfs_dir; // 0x10
    u32_le version; // 0x14
    u8 kind; // 0x18
    u8 flags; // 0x19
    u16_le reserved; // 0x1A
    u32_le reserved2; // 0x1C
    u64_le meta_offset; // 0x20
    u32_le meta_size; // 0x28
    std::array<u8, 20> reserved3; // 0x2C
};
static_assert(sizeof(PackageRecord) == PackageRecordSize);
static_assert(offsetof(PackageRecord, title_id) == 0x00);
static_assert(offsetof(PackageRecord, root_dir) == 0x08);
static_assert(offsetof(PackageRecord, exefs_dir) == 0x0C);
static_assert(offsetof(PackageRecord, romfs_dir) == 0x10);
static_assert(offsetof(PackageRecord, version) == 0x14);
static_assert(offsetof(PackageRecord, kind) == 0x18);
static_assert(offsetof(PackageRecord, flags) == 0x19);
static_assert(offsetof(PackageRecord, reserved) == 0x1A);
static_assert(offsetof(PackageRecord, reserved2) == 0x1C);
static_assert(offsetof(PackageRecord, meta_offset) == 0x20);
static_assert(offsetof(PackageRecord, meta_size) == 0x28);

struct DirRecord {
    u32_le name_offset;
    u32_le name_length;
    u32_le first_child;
    u32_le child_count;
    u64_le reserved;
};
static_assert(sizeof(DirRecord) == DirRecordSize);

struct FileRecord {
    u32_le name_offset; // 0x00
    u32_le name_length; // 0x04
    u64_le size; // 0x08
    u64_le extent_offset; // 0x10
    u64_le extent_size; // 0x18
    std::array<u8, 0x20> sha256; // 0x20
    u8 codec; // 0x40
    u8 codec_flags; // 0x41
    u16_le reserved2; // 0x42
    std::array<u8, 12> reserved3; // 0x44
};
static_assert(sizeof(FileRecord) == FileRecordSize);
static_assert(offsetof(FileRecord, name_offset) == 0x00);
static_assert(offsetof(FileRecord, name_length) == 0x04);
static_assert(offsetof(FileRecord, size) == 0x08);
static_assert(offsetof(FileRecord, extent_offset) == 0x10);
static_assert(offsetof(FileRecord, extent_size) == 0x18);
static_assert(offsetof(FileRecord, sha256) == 0x20);
static_assert(offsetof(FileRecord, codec) == 0x40);
static_assert(offsetof(FileRecord, codec_flags) == 0x41);
static_assert(offsetof(FileRecord, reserved2) == 0x42);

struct TlvHeader {
    u16_le type;
    u16_le reserved;
    u32_le size;
};
static_assert(sizeof(TlvHeader) == TlvHeaderSize);
#pragma pack(pop)

enum MetaType : u16 {
    MetaNpdm = 0x0001,
    MetaNacp = 0x0002,
    MetaIcon = 0x0003,
    MetaDisplayVersion = 0x0004,
    MetaTitleName = 0x0005,
    MetaPublisher = 0x0006,
    MetaSourceDump = 0x0008,
    MetaLocalizedTitles = 0x0009,
    MetaLocalizedIcons = 0x000A,
};

bool Sha256(const u8* data, std::size_t size, std::array<u8, 0x20>& out) {
    unsigned int length = 0;
    EVP_Digest(data, size, out.data(), &length, EVP_sha256(), nullptr);
    return length == out.size();
}

/// Bytes read from the extent per decode step; a read decodes at most one step past its end.
constexpr std::size_t DecodeInputChunk = 128 * 1024;
/// How far past the decoded prefix a read may end and still decode only up to its end.
constexpr u64 NearDecode = 1024 * 1024;
/// What a zstd decoder holds while a member is partly decoded (measured: about 221 KiB).
constexpr std::size_t DecoderCharge = 256 * 1024;
/// Partly decoded spilled members that keep their decoder, and with it a window of up to
/// 128 MiB; another one restarts from its first frame when read past its prefix again.
constexpr std::size_t MaxSpillDecoders = 2;
/// Members from this size on are kept decoded in the cache directory, named after their SHA-256,
/// and read from there by later launches instead of being decoded again.
constexpr u64 PersistMinBytes = 4 * 1024 * 1024;
/// (EglantinePS5) Bytes read per decode step of a large member (EDEN_NUP_SEEK), and written with EDEN_NUP_SPILL_WRITE_KIB=0.
constexpr std::size_t LargeDecodeChunk = 1024 * 1024;

std::string Hex(const std::array<u8, 0x20>& bytes) {
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const u8 byte : bytes) {
        text += fmt::format("{:02x}", byte);
    }
    return text;
}

/// (EglantinePS5) EDEN_NUP_KEEP_MIB (default 2048; 0 = no bound): the kept copies' bound, least recently used out
/// first (TrimKeptCopies). They grew without one (51 files, 868 MiB on the test console).
u64 KeepCapBytes() {
    static const u64 cap = [] {
        long mib = 2048;
        if (const char* value = std::getenv("EDEN_NUP_KEEP_MIB"); value != nullptr && *value != '\0') {
            mib = std::clamp<long>(std::strtol(value, nullptr, 10), 0, 1L << 20);
        }
        return static_cast<u64>(mib) << 20;
    }();
    return cap;
}

/// (EglantinePS5) The kept copies this process has read or written (file names). TrimKeptCopies never removes one
/// of them: a spilled member reads its kept copy for as long as its container lasts, and an in-memory member the
/// cache evicted reads it again. Never destroyed (decoding threads may use it while the process ends).
struct KeptInUse {
    std::mutex mutex;
    std::unordered_set<std::string> names;
};

KeptInUse& KeptCopiesInUse() {
    static KeptInUse* const in_use = new KeptInUse;
    return *in_use;
}

void NoteKeptInUse(const std::filesystem::path& kept) {
    KeptInUse& in_use = KeptCopiesInUse();
    std::scoped_lock lock{in_use.mutex};
    in_use.names.insert(kept.filename().string());
}

bool IsKeptName(std::string_view name) {
    return name.size() == 64 + 4 && name.ends_with(".bin") &&
           std::ranges::all_of(name.substr(0, 64), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

/// (EglantinePS5) Removes kept copies (`<sha256>.bin`) in `dir`, least recently used first, until they take at most
/// `cap` bytes (0: no bound), but never one this process has used (KeptCopiesInUse): so it runs when the first
/// container starts, before any is opened, and after a member is kept. Their last use is their modification time:
/// the time they were written, or the last LoadKept that read one (TouchCacheFile).
void TrimKeptCopies(const std::filesystem::path& dir, u64 cap) {
    if (cap == 0) {
        return;
    }
    struct Copy {
        std::filesystem::path path;
        std::string name;
        u64 bytes;
        std::filesystem::file_time_type used;
    };
    std::vector<Copy> copies;
    u64 total = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator at{dir, ec}, end; !ec && at != end; at.increment(ec)) {
        auto name = at->path().filename().string();
        if (!IsKeptName(name)) {
            continue;
        }
        std::error_code entry_ec;
        const u64 bytes = at->file_size(entry_ec);
        if (entry_ec) {
            continue;
        }
        const auto used = at->last_write_time(entry_ec);
        if (entry_ec) {
            continue;
        }
        copies.push_back({at->path(), std::move(name), bytes, used});
        total += bytes;
    }
    if (total <= cap) {
        return;
    }
    std::ranges::sort(copies, {}, &Copy::used);
    u64 removed = 0;
    u64 removed_bytes = 0;
    {
        // Held while removing: a LoadKept on another thread notes its copy in use first, so it either finds the copy
        // gone (and decodes the member) or it is kept.
        KeptInUse& in_use = KeptCopiesInUse();
        std::scoped_lock lock{in_use.mutex};
        for (const Copy& copy : copies) {
            if (total <= cap) {
                break;
            }
            std::error_code remove_ec;
            if (in_use.names.contains(copy.name) || !std::filesystem::remove(copy.path, remove_ec)) {
                continue;
            }
            total -= copy.bytes;
            removed_bytes += copy.bytes;
            ++removed;
        }
    }
    if (removed != 0) {
        LOG_INFO(Loader,
                 "NUP kept copies: removed the {} least recently used ({} MiB) for the {} MiB bound "
                 "(EDEN_NUP_KEEP_MIB); {} MiB kept",
                 removed, removed_bytes >> 20, cap >> 20, total >> 20);
    }
}

/// One zstd context and read buffer for the header probes of a directory build. A context per
/// probe was 831 MiB of heap traffic building a racing game's romfs tree (thousands of probes).
struct ZstdProbe {
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx{nullptr, &ZSTD_freeDCtx};
    std::vector<u8> compressed;
};
/// Set while BuildPackageDir runs on this thread; HasZstdMagic makes its own probe otherwise.
thread_local ZstdProbe* active_zstd_probe = nullptr;

// (EglantinePS5, boot time) A RomFS tree build (BuildPackageDir): the subtrees other threads built, by directory
// index, and the probe results of an earlier launch (the .zs members found without a zstd header) or this build's,
// gathered for the next launch.
struct TreeBuild {
    const std::unordered_map<u32, VirtualDir>* prebuilt = nullptr;
    const std::vector<std::size_t>* known_damaged = nullptr;  // sorted; null: probe
    std::mutex* found_mutex = nullptr;
    std::vector<std::size_t>* found_damaged = nullptr;
};
thread_local TreeBuild* active_tree_build = nullptr;

/// EDEN_NUP_TREE_THREADS (default 6; 0 or 1 = one thread, as before): threads building a RomFS tree.
unsigned TreeThreads() {
    static const unsigned threads = [] {
        const char* value = std::getenv("EDEN_NUP_TREE_THREADS");
        const long asked = value != nullptr ? std::strtol(value, nullptr, 10) : 6;
        return static_cast<unsigned>(std::clamp<long>(asked, 1, 16));
    }();
    return threads;
}

/// EDEN_NUP_TREE_BALANCE (default 1; 0 = as before): a RomFS tree's heaviest subtrees split further and started first
/// (BuildPackageDir).
bool TreeBalanceOn() {
    static const bool on = [] {
        // Default off: console A/B on an adventure game (bt-oot-*): RomFS ready 4.29 s off vs 4.53-4.67 s on.
        const char* value = std::getenv("EDEN_NUP_TREE_BALANCE");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

/// EDEN_NUP_PROBE_CACHE (default 1; 0 = probe every launch): the probes' results kept by the TOC's hash.
bool ProbeCacheOn() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_NUP_PROBE_CACHE");
        return !(value != nullptr && value[0] == '0');
    }();
    return on;
}

/// EDEN_NUP_TOC_SHARE (default 1; 0 = every container parses its own, as before): the containers of one file on disk
/// share its parsed table of contents (NupContainer::ReadToc).
bool TocShareOn() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_NUP_TOC_SHARE");
        return !(value != nullptr && value[0] == '0');
    }();
    return on;
}

/// (EglantinePS5, boot time) What tells one version of a container file on disk from any other: its path, size,
/// modification time and superblock (which holds the TOC's SHA-256). Empty, so never shared, for a file not on disk
/// (one in memory, or a member of another container) or one whose size or time cannot be read.
std::string TocShareKey(const VirtualFile& file) {
    if (!TocShareOn() || file->GetContainingDirectory() == nullptr) {
        return {};
    }
    const std::string full_path = file->GetFullPath();
    u64 size = 0;
    s64 written = 0;
    u64 identity = 0;  // the file's inode where there is one: a file replaced in the same second is another
#ifdef _WIN32
    const std::filesystem::path path{Common::FS::ToU8String(full_path)};
    std::error_code ec;
    size = std::filesystem::file_size(path, ec);
    if (ec) {
        return {};
    }
    const auto time = std::filesystem::last_write_time(path, ec);
    if (ec) {
        return {};
    }
    written = std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
#else
    // (stat, as cache_use and eden_game_title_id: std::filesystem's file times are not used on the PS5)
    struct stat info {};
    if (::stat(full_path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return {};
    }
    size = static_cast<u64>(info.st_size);
    written = static_cast<s64>(info.st_mtime);
    identity = static_cast<u64>(info.st_ino);
#endif
    if (size != file->GetSize()) {
        return {};
    }
    Superblock super{};
    if (file->ReadObject(&super, 0) != sizeof(Superblock)) {
        return {};
    }
    std::string key = fmt::format("{}|{}|{}|{}|", full_path, size, written, identity);
    key.append(reinterpret_cast<const char*>(&super), sizeof(super));
    return key;
}

constexpr std::array<char, 8> ProbeCacheMagic{'N', 'U', 'P', 'P', 'R', 'B', '0', '1'};

std::optional<std::vector<std::size_t>> LoadProbeCache(const std::filesystem::path& path, std::size_t file_count) {
    std::FILE* file = std::fopen(path.string().c_str(), "rb");
    if (file == nullptr) {
        return std::nullopt;
    }
    std::array<char, 8> magic{};
    u64 count = 0;
    std::optional<std::vector<std::size_t>> out;
    if (std::fread(magic.data(), 1, magic.size(), file) == magic.size() && magic == ProbeCacheMagic &&
        std::fread(&count, sizeof(count), 1, file) == 1 && count <= file_count) {
        std::vector<u64> raw(static_cast<std::size_t>(count));
        if (count == 0 || std::fread(raw.data(), sizeof(u64), raw.size(), file) == raw.size()) {
            std::vector<std::size_t> damaged;
            damaged.reserve(raw.size());
            bool sound = true;
            for (const u64 index : raw) {
                sound = sound && index < file_count;
                damaged.push_back(static_cast<std::size_t>(index));
            }
            if (sound) {
                std::sort(damaged.begin(), damaged.end());
                out = std::move(damaged);
            }
        }
    }
    std::fclose(file);
    return out;
}

void SaveProbeCache(const std::filesystem::path& path, std::vector<std::size_t> damaged) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto fresh = path.string() + ".new";
    std::FILE* file = std::fopen(fresh.c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    std::sort(damaged.begin(), damaged.end());
    const u64 count = damaged.size();
    bool ok = std::fwrite(ProbeCacheMagic.data(), 1, ProbeCacheMagic.size(), file) == ProbeCacheMagic.size() &&
              std::fwrite(&count, sizeof(count), 1, file) == 1;
    for (const std::size_t index : damaged) {
        const u64 value = index;
        ok = ok && std::fwrite(&value, sizeof(value), 1, file) == 1;
    }
    ok = std::fclose(file) == 0 && ok;
    if (!ok || std::rename(fresh.c_str(), path.string().c_str()) != 0) {
        std::remove(fresh.c_str());
    }
}

bool HasSwitch2ResourceTable(const VirtualDir& dir) {
    return std::ranges::any_of(dir->GetFiles(), [](const VirtualFile& file) {
        return file->GetName().find(".Nin_Ounce") != std::string::npos;
    }) || std::ranges::any_of(dir->GetSubdirectories(), HasSwitch2ResourceTable);
}

// ---------------------------------------------------------------------------------------------------------------------
// (EglantinePS5) Random access into large zstd members (EDEN_NUP_SEEK).
//
// What the format gives: a member's extent is a zstd stream (codec 1; codec_flags must be 0) with one SHA-256 of the
// whole decoded member. The container keeps no block index and no per-block hash. Random access then depends on how
// the packer wrote the stream:
//  - several independent zstd frames (each decodes on its own), optionally closed by the zstd seekable format's seek
//    table (a skippable frame at the end): any read decodes only the frames it touches;
//  - one long frame (what a plain `zstd` or ZSTD_compress makes): a compressed block depends on the window and the
//    entropy state before it, so there is no way in but decoding from the start; a raw one only has to be found.
// Members from EDEN_NUP_SEEK_MIN_KIB on (default 256 MiB) are looked at once, from their frame headers only (FrameLayout):
//  - independent frames with recorded content sizes, none over EDEN_NUP_FRAME_MAX_KIB: a frame index (the seek table,
//    or a walk of the frame and block headers, kept in <cache>/nup/index, EDEN_NUP_INDEX_KIB at most), and reads decode
//    the frames they touch through an LRU of decoded frames (EDEN_NUP_FRAME_CACHE_MIB). Nothing decoded goes to disk:
//    a cold launch reads as fast as a warm one.
//  - one frame whose blocks are mostly raw (stored as they are): its blocks are found in one pass over the compressed
//    data, and reads then take the raw ones from the container and the others from a small decoded side store
//    (nup_blocks.h), kept as <cache>/nup/large/<title>/<sha256>.blk under the bounds below. EDEN_NUP_BLOCKS=0: such a
//    member is decoded as a stream too. EDEN_NUP_BLOCK_SIDE_PERCENT (25): the side store's bound, of the member's
//    size; a member over it is decoded as a stream. EDEN_NUP_BLOCK_READERS (3): the pass's reading threads.
//  - anything else: decoded once from the start by a background thread at low priority (EDEN_NUP_BG_DECODERS) into the
//    spill file, which reads use as far as it is decoded; a read beyond it waits for the decoder (and takes steps itself).
//    Its kept copy is a "large" one: <cache>/nup/large/<title>/<sha256>.bin, at most EDEN_NUP_KEEP_GAME_MIB for one game
//    (a member larger is decoded again at every launch) and EDEN_NUP_KEEP_LARGE_MIB for all games, the least recently
//    used game out first; the 30-day stale sweep (EDEN_CACHE_STALE_DAYS) covers these folders too.
//    The spill file is written in pieces of EDEN_NUP_SPILL_WRITE_KIB (8 MiB), one system call each. A tennis game's
//    decode went from 14 to 1 MiB/s: every stack taken of it (12 of 12, one a minute) stood in the write of the spill
//    file. A write from the app costs this storage about 5 ms whatever its size (docs/GUEST-MEMORY-SWAP.md) and more
//    with every gigabyte the session writes, and the stream (stdio) cut each piece into its buffer's size. 0: as before.
// Smaller members that do not fit in memory (EDEN_NUP_SPILL_MIB) are read in the first two ways as well (EDEN_NUP_DIRECT,
// default 1; 0: decoded into the spill file, as before): a game's load waited up to 17 s for one read of a member of
// ~100 MiB whose blocks were nearly all raw, its copy going to a storage that took 2 MiB/s. Anything else among them is
// decoded as before, its kept copy under EDEN_NUP_KEEP_MIB.
// EDEN_NUP_SEEK=0: as before. EDEN_NUP_SEEK_PROBE=1: the layout of each such member's first frames in the log.

long EnvLong(const char* name, long fallback, long low, long high) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return fallback;
    }
    return std::clamp<long>(std::strtol(value, nullptr, 10), low, high);
}

struct SeekConfig {
    bool on = true;
    u64 min_bytes = 256ULL << 20;
    u64 frame_max = 8ULL << 20;
    std::size_t frame_cache = 32ULL << 20;
    unsigned background_decoders = 1;
    bool probe = false;
    u64 game_keep = 10240ULL << 20;   // 0: large members are never kept
    u64 large_keep = 20480ULL << 20;  // 0: no bound across games
    u64 index_cap = 16ULL << 20;
    bool blocks = true;
    bool direct = true;  // spilled members under min_bytes, too
    unsigned block_side_percent = 25;
    unsigned block_readers = 3;
    std::size_t spill_write = 8ULL << 20;  // 0: 1 MiB at a time through the stream, as before
};

/// Read for every container (tests change it between containers).
SeekConfig ReadSeekConfig() {
    SeekConfig config;
#ifdef __PROSPERO__
    constexpr long FrameMaxKib = 8 * 1024;
    constexpr long FrameCacheMib = 32;
#else
    constexpr long FrameMaxKib = 32 * 1024;
    constexpr long FrameCacheMib = 128;
#endif
    config.on = EnvLong("EDEN_NUP_SEEK", 1, 0, 1) != 0;
    config.min_bytes = static_cast<u64>(EnvLong("EDEN_NUP_SEEK_MIN_KIB", 256 * 1024, 1, 1L << 30)) << 10;
    config.frame_max = static_cast<u64>(EnvLong("EDEN_NUP_FRAME_MAX_KIB", FrameMaxKib, 1, 1024 * 1024)) << 10;
    config.frame_cache = static_cast<std::size_t>(EnvLong("EDEN_NUP_FRAME_CACHE_MIB", FrameCacheMib, 0, 4096)) << 20;
    config.background_decoders = static_cast<unsigned>(EnvLong("EDEN_NUP_BG_DECODERS", 1, 0, 8));
    config.probe = EnvLong("EDEN_NUP_SEEK_PROBE", 0, 0, 1) != 0;
    config.game_keep = static_cast<u64>(EnvLong("EDEN_NUP_KEEP_GAME_MIB", 10240, 0, 1L << 22)) << 20;
    config.large_keep = static_cast<u64>(EnvLong("EDEN_NUP_KEEP_LARGE_MIB", 20480, 0, 1L << 22)) << 20;
    config.index_cap = static_cast<u64>(EnvLong("EDEN_NUP_INDEX_KIB", 16 * 1024, 0, 1L << 22)) << 10;
    config.blocks = EnvLong("EDEN_NUP_BLOCKS", 1, 0, 1) != 0;
    config.direct = EnvLong("EDEN_NUP_DIRECT", 1, 0, 1) != 0;
    config.block_side_percent = static_cast<unsigned>(EnvLong("EDEN_NUP_BLOCK_SIDE_PERCENT", 25, 0, 100));
    config.block_readers = static_cast<unsigned>(EnvLong("EDEN_NUP_BLOCK_READERS", 3, 1, 8));
    config.spill_write = static_cast<std::size_t>(EnvLong("EDEN_NUP_SPILL_WRITE_KIB", 8 * 1024, 0, 64 * 1024)) << 10;
    return config;
}

/// A read of the container that tries again a few times on a short read (a file read failing for a moment, as after
/// the console resumed from rest mode). The bytes read. Seven more tries, about 2.5 s: three within 140 ms were given
/// up while a drive was still waking, and the member then stayed unreadable until the next start.
std::size_t ReadRetrying(const VirtualFile& backing, u8* data, std::size_t length, u64 offset) {
    std::size_t got = 0;
    if (const u64 size = backing->GetSize(); offset >= size || length > size - offset) {
        return offset >= size ? 0 : backing->Read(data, length, static_cast<std::size_t>(offset));  // (past its end)
    }
    for (int attempt = 0; attempt < 8; ++attempt) {
        got = backing->Read(data, length, static_cast<std::size_t>(offset));
        if (got == length) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20 << attempt});
    }
    return got;
}

u32 Le32(const u8* p) {
    return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 |
           static_cast<u32>(p[3]) << 24;
}

u64 LeN(const u8* p, std::size_t n) {
    u64 value = 0;
    for (std::size_t i = 0; i < n; ++i) {
        value |= static_cast<u64>(p[i]) << (8 * i);
    }
    return value;
}

constexpr u32 ZstdFrameMagic = 0xFD2FB528;
constexpr u32 SeekTableMagic = 0x8F92EAB1;  // the zstd seekable format's footer
constexpr u32 SeekTableSkippable = 0x184D2A5E;
constexpr std::size_t MaxFrameHeader = 18;

/// A zstd frame header (RFC 8878 3.1.1.1), or a skippable frame's.
struct FrameHead {
    bool skippable{};
    u64 skip_bytes{};  // a skippable frame's content after its 8-byte header
    std::size_t header_size{};
    std::optional<u64> content_size;
    u64 window{};
    bool checksum{};
    bool single_segment{};
    u32 dict_id{};
};

std::optional<FrameHead> ParseFrameHead(const u8* p, std::size_t available) {
    if (available < 4) {
        return std::nullopt;
    }
    const u32 magic = Le32(p);
    FrameHead head;
    if ((magic & 0xFFFFFFF0U) == 0x184D2A50U) {
        if (available < 8) {
            return std::nullopt;
        }
        head.skippable = true;
        head.header_size = 8;
        head.skip_bytes = Le32(p + 4);
        return head;
    }
    if (magic != ZstdFrameMagic || available < 5) {
        return std::nullopt;
    }
    const u8 descriptor = p[4];
    if ((descriptor & 0x08) != 0) {
        return std::nullopt;  // reserved bit
    }
    const unsigned fcs_flag = descriptor >> 6;
    head.single_segment = (descriptor & 0x20) != 0;
    head.checksum = (descriptor & 0x04) != 0;
    static constexpr std::array<std::size_t, 4> DictBytes{0, 1, 2, 4};
    const std::size_t dict_bytes = DictBytes[descriptor & 3];
    const std::size_t fcs_bytes = fcs_flag == 0 ? (head.single_segment ? 1 : 0) : (std::size_t{1} << fcs_flag);
    std::size_t at = 5;
    if (!head.single_segment) {
        if (available < at + 1) {
            return std::nullopt;
        }
        const u8 wd = p[at++];
        const u64 base = u64{1} << (10 + (wd >> 3));
        head.window = base + (base / 8) * (wd & 7);
    }
    if (available < at + dict_bytes + fcs_bytes) {
        return std::nullopt;
    }
    head.dict_id = static_cast<u32>(LeN(p + at, dict_bytes));
    at += dict_bytes;
    if (fcs_bytes != 0) {
        u64 size = LeN(p + at, fcs_bytes);
        if (fcs_bytes == 2) {
            size += 256;
        }
        head.content_size = size;
        if (head.single_segment) {
            head.window = size;
        }
    }
    head.header_size = at + fcs_bytes;
    return head;
}

/// Small reads of an extent through a 4 KiB window, for walking headers.
struct ExtentReader {
    static constexpr std::size_t Window = 4096;
    const VirtualFile& backing;
    u64 base;
    u64 size;
    std::vector<u8> buffer = std::vector<u8>(Window);
    u64 at = ~0ULL;
    std::size_t have = 0;
    u64 reads = 0;

    /// Bytes [pos, pos + n) of the extent (n <= Window); null past its end or on a short read.
    const u8* Get(u64 pos, std::size_t n) {
        if (pos > size || n > size - pos) {
            return nullptr;
        }
        if (at == ~0ULL || pos < at || pos + n > at + have) {
            const auto want = static_cast<std::size_t>(std::min<u64>(Window, size - pos));
            have = ReadRetrying(backing, buffer.data(), want, base + pos);
            ++reads;
            at = pos;
            if (have < n) {
                at = ~0ULL;
                return nullptr;
            }
        }
        return buffer.data() + (pos - at);
    }
};

/// Where the frames of a large member are, when they are independent.
struct FrameIndex {
    bool frames = false;            ///< random access; otherwise the member is decoded as a stream
    std::vector<u64> comp_offset;   ///< per frame, from the extent's start
    std::vector<u64> comp_size;     ///< per frame (its own bytes, no skippable frames)
    std::vector<u64> start;         ///< per frame and one past the last: where it starts in the member
    u64 largest = 0;                ///< the largest frame's content size
    bool one_frame = false;         ///< the whole member in one frame, with a window small enough for NupBlocks
    u64 window = 0;                 ///< that frame's
    std::string how;                ///< for the log

    std::size_t Count() const {
        return comp_offset.size();
    }
};

/// The zstd seekable format's seek table at the extent's end, if there is a sound one.
std::optional<FrameIndex> ReadSeekTable(const VirtualFile& backing, u64 base, u64 extent_size, u64 size) {
    constexpr u64 FooterSize = 9;
    if (extent_size < 8 + FooterSize) {
        return std::nullopt;
    }
    std::array<u8, FooterSize> footer{};
    if (ReadRetrying(backing, footer.data(), footer.size(), base + extent_size - FooterSize) != footer.size() ||
        Le32(footer.data() + 5) != SeekTableMagic || (footer[4] & 0x7C) != 0) {
        return std::nullopt;
    }
    const u64 count = Le32(footer.data());
    const u64 entry = (footer[4] & 0x80) != 0 ? 12 : 8;
    const u64 table = count * entry;
    const u64 total = 8 + table + FooterSize;
    if (count == 0 || count > (1U << 24) || total > extent_size) {
        return std::nullopt;
    }
    std::vector<u8> bytes(static_cast<std::size_t>(8 + table));
    if (ReadRetrying(backing, bytes.data(), bytes.size(), base + extent_size - total) != bytes.size() ||
        Le32(bytes.data()) != SeekTableSkippable || Le32(bytes.data() + 4) != table + FooterSize) {
        return std::nullopt;
    }
    FrameIndex index;
    index.how = "the zstd seekable format's seek table";
    u64 comp = 0;
    u64 decomp = 0;
    for (u64 i = 0; i < count; ++i) {
        const u8* e = bytes.data() + 8 + i * entry;
        const u64 c = Le32(e);
        const u64 d = Le32(e + 4);
        index.comp_offset.push_back(comp);
        index.comp_size.push_back(c);
        index.start.push_back(decomp);
        index.largest = std::max(index.largest, d);
        comp += c;
        decomp += d;
    }
    index.start.push_back(decomp);
    if (comp != extent_size - total || decomp != size) {
        return std::nullopt;
    }
    index.frames = true;
    return index;
}

/// Walks the frame and block headers of the extent (no decoding). With `probe_bytes`, logs every frame header and block
/// counts up to that far into the extent and stops there.
FrameIndex WalkFrames(const VirtualFile& backing, u64 base, u64 extent_size, u64 size, u64 frame_max,
                      std::string_view name, u64 probe_bytes) {
    FrameIndex index;
    const auto stream = [&](std::string why) {
        FrameIndex out;
        out.how = std::move(why);
        return out;
    };
    ExtentReader reader{backing, base, extent_size};
    u64 pos = 0;
    u64 decoded = 0;
    while (pos < extent_size) {
        if (probe_bytes != 0 && (pos >= probe_bytes || index.Count() >= 16)) {
            return stream("probe stopped");
        }
        const std::size_t n = static_cast<std::size_t>(std::min<u64>(MaxFrameHeader, extent_size - pos));
        const u8* p = reader.Get(pos, n);
        const auto head = p != nullptr ? ParseFrameHead(p, n) : std::nullopt;
        if (!head) {
            return stream(fmt::format("no zstd frame header at byte {} of the extent", pos));
        }
        if (head->skippable) {
            if (probe_bytes != 0) {
                LOG_INFO(Loader, "NUP probe {}: skippable frame at {} ({} bytes)", name, pos, head->skip_bytes);
            }
            pos += 8 + head->skip_bytes;
            continue;
        }
        const u64 frame_start = pos;
        pos += head->header_size;
        u64 blocks = 0;
        std::array<u64, 3> by_type{};
        u64 largest_block = 0;
        bool last = false;
        while (!last) {
            const u8* b = reader.Get(pos, 3);
            if (b == nullptr) {
                return stream(fmt::format("a block header past the extent at byte {}", pos));
            }
            const u32 header = static_cast<u32>(b[0]) | static_cast<u32>(b[1]) << 8 | static_cast<u32>(b[2]) << 16;
            last = (header & 1) != 0;
            const u32 type = (header >> 1) & 3;
            const u64 block_size = header >> 3;
            if (type == 3) {
                return stream(fmt::format("a reserved block type at byte {}", pos));
            }
            ++blocks;
            ++by_type[type];
            largest_block = std::max(largest_block, block_size);
            pos += 3 + (type == 1 ? 1 : block_size);
            if (probe_bytes != 0 && pos >= probe_bytes && !last) {
                break;
            }
        }
        if (head->checksum && last) {
            pos += 4;
        }
        if (probe_bytes != 0) {
            LOG_INFO(Loader,
                     "NUP probe {}: frame {} at {}: content {} bytes, window {} KiB{}{}{}, {} blocks ({} raw, {} rle, {} "
                     "compressed, largest {} bytes){}",
                     name, index.Count(), frame_start,
                     head->content_size ? fmt::format("{}", *head->content_size) : std::string{"not recorded"},
                     head->window >> 10, head->single_segment ? ", single segment" : "",
                     head->checksum ? ", checksum" : "", head->dict_id != 0 ? ", dictionary" : "", blocks, by_type[0],
                     by_type[1], by_type[2], largest_block,
                     last ? fmt::format(", {} bytes compressed", pos - frame_start)
                          : std::string{", continues past the probe"});
            if (!last) {
                return stream("probe stopped");
            }
        }
        if (pos > extent_size) {
            return stream("a frame running past the extent");
        }
        if (!head->content_size) {
            return stream("a frame without its content size");
        }
        if (*head->content_size > frame_max) {
            return stream(fmt::format("a frame of {} KiB (over EDEN_NUP_FRAME_MAX_KIB {})", *head->content_size >> 10,
                                      frame_max >> 10));
        }
        index.comp_offset.push_back(frame_start);
        index.comp_size.push_back(pos - frame_start);
        index.start.push_back(decoded);
        index.largest = std::max(index.largest, *head->content_size);
        decoded += *head->content_size;
        if (decoded > size) {
            return stream("frames holding more than the member's size");
        }
    }
    index.start.push_back(decoded);
    if (decoded != size || pos != extent_size) {
        return stream("frames that do not add up to the member's size");
    }
    if (index.Count() < 2) {
        return stream("one frame");
    }
    index.frames = true;
    index.how = fmt::format("a walk of the frame headers ({} reads)", reader.reads);
    return index;
}

constexpr std::array<char, 8> FrameIndexMagic{'N', 'U', 'P', 'F', 'I', 'X', '0', '1'};

std::shared_ptr<const FrameIndex> LoadFrameIndex(const std::filesystem::path& path, u64 extent_size, u64 size,
                                                 u64 frame_max) {
    std::FILE* file = std::fopen(path.string().c_str(), "rb");
    if (file == nullptr) {
        return nullptr;
    }
    SCOPE_EXIT {
        std::fclose(file);
    };
    std::array<char, 8> magic{};
    std::array<u64, 3> header{};
    if (std::fread(magic.data(), 1, magic.size(), file) != magic.size() || magic != FrameIndexMagic ||
        std::fread(header.data(), sizeof(u64), header.size(), file) != header.size() || header[0] != extent_size ||
        header[1] != size || header[2] < 2 || header[2] > (1U << 26)) {
        return nullptr;
    }
    std::vector<u64> raw(static_cast<std::size_t>(header[2] * 3));
    if (std::fread(raw.data(), sizeof(u64), raw.size(), file) != raw.size()) {
        return nullptr;
    }
    auto index = std::make_shared<FrameIndex>();
    u64 next_comp = 0;
    for (std::size_t i = 0; i < raw.size(); i += 3) {
        const u64 comp = raw[i];
        const u64 comp_size = raw[i + 1];
        if (comp < next_comp || comp_size == 0 || comp > extent_size || comp_size > extent_size - comp) {
            return nullptr;
        }
        index->comp_offset.push_back(comp);
        index->comp_size.push_back(comp_size);
        index->start.push_back(raw[i + 2]);
        next_comp = comp + comp_size;
    }
    index->start.push_back(size);
    if (index->start.front() != 0) {
        return nullptr;
    }
    for (std::size_t i = 0; i + 1 < index->start.size(); ++i) {
        if (index->start[i + 1] <= index->start[i]) {
            return nullptr;
        }
        index->largest = std::max(index->largest, index->start[i + 1] - index->start[i]);
    }
    if (index->largest > frame_max) {
        return nullptr;
    }
    index->frames = true;
    index->how = "the frame index kept by an earlier launch";
    return index;
}

void SaveFrameIndex(const std::filesystem::path& path, const FrameIndex& index, u64 extent_size, u64 size) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto fresh = path.string() + ".new";
    std::FILE* file = std::fopen(fresh.c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    const std::array<u64, 3> header{extent_size, size, index.Count()};
    bool ok = std::fwrite(FrameIndexMagic.data(), 1, FrameIndexMagic.size(), file) == FrameIndexMagic.size() &&
              std::fwrite(header.data(), sizeof(u64), header.size(), file) == header.size();
    for (std::size_t i = 0; ok && i < index.Count(); ++i) {
        const std::array<u64, 3> entry{index.comp_offset[i], index.comp_size[i], index.start[i]};
        ok = std::fwrite(entry.data(), sizeof(u64), entry.size(), file) == entry.size();
    }
    ok = std::fclose(file) == 0 && ok;
    if (!ok || std::rename(fresh.c_str(), path.string().c_str()) != 0) {
        std::remove(fresh.c_str());
    }
}

/// A file's modification time in seconds since the epoch (stat where there is one: std::filesystem's file times are
/// not used on the PS5, as in cache_use.cpp).
std::optional<s64> ModifiedSeconds(const std::filesystem::path& path) {
#ifdef _WIN32
    std::error_code ec;
    const auto written = std::filesystem::last_write_time(path, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(
        std::filesystem::file_time_type::clock::now() - written);
    return static_cast<s64>(std::time(nullptr)) - static_cast<s64>(age.count());
#else
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) {
        return std::nullopt;
    }
    return static_cast<s64>(info.st_mtime);
#endif
}

/// Removes the oldest files of `dir` (least recently modified first) until they take at most `cap` bytes (0: none).
/// Files whose name `keep` returns true for stay.
void TrimFilesOldestFirst(const std::filesystem::path& dir, u64 cap, const std::function<bool(const std::string&)>& keep,
                          const char* what) {
    if (cap == 0) {
        return;
    }
    struct Entry {
        std::filesystem::path path;
        u64 bytes;
        s64 used;
    };
    std::vector<Entry> entries;
    u64 total = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator at{dir, ec}, end; !ec && at != end; at.increment(ec)) {
        std::error_code entry_ec;
        if (!at->is_regular_file(entry_ec)) {
            continue;
        }
        const u64 bytes = at->file_size(entry_ec);
        if (entry_ec) {
            continue;
        }
        entries.push_back({at->path(), bytes, ModifiedSeconds(at->path()).value_or(0)});
        total += bytes;
    }
    if (total <= cap) {
        return;
    }
    std::ranges::sort(entries, {}, &Entry::used);
    u64 removed = 0;
    for (const Entry& entry : entries) {
        if (total <= cap) {
            break;
        }
        std::error_code remove_ec;
        if ((keep && keep(entry.path.filename().string())) || !std::filesystem::remove(entry.path, remove_ec)) {
            continue;
        }
        total -= entry.bytes;
        removed += entry.bytes;
    }
    if (removed != 0) {
        LOG_INFO(Loader, "NUP {}: removed the least recently used ({} KiB) for the {} KiB bound; {} KiB kept", what,
                 removed >> 10, cap >> 10, total >> 10);
    }
}

/// (EglantinePS5) The large kept copies (<spill dir>/large/<title>/<sha256>.bin): each game's at most `game_cap` bytes
/// (its least recently used out first), then all of them at most `total_cap` (the least recently used game's out
/// first). Never one this process uses (KeptCopiesInUse).
void TrimLargeKept(const std::filesystem::path& spill_dir, u64 game_cap, u64 total_cap) {
    const auto root = spill_dir / "large";
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) {
        return;
    }
    const auto in_use = [](const std::string& name) {
        KeptInUse& kept = KeptCopiesInUse();
        std::scoped_lock lock{kept.mutex};
        return kept.names.contains(name);
    };
    struct Game {
        std::filesystem::path dir;
        u64 bytes = 0;
        s64 used = 0;
    };
    std::vector<Game> games;
    for (std::filesystem::directory_iterator at{root, ec}, end; !ec && at != end; at.increment(ec)) {
        std::error_code entry_ec;
        if (!at->is_directory(entry_ec)) {
            continue;
        }
        if (game_cap != 0) {
            TrimFilesOldestFirst(at->path(), game_cap, in_use, "large kept copies of one game (EDEN_NUP_KEEP_GAME_MIB)");
        }
        Game game{at->path()};
        for (std::filesystem::directory_iterator file{at->path(), entry_ec}, file_end; !entry_ec && file != file_end;
             file.increment(entry_ec)) {
            std::error_code file_ec;
            if (file->is_regular_file(file_ec)) {
                game.bytes += file->file_size(file_ec);
                game.used = std::max(game.used, ModifiedSeconds(file->path()).value_or(0));
            }
        }
        games.push_back(std::move(game));
    }
    u64 total = 0;
    for (const Game& game : games) {
        total += game.bytes;
    }
    if (total_cap == 0 || total <= total_cap) {
        return;
    }
    std::ranges::sort(games, {}, &Game::used);
    for (const Game& game : games) {
        if (total <= total_cap) {
            break;
        }
        u64 removed = 0;
        bool emptied = true;
        std::error_code walk_ec;
        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_iterator file{game.dir, walk_ec}, file_end; !walk_ec && file != file_end;
             file.increment(walk_ec)) {
            files.push_back(file->path());
        }
        for (const auto& path : files) {
            std::error_code file_ec;
            const u64 bytes = std::filesystem::is_regular_file(path, file_ec) ? std::filesystem::file_size(path, file_ec)
                                                                             : 0;
            const auto name = path.filename().string();
            if (in_use(name) || !std::filesystem::remove(path, file_ec)) {
                emptied = false;
                continue;
            }
            removed += bytes;
        }
        if (emptied) {
            std::filesystem::remove(game.dir, walk_ec);
        }
        total -= std::min(total, removed);
        if (removed != 0) {
            LOG_INFO(Loader,
                     "NUP large kept copies: removed {} MiB of game {} (least recently used) for the {} MiB bound "
                     "(EDEN_NUP_KEEP_LARGE_MIB); {} MiB kept",
                     removed >> 20, game.dir.filename().string(), total_cap >> 20, total >> 20);
        }
    }
}

/// Large members whose layout this process found, by their SHA-256 and sizes: the containers of one launch (5-6 of the
/// same file) look once. A few entries at most.
struct LayoutMemo {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<const FrameIndex>> layouts;
};

LayoutMemo& Layouts() {
    static LayoutMemo* const memo = new LayoutMemo;
    return *memo;
}

/// Background decoders running in this process (EDEN_NUP_BG_DECODERS).
std::atomic<unsigned> background_decoders{0};

} // namespace

namespace {

/// Where a long decode's time went (EglantinePS5), for its log lines.
struct DecodeTimes {
    using Clock = std::chrono::steady_clock;
    double read{}, decode{}, hash{}, write{};  // seconds
    double slowest_write{};
    u64 writes{};

    /// Seconds since `from`, which moves to now.
    static double Lap(Clock::time_point& from) {
        const auto now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - from).count();
        from = now;
        return seconds;
    }
    void Wrote(double seconds) {
        write += seconds;
        slowest_write = std::max(slowest_write, seconds);
        ++writes;
    }
    std::string Text() const {
        return fmt::format("read {:.1f} s, decode {:.1f} s, hash {:.1f} s, write {:.1f} s in {} writes, the slowest "
                           "{:.0f} ms",
                           read, decode, hash, write, writes, slowest_write * 1000.0);
    }
};

/// Writes at `offset`: in one system call where there is one, else through the stream. The caller holds the file.
bool WriteWhole(const Common::FS::IOFile& file, const u8* data, std::size_t length, u64 offset) {
    const std::size_t put = file.WriteAt(data, length, static_cast<s64>(offset));
    if (put != SIZE_MAX) {
        return put == length;
    }
    return file.Seek(static_cast<s64>(offset)) && file.WriteSpan(std::span<const u8>{data, length}) == length &&
           file.Flush();
}

/// Reads at `offset`, not through the stream's buffer where there is another way. The caller holds the file.
std::size_t ReadWhole(const Common::FS::IOFile& file, u8* data, std::size_t length, u64 offset) {
    const std::size_t got = file.ReadAt(data, length, static_cast<s64>(offset));
    if (got != SIZE_MAX) {
        return got;
    }
    return file.Seek(static_cast<s64>(offset)) ? file.ReadSpan(std::span{data, length}) : 0;
}

} // namespace

/// The decoded prefix of one zstd member, grown as reads need more of it. Reads below
/// `decoded` never wait on decoding.
struct NupMember {
    ~NupMember() {
        file.Close();
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }

    std::atomic<u64> decoded{};

    // Whoever sets decoding owns the decoder state below until it clears it again.
    std::mutex mutex;
    std::condition_variable progress;
    bool decoding{};
    bool failed{};
    // (EglantinePS5, EDEN_NUP_SEEK) A background thread decodes it (its decoder is never freed for another's), and
    // whether its decoded copy is kept for later launches (decided when decoding starts).
    bool background{};
    bool keep{};

    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx{nullptr, &ZSTD_freeDCtx};
    u64 consumed{};
    u64 produced{};
    std::size_t last_result{};
    bool started{};
    // (EglantinePS5) A large member's decoded bytes not in the file yet, the last `held` before `produced`
    // (EDEN_NUP_SPILL_WRITE_KIB), and where its decoder's time goes.
    std::unique_ptr<u8[]> hold;
    std::size_t held{};
    DecodeTimes times;

    // A member up to half the cache cap, decoded in place.
    std::unique_ptr<u8[]> data;

    // A larger member, decoded into a temporary file (`path`, removed with the member) that
    // becomes the kept copy once complete (`path` empty then).
    std::mutex file_mutex;
    std::filesystem::path path;
    Common::FS::IOFile file;
    // SHA-256 of the spilled output so far, from its first byte.
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash{nullptr, &EVP_MD_CTX_free};
};

/// Members of one container, shared by all files opened from it. In-memory members are charged
/// their full size, plus DecoderCharge while partly decoded, against `cap` and evicted least
/// recently used first; spilled members last as long as the container.
struct NupDecompressCache {
    struct Entry {
        std::size_t file_index;
        std::size_t charge;
        std::shared_ptr<NupMember> member;
    };

    std::mutex mutex;
    std::list<Entry> lru;
    std::unordered_map<std::size_t, std::list<Entry>::iterator> index;
    std::unordered_map<std::size_t, std::shared_ptr<NupMember>> spills;
    // Spilled members holding a decoder, newest first.
    std::list<NupMember*> spill_decoders;
    std::size_t bytes{};
    std::size_t cap{};
    // (EglantinePS5) Members larger than this are decoded into a file instead (half the cap the
    // container was made with), whatever the in-memory cap is now
    std::size_t spill_above{};
    std::filesystem::path spill_dir;

    // (EglantinePS5, EDEN_NUP_SEEK) Set before any file is opened, never changed.
    SeekConfig seek;
    bool joined{};  ///< NupContainer::JoinedFrame
    std::string game_key{"0000000000000000"};  ///< the large kept copies' folder: the base title, 16 hex digits
    /// Member files open from this cache (not the background decoders' own): a background decode stops at 0.
    std::atomic<std::size_t> open_files{0};

    struct LayoutSlot {
        std::once_flag once;
        std::shared_ptr<const FrameIndex> index;
    };
    std::unordered_map<std::size_t, std::shared_ptr<LayoutSlot>> layouts;  // under mutex
    std::unordered_map<std::size_t, std::shared_ptr<NupBlocks>> blocks;    // under mutex; null: decoded as a stream

    std::shared_ptr<LayoutSlot> LayoutFor(std::size_t file_index) {
        std::scoped_lock lock{mutex};
        auto& slot = layouts[file_index];
        if (!slot) {
            slot = std::make_shared<LayoutSlot>();
        }
        return slot;
    }

    /// Decoded frames of members with independent frames, least recently used out first, at most seek.frame_cache.
    struct Frame {
        std::unique_ptr<u8[]> bytes;
        std::size_t size{};
    };
    std::mutex frame_mutex;
    std::list<std::pair<u64, std::shared_ptr<const Frame>>> frame_lru;
    std::unordered_map<u64, decltype(frame_lru)::iterator> frame_map;
    std::size_t frame_bytes{};
    u64 frame_hits{};
    u64 frame_misses{};

    static u64 FrameKey(std::size_t file_index, std::size_t frame) {
        return static_cast<u64>(file_index) << 32 | static_cast<u64>(frame);
    }

    std::shared_ptr<const Frame> GetFrame(u64 key) {
        std::scoped_lock lock{frame_mutex};
        const auto it = frame_map.find(key);
        if (it == frame_map.end()) {
            ++frame_misses;
            return nullptr;
        }
        ++frame_hits;
        frame_lru.splice(frame_lru.begin(), frame_lru, it->second);
        return it->second->second;
    }

    void PutFrame(u64 key, std::shared_ptr<const Frame> frame) {
        if (frame->size > seek.frame_cache) {
            return;
        }
        std::scoped_lock lock{frame_mutex};
        if (frame_map.contains(key)) {
            return;  // another thread decoded it too
        }
        while (frame_bytes + frame->size > seek.frame_cache && !frame_lru.empty()) {
            frame_bytes -= frame_lru.back().second->size;
            frame_map.erase(frame_lru.back().first);
            frame_lru.pop_back();
        }
        frame_bytes += frame->size;
        frame_lru.emplace_front(key, std::move(frame));
        frame_map.emplace(key, frame_lru.begin());
    }

    bool Spills(u64 size) const {
        return size > spill_above;
    }

    std::shared_ptr<NupMember> Get(std::size_t file_index, u64 size) {
        std::scoped_lock lock{mutex};
        if (Spills(size)) {
            auto& member = spills[file_index];
            if (!member) {
                member = std::make_shared<NupMember>();
            }
            return member;
        }
        if (const auto it = index.find(file_index); it != index.end()) {
            lru.splice(lru.begin(), lru, it->second);
            return it->second->member;
        }
        const std::size_t charge = static_cast<std::size_t>(size) + DecoderCharge;
        while (bytes + charge > cap && !lru.empty()) {
            bytes -= lru.back().charge;
            index.erase(lru.back().file_index);
            lru.pop_back();
        }
        bytes += charge;
        lru.push_front({file_index, charge, std::make_shared<NupMember>()});
        index.emplace(file_index, lru.begin());
        return lru.front().member;
    }

    /// Registers the new decoder of a spilled member the caller decodes, and frees the decoders of
    /// idle spilled members beyond MaxSpillDecoders.
    void AddSpillDecoder(NupMember& member) {
        std::scoped_lock lock{mutex};
        spill_decoders.push_front(&member);
        auto it = spill_decoders.end();
        while (spill_decoders.size() > MaxSpillDecoders &&
               it != std::next(spill_decoders.begin())) {
            --it;
            NupMember& other = **it;
            std::unique_lock other_lock{other.mutex, std::try_to_lock};
            if (!other_lock || other.decoding || other.background) {
                continue;
            }
            other.dctx.reset();
            other.hold.reset();
            it = spill_decoders.erase(it);
        }
    }

    void RemoveSpillDecoder(NupMember& member) {
        std::scoped_lock lock{mutex};
        spill_decoders.remove(&member);
    }

    /// Stops charging a member's decoder once it is freed.
    void ReleaseDecoder(std::size_t file_index, const NupMember& member) {
        std::scoped_lock lock{mutex};
        const auto it = index.find(file_index);
        if (it == index.end() || it->second->member.get() != &member ||
            it->second->charge < DecoderCharge) {
            return;
        }
        it->second->charge -= DecoderCharge;
        bytes -= DecoderCharge;
    }
};

namespace {

/// A member file whose extent is zstd-compressed, decoded from its start as reads need it and
/// shared through the container's cache.
class NupVfsFile final : public VfsFile {
public:
    NupVfsFile(VirtualFile backing_, u64 extent_offset_, u64 extent_size_, u64 uncompressed_size_,
               std::string name_, std::shared_ptr<NupDecompressCache> cache_,
               std::size_t cache_index_, const std::array<u8, 0x20>& sha256_, bool counted_ = true)
        : backing(std::move(backing_)), extent_offset(extent_offset_), extent_size(extent_size_),
          uncompressed_size(uncompressed_size_), name(std::move(name_)), cache(std::move(cache_)),
          cache_index(cache_index_), spilled(cache->Spills(uncompressed_size)), sha256(sha256_),
          large(cache->seek.on && uncompressed_size_ >= cache->seek.min_bytes),
          persist(sha256_ != std::array<u8, 0x20>{} && uncompressed_size_ >= PersistMinBytes &&
                  (!large || (cache->seek.game_keep != 0 && uncompressed_size_ <= cache->seek.game_keep))),
          counted(counted_) {
        if (counted) {
            cache->open_files.fetch_add(1, std::memory_order_relaxed);
        }
    }

    ~NupVfsFile() override {
        if (counted) {
            cache->open_files.fetch_sub(1, std::memory_order_acq_rel);
        }
    }

    std::string GetName() const override {
        return name;
    }

    std::size_t GetSize() const override {
        return static_cast<std::size_t>(uncompressed_size);
    }

    bool Resize(std::size_t) override {
        return false;
    }

    VirtualDir GetContainingDirectory() const override {
        return nullptr;
    }

    bool IsWritable() const override {
        return false;
    }

    bool IsReadable() const override {
        return true;
    }

    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (length == 0 || offset >= uncompressed_size) {
            return 0;
        }
        length = std::min(length, static_cast<std::size_t>(uncompressed_size) - offset);
        const u64 end = static_cast<u64>(offset) + length;

        if (const bool framed = Framed(); large || framed || Direct()) {
            // (EglantinePS5, EDEN_NUP_SEEK) Independent frames: only the frames this read touches are decoded.
            if (const auto& layout = Layout(); layout->frames) {
                return ReadFrames(*layout, data, length, offset);
            } else if (!framed && layout->one_frame && spilled && cache->seek.blocks) {
                // One frame: its raw blocks from the container, the others from their decoded copy.
                if (const auto blocks = Blocks(layout->window)) {
                    if (const auto got = blocks->Read(data, length, offset)) {
                        return *got;
                    }
                }
            }
        }
        const auto member = cache->Get(cache_index, uncompressed_size);
        if (const u64 decoded = member->decoded.load(std::memory_order_acquire); decoded < end) {
            // A read just past the decoded prefix, like the next chunk of a stream or the start of
            // a file, decodes only that far. A read further in decodes the whole member, as the
            // old reader did, so a random reader stalls once per member rather than repeatedly.
            // (EglantinePS5) A large member decoded in the background: only as far as this read needs (the decoder
            // goes on by itself).
            const bool background = large && spilled && StartBackground(member);
            const u64 target = background || end - decoded <= NearDecode ? end : uncompressed_size;
            if (!DecodeTo(*member, end, target)) {
                return 0;
            }
        }
        if (!spilled) {
            std::memcpy(data, member->data.get() + offset, length);
            return length;
        }
        std::scoped_lock lock{member->file_mutex};
        if (Holding()) {
            return ReadWhole(member->file, data, length, offset);
        }
        // (Written through the stream, so read through it.)
        if (!member->file.Seek(static_cast<s64>(offset))) {
            return 0;
        }
        return member->file.ReadSpan(std::span{data, length});
    }

    std::size_t Write(const u8*, std::size_t, std::size_t) override {
        return 0;
    }

    bool Rename(std::string_view new_name) override {
        name = std::string(new_name);
        return true;
    }

    /// (EglantinePS5, EDEN_NUP_SEEK) The background decode of a large member with no independent frames: from where
    /// it is to its end, a step at a time, at low priority, until done or no file of the cache is open any more.
    void BackgroundDecode(NupMember& member) const {
        Common::SetCurrentThreadName("NupDecode");
        Common::SetCurrentThreadToBackgroundWork();
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        constexpr u64 LogEvery = 512ULL << 20;
        const auto began = std::chrono::steady_clock::now();
        const u64 from = member.decoded.load(std::memory_order_acquire);
        u64 logged = from / LogEvery;
        bool stopped = false;
        std::unique_lock lock{member.mutex};
        while (member.decoded.load(std::memory_order_acquire) < uncompressed_size && !member.failed) {
            if (cache->open_files.load(std::memory_order_acquire) == 0) {
                stopped = true;
                break;
            }
            if (member.decoding) {
                member.progress.wait(lock);
                continue;
            }
            member.decoding = true;
            lock.unlock();
            const bool ok = DecodeStep(member);
            lock.lock();
            member.decoding = false;
            member.failed = !ok;
            member.progress.notify_all();
            if (const u64 now_decoded = member.decoded.load(std::memory_order_acquire);
                ok && now_decoded / LogEvery != logged && now_decoded < uncompressed_size) {
                logged = now_decoded / LogEvery;
                const double seconds =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
                const double rate = seconds > 0 ? static_cast<double>((now_decoded - from) >> 20) / seconds : 0.0;
                LOG_INFO(Loader,
                         "NUP member {}: background decode at {} of {} MiB ({:.0f} MiB/s, about {:.0f} s left; so far {})",
                         name, now_decoded >> 20, uncompressed_size >> 20, rate,
                         rate > 0 ? static_cast<double>((uncompressed_size - now_decoded) >> 20) / rate : 0.0,
                         member.times.Text());
            }
        }
        member.background = false;
        const u64 done = member.decoded.load(std::memory_order_acquire);
        const bool failed = member.failed;
        const bool kept = member.keep;
        // (LoadKept serves the whole member without decoding any of it)
        const bool from_copy = done == uncompressed_size && member.produced == 0;
        lock.unlock();
        background_decoders.fetch_sub(1, std::memory_order_acq_rel);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        if (stopped) {
            LOG_INFO(Loader, "NUP member {}: background decode stopped at {} of {} MiB (no file of it open any more)",
                     name, done >> 20, uncompressed_size >> 20);
        } else if (!failed) {
            LOG_INFO(Loader, "NUP member {}: background decode done, {} MiB in {:.1f} s{}", name,
                     (done - from) >> 20, seconds,
                     from_copy ? " (its kept copy)"
                     : kept ? "; kept for later launches" : "; not kept (see EDEN_NUP_KEEP_GAME_MIB)");
        }
    }

private:
    /// (EglantinePS5) Of a joined file, and written as frames with a seek table.
    bool Framed() const {
        return cache->joined && uncompressed_size > NupContainer::JoinedFrame;
    }

    /// (EDEN_NUP_DIRECT) A member that would go to the spill file, read in place where its layout allows it.
    bool Direct() const {
        return spilled && cache->seek.on && cache->seek.direct;
    }

    /// (EglantinePS5, EDEN_NUP_SEEK) The member's frame layout, found once per process (the containers of a launch
    /// share it) and kept on disk when it took a walk of its headers.
    const std::shared_ptr<const FrameIndex>& Layout() const {
        const auto slot = cache->LayoutFor(cache_index);
        std::call_once(slot->once, [&] { slot->index = FindLayout(); });
        return slot->index;
    }

    /// (EglantinePS5, EDEN_NUP_BLOCKS) The reader of this one-frame member by its blocks, made at the first read; null
    /// when an earlier launch kept the whole member decoded (that copy is read).
    std::shared_ptr<NupBlocks> Blocks(u64 window) const {
        std::scoped_lock lock{cache->mutex};
        const auto [at, fresh] = cache->blocks.try_emplace(cache_index);
        if (!fresh) {
            return at->second;
        }
        std::error_code ec;
        if (persist && std::filesystem::file_size(KeptPath(), ec) == uncompressed_size && !ec) {
            return nullptr;
        }
        NupBlocks::Options options;
        options.name = name;
        options.sha256 = sha256;
        options.window = window;
        options.side_percent = cache->seek.block_side_percent;
        options.readers = cache->seek.block_readers;
        options.kept = cache->spill_dir / "large" / cache->game_key / (Hex(sha256) + ".blk");
        // In use before it is looked for: no trim takes it while this process runs.
        NoteKeptInUse(options.kept);
        options.keep = sha256 != std::array<u8, 0x20>{} && cache->seek.game_keep != 0 &&
                       uncompressed_size / 100 * options.side_percent <= cache->seek.game_keep &&
                       (std::filesystem::exists(options.kept, ec) ||
                        RoomToKeep(uncompressed_size / 100 * options.side_percent));
        std::random_device random;
        options.work = cache->spill_dir / (options.keep ? fmt::format("{}.{}-{:08x}{:08x}.part", Hex(sha256),
                                                                      CurrentProcessId(), random(), random())
                                                        : fmt::format("{}-{:08x}{:08x}-{}.tmp", CurrentProcessId(),
                                                                      random(), random(), cache_index));
        // (The cache owns the reader, so the reader only looks at it.)
        options.wanted = [weak = std::weak_ptr{cache}] {
            const auto owner = weak.lock();
            return owner && owner->open_files.load(std::memory_order_acquire) != 0;
        };
        options.on_kept = [dir = cache->spill_dir, game = cache->seek.game_keep, all = cache->seek.large_keep] {
            TrimLargeKept(dir, game, all);
        };
        at->second = std::make_shared<NupBlocks>(backing, extent_offset, extent_size, uncompressed_size,
                                                 std::move(options));
        return at->second;
    }

    std::shared_ptr<const FrameIndex> FindLayout() const {
        const auto stream = [](std::string why) {
            auto index = std::make_shared<FrameIndex>();
            index->how = std::move(why);
            return std::shared_ptr<const FrameIndex>{std::move(index)};
        };
        if (extent_size > backing->GetSize() || extent_offset > backing->GetSize() - extent_size) {
            return stream("extent out of range");
        }
        if (Framed()) {
            auto table = ReadSeekTable(backing, extent_offset, extent_size, uncompressed_size);
            if (!table || table->largest > cache->seek.frame_max) {
                LOG_ERROR(Loader, "NUP member {}: no sound seek table in a joined file", name);
                return stream("no seek table");
            }
            return std::make_shared<const FrameIndex>(std::move(*table));
        }
        const bool named = sha256 != std::array<u8, 0x20>{};
        const std::string key = named ? fmt::format("{}:{}:{}", Hex(sha256), extent_size, uncompressed_size) : "";
        if (named) {
            LayoutMemo& memo = Layouts();
            std::scoped_lock lock{memo.mutex};
            if (const auto it = memo.layouts.find(key); it != memo.layouts.end()) {
                return it->second;
            }
        }
        const auto began = std::chrono::steady_clock::now();
        const auto index_path = cache->spill_dir / "index" / (Hex(sha256) + ".fidx");
        std::shared_ptr<const FrameIndex> layout;
        if (named) {
            layout = LoadFrameIndex(index_path, extent_size, uncompressed_size, cache->seek.frame_max);
            if (layout) {
                Common::FS::TouchCacheFile(index_path);
            }
        }
        if (cache->seek.probe) {
            const bool table = ReadSeekTable(backing, extent_offset, extent_size, uncompressed_size).has_value();
            LOG_INFO(Loader, "NUP probe {}: {} bytes in {} bytes of zstd; seek table at the end: {}", name,
                     uncompressed_size, extent_size, table ? "yes" : "no");
            WalkFrames(backing, extent_offset, extent_size, uncompressed_size, ~0ULL, name, 8ULL << 20);
        }
        if (!layout) {
            if (auto table = ReadSeekTable(backing, extent_offset, extent_size, uncompressed_size)) {
                if (table->largest <= cache->seek.frame_max) {
                    layout = std::make_shared<const FrameIndex>(std::move(*table));
                } else {
                    layout = stream(fmt::format("a seek table with frames up to {} KiB (over EDEN_NUP_FRAME_MAX_KIB)",
                                                table->largest >> 10));
                }
            }
        }
        if (!layout) {
            // One frame holding the whole member needs no walk: its header says so.
            std::array<u8, MaxFrameHeader> head_bytes{};
            const auto n = static_cast<std::size_t>(std::min<u64>(MaxFrameHeader, extent_size));
            const auto head = ReadRetrying(backing, head_bytes.data(), n, extent_offset) == n
                                  ? ParseFrameHead(head_bytes.data(), n)
                                  : std::nullopt;
            if (!head || head->skippable) {
                layout = stream("no zstd frame at its start");
            } else if (!head->content_size) {
                layout = stream(fmt::format("a first frame without its content size (window {} KiB)", head->window >> 10));
            } else if (*head->content_size >= uncompressed_size) {
                auto one = std::make_shared<FrameIndex>();
                one->how = fmt::format("one zstd frame (window {} KiB{})", head->window >> 10,
                                       head->checksum ? ", checksum" : "");
                one->one_frame = *head->content_size == uncompressed_size && head->dict_id == 0 &&
                                 head->window <= NupBlocks::MaxWindow;
                one->window = head->window;
                layout = std::move(one);
            } else if (*head->content_size > cache->seek.frame_max) {
                layout = stream(fmt::format("a first frame of {} KiB (over EDEN_NUP_FRAME_MAX_KIB)",
                                            *head->content_size >> 10));
            } else {
                auto walked = WalkFrames(backing, extent_offset, extent_size, uncompressed_size, cache->seek.frame_max,
                                         name, 0);
                if (walked.frames && named) {
                    SaveFrameIndex(index_path, walked, extent_size, uncompressed_size);
                    TrimFilesOldestFirst(index_path.parent_path(), cache->seek.index_cap, {},
                                         "frame indexes (EDEN_NUP_INDEX_KIB)");
                }
                layout = std::make_shared<const FrameIndex>(std::move(walked));
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        if (layout->frames) {
            LOG_INFO(Loader,
                     "NUP member {} ({} MiB, {} MiB compressed): {} independent zstd frames, the largest {} KiB, from {} "
                     "in {:.0f} ms: read at random, frame by frame",
                     name, uncompressed_size >> 20, extent_size >> 20, layout->Count(), layout->largest >> 10,
                     layout->how, ms);
        } else if (layout->one_frame && spilled && cache->seek.blocks) {
            LOG_INFO(Loader, "NUP member {} ({} MiB, {} MiB compressed): {}, found in {:.0f} ms: read by its blocks", name,
                     uncompressed_size >> 20, extent_size >> 20, layout->how, ms);
        } else {
            LOG_INFO(Loader,
                     "NUP member {} ({} MiB, {} MiB compressed): {}, found in {:.0f} ms: decoded from its start{}{}",
                     name, uncompressed_size >> 20, extent_size >> 20, layout->how, ms, large ? " in the background" : "",
                     !spilled    ? " (no: held in memory, EDEN_NUP_SPILL_MIB)"
                     : persist   ? ", kept for later launches"
                                 : "; not kept (over EDEN_NUP_KEEP_GAME_MIB, or no SHA-256): decoded at every launch");
        }
        if (named) {
            LayoutMemo& memo = Layouts();
            std::scoped_lock lock{memo.mutex};
            if (memo.layouts.size() >= 64) {
                memo.layouts.clear();
            }
            memo.layouts.emplace(key, layout);
        }
        return layout;
    }

    /// Reads from the frames of a member of independent frames, decoding the ones not in the cache.
    std::size_t ReadFrames(const FrameIndex& layout, u8* data, std::size_t length, std::size_t offset) const {
        std::size_t frame = static_cast<std::size_t>(
            std::upper_bound(layout.start.begin(), layout.start.end(), static_cast<u64>(offset)) -
            layout.start.begin() - 1);
        std::size_t done = 0;
        while (done < length && frame < layout.Count()) {
            const u64 key = NupDecompressCache::FrameKey(cache_index, frame);
            auto decoded = cache->GetFrame(key);
            if (!decoded) {
                decoded = DecodeFrame(layout, frame);
                if (!decoded) {
                    return 0;
                }
                cache->PutFrame(key, decoded);
            }
            const u64 within = static_cast<u64>(offset) + done - layout.start[frame];
            const auto count = static_cast<std::size_t>(std::min<u64>(length - done, decoded->size - within));
            std::memcpy(data + done, decoded->bytes.get() + within, count);
            done += count;
            ++frame;
        }
        return done;
    }

    std::shared_ptr<const NupDecompressCache::Frame> DecodeFrame(const FrameIndex& layout, std::size_t frame) const {
        thread_local std::vector<u8> compressed;
        thread_local std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx{nullptr, &ZSTD_freeDCtx};
        if (!dctx) {
            dctx.reset(ZSTD_createDCtx());
            if (!dctx) {
                return nullptr;
            }
        }
        const u64 comp_size = layout.comp_size[frame];
        const auto size = static_cast<std::size_t>(layout.start[frame + 1] - layout.start[frame]);
        compressed.resize(static_cast<std::size_t>(comp_size));
        if (ReadRetrying(backing, compressed.data(), compressed.size(), extent_offset + layout.comp_offset[frame]) !=
            compressed.size()) {
            LOG_ERROR(Loader, "NUP member {}: short read of frame {}", name, frame);
            return nullptr;
        }
        auto out = std::make_shared<NupDecompressCache::Frame>();
        out->bytes = std::make_unique_for_overwrite<u8[]>(size);
        out->size = size;
        // (A frame's own checksum, when it has one, is checked by zstd.)
        const std::size_t result = [&] {
            const ReadTimes::Zstd timed{size};
            return ZSTD_decompressDCtx(dctx.get(), out->bytes.get(), size, compressed.data(), compressed.size());
        }();
        if (ZSTD_isError(result) || result != size) {
            LOG_ERROR(Loader, "NUP member {}: frame {} does not decode: {}", name, frame,
                      ZSTD_isError(result) ? ZSTD_getErrorName(result) : "wrong size");
            dctx.reset();
            return nullptr;
        }
        if (compressed.capacity() > (64ULL << 20)) {
            compressed = {};
        }
        return out;
    }

    /// Starts the background decode of this large spilled member unless it runs or EDEN_NUP_BG_DECODERS run already.
    /// True when one runs for it.
    bool StartBackground(const std::shared_ptr<NupMember>& member) const {
        {
            std::scoped_lock lock{member->mutex};
            if (member->background) {
                return true;
            }
            if (member->failed || member->decoded.load(std::memory_order_acquire) >= uncompressed_size) {
                return false;
            }
            unsigned running = background_decoders.load(std::memory_order_acquire);
            do {
                if (running >= cache->seek.background_decoders) {
                    return false;
                }
            } while (!background_decoders.compare_exchange_weak(running, running + 1, std::memory_order_acq_rel));
            member->background = true;
        }
        try {
            auto worker = std::make_shared<NupVfsFile>(backing, extent_offset, extent_size, uncompressed_size, name,
                                                       cache, cache_index, sha256, false);
            std::thread{[worker, member] { worker->BackgroundDecode(*member); }}.detach();
        } catch (...) {
            std::scoped_lock lock{member->mutex};
            member->background = false;
            background_decoders.fetch_sub(1, std::memory_order_acq_rel);
            return false;
        }
        return true;
    }

    /// Whether this member's output is held for writes of EDEN_NUP_SPILL_WRITE_KIB.
    bool Holding() const {
        return spilled && cache->seek.spill_write != 0;
    }
    /// Bytes held for one write: the whole piece for a large member, 2 MiB at most for the others (up to
    /// MaxSpillDecoders of them hold one at once). They went out 128 KiB at a time: a game's load waited 23 s
    /// for one read of a member of some 100 MiB (2026-12-30).
    std::size_t HoldBytes() const {
        constexpr std::size_t SmallHold = 2ULL << 20;
        return large ? cache->seek.spill_write : std::min(cache->seek.spill_write, SmallHold);
    }

    /// Decodes the member up to `target` bytes one step at a time, waiting while another thread
    /// holds the decoder. False if fewer than `end` bytes can be decoded.
    bool DecodeTo(NupMember& member, u64 end, u64 target) const {
        constexpr u64 LongDecodeBytes = 512ULL << 20;
        const u64 began_decoded = member.decoded.load(std::memory_order_acquire);
        const auto began = std::chrono::steady_clock::now();
        u64 logged_steps = 0;
        // (EglantinePS5) The start's watchdog and the loading screen see the wait move (headless/boot_watch.h).
        ::Eden::BootWatch::PrepareWait waiting;
        std::unique_lock lock{member.mutex};
        while (member.decoded.load(std::memory_order_acquire) < target) {
            waiting.Update(member.decoded.load(std::memory_order_acquire), target);
            if (member.failed) {
                return member.decoded.load(std::memory_order_acquire) >= end;
            }
            if (member.decoding) {
                member.progress.wait(lock);
                continue;
            }
            member.decoding = true;
            lock.unlock();
            const bool ok = DecodeStep(member);
            lock.lock();
            member.decoding = false;
            member.failed = !ok;
            member.progress.notify_all();
            // (EglantinePS5) A long decode says so: a tennis game's RomFS is one member of 7.6 GiB, and its
            // first read far into it kept the file-system thread decoding for more than 148 s with nothing in the
            // log (the library test ended it as "no picture"). A line at the start and every 512 MiB from there.
            if (const u64 now_decoded = member.decoded.load(std::memory_order_acquire);
                ok && target - began_decoded >= LongDecodeBytes &&
                (now_decoded - began_decoded) / LongDecodeBytes != logged_steps) {
                logged_steps = (now_decoded - began_decoded) / LongDecodeBytes;
                const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
                LOG_INFO(Loader,
                         "NUP member {}: decoding {} of {} MiB for a read at {} MiB ({} MiB in {:.1f} s, {:.0f} MiB/s; "
                         "the game waits for this read; so far {}{})",
                         name, now_decoded >> 20, uncompressed_size >> 20, end >> 20,
                         (now_decoded - began_decoded) >> 20, seconds,
                         seconds > 0 ? static_cast<double>((now_decoded - began_decoded) >> 20) / seconds : 0.0,
                         member.times.Text(),
                         !large && persist && uncompressed_size > KeepCapBytes() && KeepCapBytes() != 0
                             ? "; its kept copy is over EDEN_NUP_KEEP_MIB and goes at the next launch"
                         : large && !persist ? "; not kept (EDEN_NUP_KEEP_GAME_MIB): decoded at every launch"
                                             : "");
            }
        }
        return true;
    }

    /// Decodes the next input chunk; the caller owns the member's decoder. The last byte is
    /// published only once the extent has ended exactly at the file size. False on failure.
    bool DecodeStep(NupMember& member) const {
        u64 decoded = member.decoded.load(std::memory_order_relaxed);
        const auto finish = [&] {
            member.dctx.reset();
            member.hold.reset();
            if (spilled) {
                cache->RemoveSpillDecoder(member);
            } else {
                cache->ReleaseDecoder(cache_index, member);
            }
        };
        const auto fail = [&](const char* reason) {
            LOG_ERROR(Loader, "NUP zstd decompression of {} failed at byte {}: {}", name,
                      member.produced, reason);
            finish();
            return false;
        };
        if (!member.dctx) {
            if (!member.started) {
                member.started = true;
                if (extent_size > backing->GetSize() ||
                    extent_offset > backing->GetSize() - extent_size) {
                    return fail("extent out of range");
                }
                if (persist && LoadKept(member)) {
                    finish();
                    return true;
                }
                // (EglantinePS5) A large member is kept only with room for it and 4 GiB more on the disk.
                member.keep = persist && (!large || RoomToKeep(uncompressed_size));
                if (spilled) {
                    std::random_device random;
                    std::error_code ec;
                    std::filesystem::create_directories(cache->spill_dir, ec);
                    // The owner's process ID lets a later run remove files a crashed run left.
                    member.path =
                        member.keep ? cache->spill_dir / fmt::format("{}.{}-{:08x}{:08x}.part", Hex(sha256),
                                                                 CurrentProcessId(), random(), random())
                                : cache->spill_dir / fmt::format("{}-{:08x}{:08x}-{}.tmp",
                                                                 CurrentProcessId(), random(),
                                                                 random(), cache_index);
                    member.file.Open(member.path, Common::FS::FileAccessMode::Write);
                    member.file.Close();
                    member.file.Open(member.path, Common::FS::FileAccessMode::ReadWrite);
                    if (!member.file.IsOpen()) {
                        return fail("cannot create the temporary file");
                    }
#ifndef _WIN32
                    // Unlinked while open: the system frees it when the process ends, even on a
                    // crash. Not a member kept for later launches: Keep renames its part file to
                    // the kept copy once it is complete.
                    if (!member.keep) {
                        std::filesystem::remove(member.path, ec);
                        member.path.clear();
                    }
#endif
                } else {
                    member.data = std::make_unique_for_overwrite<u8[]>(
                        static_cast<std::size_t>(uncompressed_size));
                }
            }
            // A spilled member whose decoder was freed starts over; output already in its
            // temporary file is decoded again but not rewritten.
            member.dctx.reset(ZSTD_createDCtx());
            if (!member.dctx) {
                return fail("cannot create a decoder");
            }
            member.consumed = 0;
            member.produced = 0;
            member.held = 0;
            if (spilled) {
                member.hash.reset();
                if (member.keep) {
                    member.hash.reset(EVP_MD_CTX_new());
                    if (member.hash &&
                        EVP_DigestInit_ex(member.hash.get(), EVP_sha256(), nullptr) != 1) {
                        member.hash.reset();
                    }
                }
                cache->AddSpillDecoder(member);
            } else {
                // Decoding straight into the member skips zstd's window buffer and its copy.
                ZSTD_DCtx_setParameter(member.dctx.get(), ZSTD_d_stableOutBuffer, 1);
                ZSTD_DCtx_setParameter(member.dctx.get(), ZSTD_d_windowLogMax, ZSTD_WINDOWLOG_MAX);
            }
        }

        // (EglantinePS5) A large member in steps of 1 MiB: an eighth of the reads. A spilled member's output is held
        // until a piece of HoldBytes() is full, and goes to the file in one call.
        thread_local std::vector<u8> small_input(DecodeInputChunk);
        thread_local std::vector<u8> small_output(ZSTD_DStreamOutSize());
        thread_local std::vector<u8> large_input;
        thread_local std::vector<u8> large_output;
        if (large && large_input.empty()) {
            large_input.resize(LargeDecodeChunk);
            large_output.resize(LargeDecodeChunk);
        }
        std::vector<u8>& input = large ? large_input : small_input;
        const bool holding = Holding();
        if (holding && !member.hold) {
            member.hold = std::make_unique_for_overwrite<u8[]>(HoldBytes());
        }
        u8* const output = holding ? member.hold.get() : large ? large_output.data() : small_output.data();
        const std::size_t output_size =
            holding ? HoldBytes() : large ? large_output.size() : small_output.size();
        auto lap = DecodeTimes::Clock::now();
        // The held bytes to the file, but not those already there; false when they cannot be written.
        const auto write_held = [&] {
            const u64 at = member.produced - member.held;
            const u64 from = std::max(at, decoded);
            if (member.produced > from) {
                const auto count = static_cast<std::size_t>(member.produced - from);
                const u8* const bytes = output + (from - at);
                std::scoped_lock file_lock{member.file_mutex};
                if (holding ? !WriteWhole(member.file, bytes, count, from)
                            : !member.file.Seek(static_cast<s64>(from)) ||
                                  member.file.WriteSpan(std::span<const u8>{bytes, count}) != count) {
                    return false;
                }
                member.times.Wrote(DecodeTimes::Lap(lap));
            }
            member.held = 0;
            return true;
        };
        const auto publish = [&] {
            if (const u64 visible = std::min(member.produced, uncompressed_size - 1); visible > decoded) {
                decoded = visible;
                member.decoded.store(decoded, std::memory_order_release);
            }
        };
        // What decoded before the damage is still served.
        const auto fail_here = [&](const char* reason) {
            if (spilled && write_held()) {
                publish();
            }
            return fail(reason);
        };
        const auto chunk = static_cast<std::size_t>(
            std::min<u64>(input.size(), extent_size - member.consumed));
        if (ReadRetrying(backing, input.data(), chunk, extent_offset + member.consumed) != chunk) {
            return fail_here("short read of the compressed data");
        }
        member.times.read += DecodeTimes::Lap(lap);
        member.consumed += chunk;
        ZSTD_inBuffer in{input.data(), chunk, 0};
        bool flush = false;
        while (in.pos < in.size || flush) {
            ZSTD_outBuffer out =
                spilled
                    ? ZSTD_outBuffer{output + member.held, output_size - member.held, 0}
                    : ZSTD_outBuffer{member.data.get(), static_cast<std::size_t>(uncompressed_size),
                                     static_cast<std::size_t>(member.produced)};
            const std::size_t in_before = in.pos;
            const std::size_t out_before = out.pos;
            {
                const ReadTimes::Zstd timed{in.size - in.pos}; // (the stored bytes: what it makes is not known yet)
                member.last_result = ZSTD_decompressStream(member.dctx.get(), &out, &in);
            }
            if (ZSTD_isError(member.last_result)) {
                return fail_here(ZSTD_getErrorName(member.last_result));
            }
            const u64 produced = out.pos - out_before;
            if (produced > uncompressed_size - member.produced) {
                return fail_here("more data than the file size");
            }
            member.times.decode += DecodeTimes::Lap(lap);
            if (spilled && member.hash && produced != 0) {
                if (EVP_DigestUpdate(member.hash.get(), static_cast<const u8*>(out.dst) + out_before,
                                     static_cast<std::size_t>(produced)) != 1) {
                    member.hash.reset();
                }
                member.times.hash += DecodeTimes::Lap(lap);
            }
            if (produced == 0 && in.pos == in_before) {
                if (in.pos < in.size) {
                    return fail_here("more data than the file size");
                }
                break;
            }
            member.produced += produced;
            flush = spilled && out.pos == out.size && member.last_result != 0;
            if (!spilled) {
                publish();
                continue;
            }
            member.held += static_cast<std::size_t>(produced);
            if (!holding || member.held == output_size) {
                if (!write_held()) {
                    return fail("cannot write the temporary file");
                }
                publish();
            }
        }
        if (member.consumed < extent_size) {
            return true;
        }
        if (member.produced != uncompressed_size || member.last_result != 0) {
            return fail_here("the data does not end at the file size");
        }
        if (spilled && !write_held()) {
            return fail("cannot write the temporary file");
        }
        if (member.keep) {
            Keep(member);
        }
        member.decoded.store(uncompressed_size, std::memory_order_release);
        finish();
        return true;
    }

    std::filesystem::path KeptPath() const {
        // (EglantinePS5) A large member's in its game's folder, under its own bounds (TrimLargeKept).
        if (large) {
            return cache->spill_dir / "large" / cache->game_key / (Hex(sha256) + ".bin");
        }
        return cache->spill_dir / (Hex(sha256) + ".bin");
    }

    /// Room on the cache's disk for keeping `bytes` of this large member, and 4 GiB more (true when it cannot be told).
    bool RoomToKeep(u64 bytes) const {
        std::error_code ec;
        const auto info = std::filesystem::space(cache->spill_dir, ec);
        if (ec || info.available >= bytes + (4ULL << 30)) {
            return true;
        }
        LOG_WARNING(Loader, "NUP member {}: not kept for later launches: {} MiB free, {} MiB needed and 4 GiB more",
                    name, info.available >> 20, bytes >> 20);
        return false;
    }

    /// Serves the member from the copy an earlier launch kept, if there is one of its size. The
    /// caller owns the member's decoder and has not started it.
    bool LoadKept(NupMember& member) const {
        const auto kept = KeptPath();
        // (EglantinePS5) In use from here on, before it is looked at: TrimKeptCopies leaves it while this process runs.
        NoteKeptInUse(kept);
        std::error_code ec;
        const auto size = std::filesystem::file_size(kept, ec);
        if (ec || size != uncompressed_size) {
            return false;
        }
        if (spilled) {
            std::scoped_lock file_lock{member.file_mutex};
            member.file.Open(kept, Common::FS::FileAccessMode::Read);
            if (!member.file.IsOpen()) {
                return false;
            }
        } else {
            Common::FS::IOFile file{kept, Common::FS::FileAccessMode::Read};
            if (!file.IsOpen()) {
                return false;
            }
            member.data =
                std::make_unique_for_overwrite<u8[]>(static_cast<std::size_t>(uncompressed_size));
            if (file.ReadSpan(std::span{member.data.get(),
                                        static_cast<std::size_t>(uncompressed_size)}) !=
                uncompressed_size) {
                member.data.reset();
                return false;
            }
        }
        member.decoded.store(uncompressed_size, std::memory_order_release);
        // (EglantinePS5) Its last use, for TrimKeptCopies' order (a read leaves the modification time), on a
        // background thread at most once an hour.
        Common::FS::TouchCacheFile(kept);
        if (large) {
            Common::FS::MarkCacheFolderUsed(kept.parent_path());
        }
        return true;
    }

    /// Keeps the completely decoded member for later launches when its SHA-256 matches the
    /// record: a spilled member's part file is renamed, an in-memory one written out. Best effort;
    /// the caller owns the member's decoder.
    void Keep(NupMember& member) const {
        std::array<u8, 0x20> digest{};
        bool hashed = false;
        if (spilled) {
            unsigned int length = 0;
            hashed = member.hash &&
                     EVP_DigestFinal_ex(member.hash.get(), digest.data(), &length) == 1 &&
                     length == digest.size();
            member.hash.reset();
        } else {
            hashed = Sha256(member.data.get(), static_cast<std::size_t>(uncompressed_size), digest);
        }
        if (!hashed || digest != sha256) {
            LOG_WARNING(Loader, "NUP member {} does not match its recorded SHA-256; not kept",
                        name);
            return;
        }
        const auto kept = KeptPath();
        // (EglantinePS5) In use before it is there, so that no trim on another thread takes it; the trim after it
        // keeps the copies under EDEN_NUP_KEEP_MIB.
        NoteKeptInUse(kept);
        std::error_code ec;
        if (spilled) {
            {
                std::scoped_lock file_lock{member.file_mutex};
                member.file.Close();
                if (large) {
                    std::filesystem::create_directories(kept.parent_path(), ec);
                }
                std::filesystem::rename(member.path, kept, ec);
                if (!ec) {
                    member.path.clear();
                    member.file.Open(kept, Common::FS::FileAccessMode::Read);
                } else {
                    member.file.Open(member.path, Common::FS::FileAccessMode::ReadWrite);
                }
            }
            if (!ec && large) {
                Common::FS::MarkCacheFolderUsed(kept.parent_path());
                TrimLargeKept(cache->spill_dir, cache->seek.game_keep, cache->seek.large_keep);
            } else if (!ec) {
                TrimKeptCopies(cache->spill_dir, KeepCapBytes());
            }
            return;
        }
        std::random_device random;
        const auto part =
            cache->spill_dir / fmt::format("{}.{}-{:08x}{:08x}.part", Hex(sha256),
                                           CurrentProcessId(), random(), random());
        std::filesystem::create_directories(cache->spill_dir, ec);
        bool written = false;
        {
            Common::FS::IOFile file{part, Common::FS::FileAccessMode::Write};
            written = file.IsOpen() &&
                      file.WriteSpan(std::span<const u8>{
                          member.data.get(), static_cast<std::size_t>(uncompressed_size)}) ==
                          uncompressed_size;
        }
        if (written) {
            if (large) {
                std::filesystem::create_directories(kept.parent_path(), ec);
            }
            std::filesystem::rename(part, kept, ec);
        }
        if (!written || ec) {
            std::filesystem::remove(part, ec);
            return;
        }
        if (large) {
            TrimLargeKept(cache->spill_dir, cache->seek.game_keep, cache->seek.large_keep);
        } else {
            TrimKeptCopies(cache->spill_dir, KeepCapBytes());
        }
    }

    VirtualFile backing;
    u64 extent_offset;
    u64 extent_size;
    u64 uncompressed_size;
    std::string name;
    std::shared_ptr<NupDecompressCache> cache;
    std::size_t cache_index;
    bool spilled;
    std::array<u8, 0x20> sha256;
    // (EglantinePS5) From EDEN_NUP_SEEK_MIN_KIB on (EDEN_NUP_SEEK): read frame by frame, or decoded in the background.
    bool large;
    // Large enough to keep decoded, with a recorded SHA-256 to name and check the copy by.
    bool persist;
    // Counted in the cache's open files (not a background decoder's own).
    bool counted;
};

} // namespace

void NupContainer::RemoveLeftoverSpills(const std::filesystem::path& dir) {
    RemoveSpillsOfEndedRuns(dir);
}

u64 NupContainer::CurrentProcessIdForSpills() {
    return CurrentProcessId();
}

void NupContainer::TrimKeptCopiesIn(const std::filesystem::path& dir, u64 cap_bytes) {
    TrimKeptCopies(dir, cap_bytes);
}

bool NupContainer::IsNupFile(const VirtualFile& file) {
    if (file == nullptr || file->GetSize() < SuperblockSize) {
        return false;
    }
    std::array<u8, 4> magic{};
    file->ReadObject(&magic, 0);
    return magic == HeaderMagic;
}

/// (EglantinePS5, boot time) The tables of contents parsed in this process, by TocShareKey: the newest one held (a
/// launch's first containers come and go before the loader's is made), the others only while a container holds them.
struct NupContainer::TocShare {
    std::mutex mutex;
    std::string newest_key;
    std::shared_ptr<const Toc> newest;
    std::unordered_map<std::string, std::weak_ptr<const Toc>> held;
};

std::shared_ptr<const NupContainer::Toc> NupContainer::ReadToc(const VirtualFile& file, Loader::ResultStatus& status,
                                                              bool& reused) {
    static TocShare share;
    const std::string key = TocShareKey(file);
    if (!key.empty()) {
        std::scoped_lock lock{share.mutex};
        std::shared_ptr<const Toc> found = key == share.newest_key ? share.newest : nullptr;
        if (const auto it = share.held.find(key); !found && it != share.held.end()) {
            found = it->second.lock();
        }
        if (found) {
            share.newest_key = key;
            share.newest = found;
            status = Loader::ResultStatus::Success;
            reused = true;
            return found;
        }
    }
    // Parsed outside the lock, so containers of other files do not wait (two of one file at once both parse, as before)
    auto parsed = std::make_shared<Toc>();
    if (!parsed->Parse(file, status)) {
        return parsed;
    }
    status = Loader::ResultStatus::Success;
    if (!key.empty()) {
        std::scoped_lock lock{share.mutex};
        std::erase_if(share.held, [](const auto& entry) { return entry.second.expired(); });
        share.held.insert_or_assign(key, parsed);
        share.newest_key = key;
        share.newest = parsed;
    }
    return parsed;
}

NupContainer::NupContainer(VirtualFile file_, std::size_t memory_cache_cap,
                           std::filesystem::path spill_dir_)
    : file(std::move(file_)), toc(std::make_shared<Toc>()),
      cache(std::make_shared<NupDecompressCache>()) {
    cache->cap = memory_cache_cap;
    cache->spill_above = memory_cache_cap / 2;
    cache->seek = ReadSeekConfig();
    if (memory_cache_cap == DefaultCacheCap) {
        // (EglantinePS5) EDEN_NUP_CACHE_MIB (default 64 on the PS5, 512 elsewhere): the decoded members
        // kept in memory, least recently used first out. At 512 MiB the cache was the heap's one
        // steady grower in a racing game's soak (soakprobe3: 1 -> 110 MiB in 2,084 members over 8
        // races, ~128 members a course load),
        // with the pool already full. Which members go to a file: EDEN_NUP_SPILL_MIB below.
#ifdef __PROSPERO__
        long mib = 64;
#else
        long mib = 512;
#endif
        if (const char* value = std::getenv("EDEN_NUP_CACHE_MIB"); value != nullptr && *value != '\0')
            mib = std::clamp<long>(std::strtol(value, nullptr, 10), 0, 4096);
        cache->cap = static_cast<std::size_t>(mib) << 20;
        // (EglantinePS5) EDEN_NUP_SPILL_MIB (default 8 on the PS5; elsewhere half the default cap, 256, as before): members
        // larger than this are read from their decoded file (the kept copy an earlier launch wrote, PersistMinBytes, or a
        // file decoded now) instead of one buffer of the heap as large as the member. At 256 a racing game's course
        // members of 48 and 56 MiB were decoded or loaded whole into the heap about once a race, mid-race: the pool had no
        // such block ("Direct allocation failed ... bytes=58720256", callers NupVfsFile::Read <- IStorage::ReadInPieces),
        // the heap's fallback took it in pieces from the game and the driver, and a second ran at 50-60% (soak5, soak6).
        // Each also pushed every other member out of the 64 MiB cache. Above PersistMinBytes, so every spilled member
        // with a SHA-256 is kept for later launches and served from that file, with no decoder.
#ifdef __PROSPERO__
        long spill_mib = 8;
#else
        long spill_mib = static_cast<long>(DefaultCacheCap >> 21);
#endif
        if (const char* value = std::getenv("EDEN_NUP_SPILL_MIB"); value != nullptr && *value != '\0')
            spill_mib = std::clamp<long>(std::strtol(value, nullptr, 10), 0, 4096);
        cache->spill_above = static_cast<std::size_t>(spill_mib) << 20;
    }
    cache->spill_dir = spill_dir_.empty()
                           ? Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "nup"
                           : std::move(spill_dir_);
    const auto start = std::chrono::steady_clock::now(); // (EglantinePS5, boot time)
    static std::once_flag sweep;
    // (EglantinePS5) And the kept copies over EDEN_NUP_KEEP_MIB: at the first container, before any is opened.
    std::call_once(sweep, [dir = cache->spill_dir] {
        RemoveSpillsOfEndedRuns(dir);
        TrimKeptCopies(dir, KeepCapBytes());
        const SeekConfig seek = ReadSeekConfig();
        TrimLargeKept(dir, seek.game_keep, seek.large_keep);
    });
    if (file == nullptr) {
        return;
    }
    bool reused = false;
    toc = ReadToc(file, status, reused);
    // (EglantinePS5, EDEN_NUP_SEEK) The large kept copies' folder: the base program's title, else the TOC's hash.
    cache->joined = toc->joined;
    if (status == Loader::ResultStatus::Success) {
        cache->game_key = Hex(toc->toc_hash).substr(0, 16);
        for (const PackageInfo& package : toc->packages) {
            if (package.kind == PackageKind::Base && package.title_id != 0) {
                cache->game_key = fmt::format("{:016X}", package.title_id);
                break;
            }
        }
    }
    if (status == Loader::ResultStatus::ErrorNullFile) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
    }
    if (status != Loader::ResultStatus::Success) {   // (EglantinePS5: which file, for the library's report)
        LOG_ERROR(Loader, "NUP container {} not read (status {})", file->GetName(), static_cast<int>(status));
    }
    // (EglantinePS5, boot time: a launch opens the game's file more than once, each its own line; after the first,
    // the table of contents parsed then is reused: EDEN_NUP_TOC_SHARE)
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (reused) {
        LOG_INFO(Loader, "Boot timing: NUP table of contents reused (parsed once) in {:.1f} ms ({} files)", ms,
                 toc->files.size());
    } else {
        LOG_INFO(Loader, "Boot timing: NUP table of contents read in {:.0f} ms ({} files)", ms, toc->files.size());
    }
}

NupContainer::~NupContainer() = default;

bool NupContainer::Toc::Parse(const VirtualFile& file, Loader::ResultStatus& status) {
    if (file->GetSize() < SuperblockSize) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    Superblock super{};
    if (file->ReadObject(&super, 0) != sizeof(Superblock)) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    if (super.magic != HeaderMagic || super.header_size < SuperblockSize || super.flags != 0) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    toc_offset = super.toc_offset;
    toc_size = super.toc_size;
    blob_offset = super.blob_offset;
    file_size = super.file_size;
    joined = std::equal(JoinedMark.begin(), JoinedMark.end(), super.reserved.begin());
    if (file_size != file->GetSize() || toc_offset < SuperblockSize || blob_offset > file_size ||
        toc_offset > blob_offset || toc_size > blob_offset - toc_offset ||
        blob_offset % 0x10 != 0) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }

    const auto toc = file->ReadBytes(static_cast<std::size_t>(toc_size),
                                     static_cast<std::size_t>(toc_offset));
    if (toc.size() != toc_size) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    std::array<u8, 0x20> toc_hash{};
    if (!Sha256(toc.data(), toc.size(), toc_hash) || toc_hash != super.toc_sha256) {
        LOG_ERROR(Loader, "NUP TOC SHA-256 mismatch, the file is corrupt or was modified");
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    this->toc_hash = toc_hash;

    TocHeader header{};
    if (toc.size() < sizeof(header)) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    std::memcpy(&header, toc.data(), sizeof(header));
    if (header.magic != TocMagic || header.package_count == 0 ||
        static_cast<u32>(header.package_count) != super.package_count) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }

    // The counts come from the file, so bound them by the TOC size before multiplying.
    if (header.dir_count > toc.size() / DirRecordSize ||
        header.file_count > toc.size() / FileRecordSize) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    const u64 needed = TocHeaderSize + static_cast<u64>(header.package_count) * PackageRecordSize +
                       header.dir_count * DirRecordSize + header.file_count * FileRecordSize;
    if (needed > toc.size() || header.pool_offset < needed || header.pool_offset > toc.size() ||
        header.pool_size > toc.size() - header.pool_offset ||
        (header.pool_offset - needed) % sizeof(u32) != 0) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    const u64 children_offset = needed;
    const u64 children_bytes = header.pool_offset - needed;
    const u8* base = toc.data();

    std::size_t pos = TocHeaderSize;
    packages.reserve(header.package_count);
    for (u32 i = 0; i < header.package_count; ++i) {
        PackageRecord record{};
        std::memcpy(&record, base + pos, sizeof(record));
        pos += PackageRecordSize;
        if (record.kind > static_cast<u8>(PackageKind::Addon) ||
            (record.flags & ~PackageFlagStandaloneUpdate) != 0 ||
            record.root_dir >= header.dir_count ||
            (record.exefs_dir != NoDir && record.exefs_dir >= header.dir_count) ||
            (record.romfs_dir != NoDir && record.romfs_dir >= header.dir_count)) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
        PackageInfo package;
        package.title_id = record.title_id;
        package.version = record.version;
        package.kind = static_cast<PackageKind>(record.kind);
        package.standalone_update = (record.flags & PackageFlagStandaloneUpdate) != 0;
        package.root_dir = record.root_dir;
        package.exefs_dir = record.exefs_dir;
        package.romfs_dir = record.romfs_dir;
        if (record.meta_size > 0 && record.meta_offset != 0 && record.meta_offset <= file_size &&
            record.meta_size <= file_size - record.meta_offset) {
            package.meta_offset = record.meta_offset;
            package.meta_size = record.meta_size;
        }
        packages.push_back(std::move(package));
    }

    dirs.resize(header.dir_count);
    for (u64 i = 0; i < header.dir_count; ++i) {
        DirRecord record{};
        std::memcpy(&record, base + pos, sizeof(record));
        pos += DirRecordSize;
        if (static_cast<u64>(record.first_child) + record.child_count >
                children_bytes / sizeof(u32) ||
            static_cast<u64>(record.name_offset) + record.name_length > header.pool_size) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
        dirs[i].name = std::string(reinterpret_cast<const char*>(base) + header.pool_offset +
                                       record.name_offset,
                                   record.name_length);
        dirs[i].first_child = record.first_child;
        dirs[i].child_count = record.child_count;
    }

    files.resize(header.file_count);
    for (u64 i = 0; i < header.file_count; ++i) {
        FileRecord record{};
        std::memcpy(&record, base + pos, sizeof(record));
        pos += FileRecordSize;
        if (record.codec > CodecZstd || record.codec_flags != 0 ||
            (record.size == 0 && (record.extent_offset != 0 || record.extent_size != 0)) ||
            (record.size != 0 &&
             (record.extent_size == 0 || record.extent_offset < blob_offset ||
              record.extent_offset % 0x10 != 0 || record.extent_offset > file_size ||
              record.extent_size > file_size - record.extent_offset)) ||
            static_cast<u64>(record.name_offset) + record.name_length > header.pool_size) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
        files[i].name = std::string(reinterpret_cast<const char*>(base) + header.pool_offset +
                                        record.name_offset,
                                    record.name_length);
        files[i].size = record.size;
        files[i].sha256 = record.sha256;
        files[i].extent_offset = record.extent_offset;
        files[i].extent_size = record.extent_size;
        files[i].codec = record.codec;
    }

    children.resize(children_bytes / sizeof(u32));
    std::memcpy(children.data(), base + children_offset, children_bytes);
    for (const u32 child : children) {
        if (child >= header.dir_count + header.file_count) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
    }

    if (!ValidateDirTree()) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }

    holds_versions = joined || (std::ranges::count(packages, PackageKind::Update, &PackageInfo::kind) > 1 &&
                                !BaseReplaced());

    for (auto& package : packages) {
        if (!ParseMeta(file, package)) {
            LOG_ERROR(Loader, "NUP package {:016X}: its metadata block does not parse", package.title_id);
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
    }
    // EglantinePS5: the container's folders (3 levels; a package's exefs/romfs only counted) and every member
    // named like control data or an icon, wherever it is: where a game without them in its packages' metadata
    // (an adventure game v1.1.1) keeps them, if anywhere
    const bool has_control = std::ranges::any_of(packages, [](const PackageInfo& package) {
        return !package.nacp.empty() || !package.icon.empty() || !package.localized_icons.empty();
    });
    if (!dirs.empty() && !has_control) {
        std::set<u32> counted;
        for (const auto& package : packages) {
            counted.insert(package.exefs_dir);
            counted.insert(package.romfs_dir);
        }
        int lines = 0;
        std::function<void(u32, int, const std::string&)> walk = [&](u32 dir, int depth, const std::string& at) {
            const DirNode& node = dirs[dir];
            std::size_t sub = 0, member = 0;
            for (u64 slot = node.first_child; slot < u64{node.first_child} + node.child_count; ++slot)
                (children[slot] < dirs.size() ? sub : member)++;
            if (lines++ < 80)
                LOG_INFO(Loader, "NUP tree {}/ : {} folders, {} files", at, sub, member);
            if (depth >= 3 || counted.contains(dir)) return;
            for (u64 slot = node.first_child; slot < u64{node.first_child} + node.child_count; ++slot) {
                const u32 child = children[slot];
                if (child < dirs.size()) {
                    walk(child, depth + 1, at + "/" + dirs[child].name);
                } else if (const auto index = child - dirs.size(); index < files.size() && lines++ < 80) {
                    LOG_INFO(Loader, "NUP tree {}/{} ({} bytes)", at, files[index].name, files[index].size);
                }
            }
        };
        for (const auto& package : packages)
            if (package.root_dir < dirs.size()) walk(package.root_dir, 0, fmt::format("{:016X}", package.title_id));
        int named = 0;
        for (const auto& member : files) {
            std::string lower = member.name;
            std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if ((lower.ends_with(".nacp") || (lower.starts_with("icon_") && lower.ends_with(".dat")) ||
                 lower.ends_with(".jpg") || lower.ends_with(".jpeg")) && named++ < 40)
                LOG_INFO(Loader, "NUP member named like control data or an icon: {} ({} bytes)", member.name, member.size);
        }
        LOG_INFO(Loader, "NUP container: {} folders, {} files, {} named like control data or an icon",
                 dirs.size(), files.size(), named);
    }
    // EglantinePS5: what each package holds (the library's name, cover and version come from there)
    for (const auto& package : packages) {
        LOG_INFO(Loader, "NUP package {:016X} kind {} version {}{}: metadata {} bytes (control {}, icon {}, "
                 "{} localized icons, {} localized titles, title '{}', display version '{}')",
                 package.title_id, static_cast<int>(package.kind), package.version,
                 package.standalone_update ? " standalone" : "", package.meta_size, package.nacp.size(),
                 package.icon.size(), package.localized_icons.size(), package.localized_titles.size(),
                 package.title_name, package.display_version);
    }
    return true;
}

bool NupContainer::Toc::BaseReplaced() const {
    const PackageInfo* base = nullptr;
    const PackageInfo* newest = nullptr;
    for (const auto& package : packages) {
        if (package.kind == PackageKind::Base && base == nullptr) {
            base = &package;
        }
        if (package.kind == PackageKind::Update &&
            (newest == nullptr || package.version > newest->version)) {
            newest = &package;
        }
    }
    if (base == nullptr || newest == nullptr || base->romfs_dir == NoDir || newest->romfs_dir == NoDir) {
        return false;
    }
    std::vector<std::pair<u32, u32>> pairs{{base->romfs_dir, newest->romfs_dir}};
    while (!pairs.empty()) {
        const auto [ours, theirs] = pairs.back();
        pairs.pop_back();
        std::map<std::pair<bool, std::string_view>, u32> named; // (a folder, its name)
        const auto of = [this](u32 dir) {
            return std::span{children}.subspan(dirs[dir].first_child, dirs[dir].child_count);
        };
        const auto key = [this](u32 child) {
            return child < dirs.size() ? std::pair{true, std::string_view{dirs[child].name}}
                                       : std::pair{false, std::string_view{files[child - dirs.size()].name}};
        };
        for (const u32 child : of(theirs)) {
            named.emplace(key(child), child);
        }
        for (const u32 child : of(ours)) {
            const auto found = named.find(key(child));
            if (found == named.end()) {
                continue;
            }
            if (child < dirs.size()) {
                pairs.emplace_back(child, found->second);
            } else if (const auto& mine = files[child - dirs.size()];
                       mine.size != 0 && mine.extent_offset == files[found->second - dirs.size()].extent_offset) {
                return true;
            }
        }
    }
    return false;
}

bool NupContainer::Toc::ValidateDirTree() const {
    enum : u8 { Unvisited, InProgress, Done };
    struct Frame {
        u32 dir;
        u32 next;
    };
    std::vector<u8> state(dirs.size(), Unvisited);
    std::vector<u32> height(dirs.size(), 0);
    std::vector<Frame> stack;
    for (u32 start = 0; start < dirs.size(); ++start) {
        if (state[start] != Unvisited) {
            continue;
        }
        state[start] = InProgress;
        stack.push_back({start, 0});
        while (!stack.empty()) {
            const Frame frame = stack.back();
            const DirNode& node = dirs[frame.dir];
            if (frame.next == node.child_count) {
                state[frame.dir] = Done;
                stack.pop_back();
                if (!stack.empty()) {
                    u32& parent_height = height[stack.back().dir];
                    parent_height = (std::max)(parent_height, height[frame.dir] + 1);
                }
                continue;
            }
            ++stack.back().next;
            const u32 child = children[static_cast<std::size_t>(node.first_child) + frame.next];
            if (child >= dirs.size()) {
                continue;
            }
            if (state[child] == InProgress) {
                LOG_ERROR(Loader, "NUP directory tree contains a cycle");
                return false;
            }
            if (stack.size() + height[child] + 1 > MaxDirDepth) {
                LOG_ERROR(Loader, "NUP directory tree is nested too deeply");
                return false;
            }
            if (state[child] == Done) {
                height[frame.dir] = (std::max)(height[frame.dir], height[child] + 1);
            } else {
                state[child] = InProgress;
                stack.push_back({child, 0});
            }
        }
    }
    return true;
}

bool NupContainer::Toc::ParseMeta(const VirtualFile& file, PackageInfo& package) {
    if (package.meta_offset == 0) {
        return true;
    }
    const auto block = file->ReadBytes(static_cast<std::size_t>(package.meta_size),
                                       static_cast<std::size_t>(package.meta_offset));
    if (block.size() != package.meta_size) {
        return false;
    }
    std::size_t pos = 0;
    while (pos + TlvHeaderSize <= block.size()) {
        TlvHeader header{};
        std::memcpy(&header, block.data() + pos, sizeof(header));
        pos += TlvHeaderSize;
        if (pos + header.size > block.size()) {
            return false;
        }
        const u8* payload = block.data() + pos;
        pos += header.size;
        switch (header.type) {
        case MetaNpdm:
            package.npdm.assign(payload, payload + header.size);
            break;
        case MetaNacp:
            // EglantinePS5: a control record of another size than this core's NACP (a Switch 2
            // title's may be longer) was dropped, and with it the game's names, display version and
            // languages in the library. Any record that holds the display version (0x3060) is kept,
            // cut or padded with zeros to the NACP's size.
            if (header.size >= 0x3070) {
                package.nacp.assign(payload, payload + (std::min<std::size_t>)(header.size, sizeof(RawNACP)));
                package.nacp.resize(sizeof(RawNACP), 0);
            }
            if (header.size != sizeof(RawNACP)) {
                LOG_INFO(Loader, "NUP control record of {} bytes (this core's NACP: {})", header.size, sizeof(RawNACP));
            }
            break;
        case MetaIcon:
            package.icon.assign(payload, payload + header.size);
            break;
        case MetaTitleName:
            package.title_name = std::string(reinterpret_cast<const char*>(payload), header.size);
            break;
        case MetaPublisher:
            package.publisher = std::string(reinterpret_cast<const char*>(payload), header.size);
            break;
        case MetaSourceDump:
            package.source_dump = std::string(reinterpret_cast<const char*>(payload), header.size);
            break;
        case MetaDisplayVersion:
            package.display_version =
                std::string(reinterpret_cast<const char*>(payload), header.size);
            break;
        case MetaLocalizedTitles:
        case MetaLocalizedIcons: {
            const bool is_title = header.type == MetaLocalizedTitles;
            std::size_t record_pos = 0;
            while (record_pos < header.size) {
                const u8 lang_length = payload[record_pos++];
                if (record_pos + lang_length + sizeof(u32) > header.size) {
                    return false;
                }
                const std::string lang(reinterpret_cast<const char*>(payload) + record_pos,
                                       lang_length);
                record_pos += lang_length;
                u32 data_length = 0;
                std::memcpy(&data_length, payload + record_pos, sizeof(data_length));
                record_pos += sizeof(data_length);
                if (record_pos + data_length > header.size) {
                    return false;
                }
                if (is_title) {
                    package.localized_titles.emplace_back(
                        lang, std::string(reinterpret_cast<const char*>(payload) + record_pos,
                                          data_length));
                } else {
                    package.localized_icons.emplace_back(
                        lang, std::vector<u8>(payload + record_pos,
                                              payload + record_pos + data_length));
                }
                record_pos += data_length;
            }
            break;
        }
        default:
            // EglantinePS5: a record type this core does not read (the library looks for a game's
            // control data and icon by these)
            LOG_INFO(Loader, "NUP package {:016X}: metadata record type {:#x} of {} bytes not read: {}",
                     package.title_id, header.type, header.size,
                     Common::HexToString(std::span<const u8>{payload, std::min<std::size_t>(header.size, 64)}));
            break;
        }
    }
    return true;
}

std::optional<std::size_t> NupContainer::FindPackage(PackageKind kind,
                                                     std::optional<u64> title_id) const {
    for (std::size_t i = 0; i < toc->packages.size(); ++i) {
        if (toc->packages[i].kind != kind) {
            continue;
        }
        if (title_id && toc->packages[i].title_id != *title_id) {
            continue;
        }
        return i;
    }
    return std::nullopt;
}

std::optional<std::size_t> NupContainer::FindBasePackage() const {
    return FindPackage(PackageKind::Base);
}

std::optional<std::size_t> NupContainer::FindBestUpdatePackage() const {
    std::optional<std::size_t> best;
    for (std::size_t i = 0; i < toc->packages.size(); ++i) {
        if (toc->packages[i].kind != PackageKind::Update) {
            continue;
        }
        if (!best || toc->packages[i].version > toc->packages[*best].version) {
            best = i;
        }
    }
    return best;
}

void NupContainer::ChooseUpdate(std::optional<u32> version) {
    chosen_update = version;
    update_missing = version.value_or(0) != 0 && !FindUpdatePackage();
    if (update_missing) {
        LOG_ERROR(Loader, "NUP: the update chosen for this start ({}) is not in the file", *version);
    }
}

void NupContainer::UseChosenUpdate() {
    ChooseUpdate(std::nullopt);
    const auto base = FindBasePackage();
    if (!HoldsVersions() || !base) {
        return;
    }
    const auto& all = Settings::values.disabled_addons;
    const auto disabled = all.find(toc->packages[*base].title_id);
    if (disabled == all.end()) {
        return;
    }
    constexpr std::string_view only = "Update!";
    std::optional<u32> version;
    for (const auto& entry : disabled->second) {
        if (entry == "Update") {
            version = 0;
        } else if (entry.starts_with(only)) {
            version = static_cast<u32>(std::strtoul(entry.c_str() + only.size(), nullptr, 10));
        }
    }
    ChooseUpdate(version);
}

std::optional<std::size_t> NupContainer::FindUpdatePackage() const {
    if (!chosen_update) {
        return FindBestUpdatePackage();
    }
    for (std::size_t i = 0; i < toc->packages.size(); ++i) {
        if (*chosen_update != 0 && toc->packages[i].kind == PackageKind::Update &&
            toc->packages[i].version == *chosen_update) {
            return i;
        }
    }
    return std::nullopt;
}

VirtualDir NupContainer::GetMergedRomFSDir(std::optional<std::size_t> update) {
    const auto base = FindBasePackage();
    const auto update_romfs = update ? GetRomFSDir(*update) : VirtualDir{};
    if (toc->joined && update_romfs != nullptr) {
        return update_romfs;
    }
    // A standalone update carries the complete merged tree; a base+update pair
    // overlays the update onto the base (SPEC §4.1.4).
    return MergeShadowDirs(base ? GetRomFSDir(*base) : VirtualDir{}, update_romfs);
}

std::optional<NupContainer::ProgramSelection> NupContainer::SelectProgram() {
    if (status != Loader::ResultStatus::Success || update_missing) {
        return std::nullopt;
    }
    const auto base = FindBasePackage();
    const auto update = FindUpdatePackage();
    auto base_exefs = base ? GetExeFSDir(*base) : nullptr;
    auto update_exefs = update ? GetExeFSDir(*update) : nullptr;
    const auto select_base = [&]() -> std::optional<ProgramSelection> {
        if (!base_exefs || !IsDirectoryExeFS(base_exefs)) {
            return std::nullopt;
        }
        return ProgramSelection{*base, std::move(base_exefs), toc->packages[*base].title_id};
    };
    if (!update_exefs) {
        return select_base();
    }

    const auto update_id = toc->packages[*update].title_id;
    if (!base_exefs && (update_id >> 56) == 0x01) {
        if (auto embedded = GetPackageSubdirectory(*update, "program1/exefs");
            embedded && IsDirectoryExeFS(embedded)) {
            ProgramMetadata metadata;
            const auto expected_id =
                0x0400000000000000ULL |
                (GetBaseTitleIDWithProgramIndex(update_id, 1) & 0x00FFFFFFFFFFFFFFULL);
            if (metadata.Load(embedded->GetFile("main.npdm")) == Loader::ResultStatus::Success &&
                metadata.IsSwitch2() && metadata.GetTitleID() == expected_id) {
                return ProgramSelection{*update, std::move(embedded), expected_id, expected_id};
            }
        }
    }

    if (!IsDirectoryExeFS(update_exefs)) {
        return std::nullopt;
    }

    auto program_id = base_exefs ? toc->packages[*base].title_id : update_id;
    if (base) {
        ProgramMetadata base_metadata;
        ProgramMetadata update_metadata;
        const auto base_npdm = base_exefs ? base_exefs->GetFile("main.npdm") : nullptr;
        const bool have_base_metadata =
            base_npdm && base_metadata.Load(base_npdm) == Loader::ResultStatus::Success;
        const auto base_id =
            have_base_metadata ? base_metadata.GetTitleID() : toc->packages[*base].title_id;
        if (update_metadata.Load(update_exefs->GetFile("main.npdm")) ==
            Loader::ResultStatus::Success) {
            const auto executable_id = update_metadata.GetTitleID();
            if (have_base_metadata && base_metadata.IsSwitch2() && !update_metadata.IsSwitch2() &&
                (executable_id >> 56) == 0x01 && executable_id == GetBaseTitleID(executable_id) &&
                GetSwitch1ApplicationID(base_id) == executable_id + 1) {
                return select_base();
            }
            if (update_metadata.IsSwitch2()) {
                const bool matching_edition =
                    (!have_base_metadata || !base_metadata.IsSwitch2()) &&
                    (base_id >> 56) == 0x01 && base_id == GetBaseTitleID(base_id) &&
                    (executable_id >> 56) == 0x04 &&
                    GetSwitch1ApplicationID(executable_id) == base_id + 1;
                // A base packed without an ExeFS or NPDM has title ID 0 and claims no program.
                const bool base_claims_no_program = !base_exefs && base_id == 0;
                if (!base_claims_no_program && executable_id != base_id && !matching_edition) {
                    return std::nullopt;
                }
                program_id = executable_id;
            }
        }
    }
    return ProgramSelection{*update, std::move(update_exefs), program_id};
}

std::optional<std::size_t> NupContainer::FindUpgradePack(u64 program_id) {
    const u64 own_base = GetBaseTitleID(program_id);
    const u64 switch1_base = GetSwitch1ApplicationID(own_base);
    if (switch1_base == own_base) {
        return std::nullopt;
    }

    const u64 aoc_base = GetAOCBaseTitleID(switch1_base);
    std::optional<std::size_t> pack;
    for (std::size_t i = 0; i < toc->packages.size(); ++i) {
        const auto& package = toc->packages[i];
        if (package.kind != PackageKind::Addon || package.title_id < aoc_base ||
            package.title_id > aoc_base + AOC_TITLE_ID_MASK ||
            (pack && package.version <= toc->packages[*pack].version)) {
            continue;
        }
        const auto romfs = GetRomFSDir(i);
        if (romfs && (romfs->GetFileRelative("System/AoCUpgradeVersion.txt") ||
                      HasSwitch2ResourceTable(romfs))) {
            pack = i;
        }
    }
    return pack;
}

VirtualFile NupContainer::OpenFile(std::size_t file_index) {
    if (file_index >= toc->files.size()) {
        return nullptr;
    }
    return OpenFileAs(file_index, toc->files[file_index].name);
}

VirtualFile NupContainer::OpenFileAs(std::size_t file_index, const std::string& name) {
    const FileNode& node = toc->files[file_index];
    if (node.size == 0) {
        return std::make_shared<VectorVfsFile>(std::vector<u8>{}, name);
    }
    if (node.codec == CodecRaw) {
        return std::make_shared<OffsetVfsFile>(
            file, static_cast<std::size_t>(node.extent_size),
            static_cast<std::size_t>(node.extent_offset), name);
    }
    return std::make_shared<NupVfsFile>(file, node.extent_offset, node.extent_size, node.size,
                                        name, cache, file_index, node.sha256);
}

std::optional<bool> NupContainer::HasZstdMagic(std::size_t file_index) const {
    const FileNode& node = toc->files[file_index];
    if (node.size < ZstdMagic.size()) {
        return false;
    }
    std::array<u8, 4> head{};
    if (node.codec == CodecRaw) {
        if (file->Read(head.data(), head.size(), static_cast<std::size_t>(node.extent_offset)) !=
            head.size()) {
            return std::nullopt;
        }
        return head == ZstdMagic;
    }
    // The first block decodes the first bytes, and a block takes at most 128 KiB plus headers.
    const std::size_t compressed_size =
        static_cast<std::size_t>(std::min<u64>(node.extent_size, 132 * 1024));
    ZstdProbe local_probe;
    ZstdProbe& probe = active_zstd_probe ? *active_zstd_probe : local_probe;
    if (!probe.dctx) {
        probe.dctx.reset(ZSTD_createDCtx());
        if (!probe.dctx) {
            return std::nullopt;
        }
    } else {
        ZSTD_DCtx_reset(probe.dctx.get(), ZSTD_reset_session_only);
    }
    probe.compressed.resize(compressed_size);
    if (file->Read(probe.compressed.data(), compressed_size,
                   static_cast<std::size_t>(node.extent_offset)) != compressed_size) {
        return std::nullopt;
    }
    // Parameters survive a session-only reset
    ZSTD_DCtx_setParameter(probe.dctx.get(), ZSTD_d_windowLogMax, ZSTD_WINDOWLOG_MAX);
    ZSTD_inBuffer input{probe.compressed.data(), compressed_size, 0};
    ZSTD_outBuffer output{head.data(), head.size(), 0};
    while (output.pos < output.size && input.pos < input.size) {
        if (ZSTD_isError(ZSTD_decompressStream(probe.dctx.get(), &output, &input))) {
            return std::nullopt;
        }
    }
    if (output.pos < output.size) {
        return std::nullopt;
    }
    return head == ZstdMagic;
}

std::optional<std::size_t> NupContainer::FindStandIn(std::size_t damaged,
                                                     std::span<const std::size_t> siblings) const {
    // Same directory and same last name token ("Nrm.bntx.zs"), longest common name prefix,
    // then the closest size: a texture of the same kind and, often, the same resolution.
    const std::string& name = toc->files[damaged].name;
    const std::size_t separator = name.rfind('_');
    if (separator == std::string::npos) {
        return std::nullopt;
    }
    const std::string_view suffix = std::string_view{name}.substr(separator + 1);
    std::optional<std::size_t> best;
    std::size_t best_prefix = 0;
    u64 best_gap = 0;
    for (const std::size_t candidate : siblings) {
        const std::string& other = toc->files[candidate].name;
        if (candidate == damaged || other.size() <= suffix.size() || !other.ends_with(suffix) ||
            other[other.size() - suffix.size() - 1] != '_') {
            continue;
        }
        const auto mismatch = std::ranges::mismatch(name, other);
        const auto prefix = static_cast<std::size_t>(mismatch.in1 - name.begin());
        const u64 size = toc->files[candidate].size;
        const u64 gap = size > toc->files[damaged].size ? size - toc->files[damaged].size
                                                        : toc->files[damaged].size - size;
        if (best && (prefix < best_prefix || (prefix == best_prefix && gap >= best_gap))) {
            continue;
        }
        if (HasZstdMagic(candidate) != true) {
            continue;
        }
        best = candidate;
        best_prefix = prefix;
        best_gap = gap;
    }
    return best;
}

void NupContainer::BuildDirTree(u32 dir_index, VectorVfsDirectory& out, bool serve_stand_ins) {
    const DirNode& node = toc->dirs[dir_index];
    const u64 end = static_cast<u64>(node.first_child) + node.child_count;
    std::vector<std::size_t> dir_files;
    std::vector<std::size_t> damaged;
    for (u64 slot = node.first_child; slot < end; ++slot) {
        const u32 child = toc->children[slot];
        if (child >= toc->dirs.size()) {
            const std::size_t index = child - static_cast<u32>(toc->dirs.size());
            dir_files.push_back(index);
            // A game .zs is already compressed, so the NUP only recompresses one that shrinks,
            // which a zeroed range does: only those members need their header checked.
            const FileNode& member = toc->files[index];
            bool is_damaged = false;
            if (serve_stand_ins && member.codec == CodecZstd && member.name.ends_with(".zs")) {
                const TreeBuild* const build = active_tree_build;
                if (build != nullptr && build->known_damaged != nullptr) {
                    is_damaged = std::binary_search(build->known_damaged->begin(),
                                                    build->known_damaged->end(), index);
                } else {
                    is_damaged = HasZstdMagic(index) == false;
                    if (is_damaged && build != nullptr && build->found_damaged != nullptr) {
                        std::scoped_lock lock{*build->found_mutex};
                        build->found_damaged->push_back(index);
                    }
                }
            }
            if (is_damaged) {
                damaged.push_back(index);
            } else {
                out.AddFile(OpenFile(index));
            }
        } else {
            if (const TreeBuild* const build = active_tree_build; build != nullptr && build->prebuilt != nullptr) {
                if (const auto found = build->prebuilt->find(child); found != build->prebuilt->end()) {
                    out.AddDirectory(found->second);
                    continue;
                }
            }
            auto sub = std::make_shared<VectorVfsDirectory>(std::vector<VirtualFile>{},
                                                            std::vector<VirtualDir>{},
                                                            toc->dirs[child].name);
            BuildDirTree(child, *sub, serve_stand_ins);
            out.AddDirectory(sub);
        }
    }
    for (const std::size_t index : damaged) {
        const std::optional<std::size_t> stand_in = FindStandIn(index, dir_files);
        if (!stand_in) {
            LOG_WARNING(Loader,
                        "NUP: {} has no zstd header, so this dump is damaged and the game cannot "
                        "load the file. Dump the game again.",
                        toc->files[index].name);
            out.AddFile(OpenFile(index));
            continue;
        }
        LOG_WARNING(Loader,
                    "NUP: {} has no zstd header, so this dump is damaged. Serving {} in its place, "
                    "a different texture; dump the game again to get the original.",
                    toc->files[index].name, toc->files[*stand_in].name);
        out.AddFile(OpenFileAs(*stand_in, toc->files[index].name));
    }
}

VirtualDir NupContainer::BuildPackageDir(u32 dir_index, bool serve_stand_ins) {
    auto out = std::make_shared<VectorVfsDirectory>(std::vector<VirtualFile>{},
                                                    std::vector<VirtualDir>{}, toc->dirs[dir_index].name);
    ZstdProbe probe;
    ZstdProbe* const outer = std::exchange(active_zstd_probe, &probe);
    SCOPE_EXIT {
        active_zstd_probe = outer;
    };
    if (!serve_stand_ins) {
        BuildDirTree(dir_index, *out, serve_stand_ins);
        return out;
    }
    const auto start = std::chrono::steady_clock::now();
    // EglantinePS5 (boot time): the game's RomFS tree (a racing game: 205,665 files, thousands of .zs members whose zstd
    // header is probed with a read of up to 132 KiB each) took 0.68 s at every launch, before the game could
    // start. Its subtrees are now built on EDEN_NUP_TREE_THREADS threads (the file is read with pread:
    // EDEN_VFS_PREAD), and the probes' results are kept beside the spill files under the TOC's hash, so a
    // later launch of the same file probes nothing (EDEN_NUP_PROBE_CACHE).
    const auto probe_path = cache->spill_dir / (Hex(toc->toc_hash) + ".probes");
    std::optional<std::vector<std::size_t>> known;
    if (ProbeCacheOn()) {
        known = LoadProbeCache(probe_path, toc->files.size());
    }
    std::mutex found_mutex;
    std::vector<std::size_t> found;
    // The directories built whole by the workers: the root's descendants, as deep as needed for enough of them.
    const auto child_dirs = [this](u32 dir) {
        std::vector<u32> out_dirs;
        const DirNode& node = toc->dirs[dir];
        for (u64 slot = node.first_child; slot < u64{node.first_child} + node.child_count; ++slot) {
            if (toc->children[slot] < toc->dirs.size()) {
                out_dirs.push_back(toc->children[slot]);
            }
        }
        return out_dirs;
    };
    const unsigned threads = TreeThreads();
    std::vector<u32> jobs = child_dirs(dir_index);
    for (int depth = 0; threads > 1 && depth < 3 && !jobs.empty() && jobs.size() < 8u * threads; ++depth) {
        std::vector<u32> next;
        bool deeper = false;
        for (const u32 dir : jobs) {
            auto below = child_dirs(dir);
            deeper = deeper || !below.empty();
            if (below.empty()) {
                next.push_back(dir);
            } else {
                next.insert(next.end(), below.begin(), below.end());
            }
        }
        if (!deeper) {
            break;
        }
        jobs = std::move(next);
    }
    // (EglantinePS5, boot time) The files below each directory, counted once (the tree is acyclic: ValidateDirTree).
    // An adventure game's directory trees (372,587 files) took 2.5 s with 6 threads, a racing game's (205,665)
    // 0.4-1 s. The subtrees above are picked by depth alone, so one holding much of the files keeps one thread busy
    // while the others wait. With EDEN_NUP_TREE_BALANCE the heaviest is replaced by its subdirectories while it holds more than
    // half a thread's share and they hold most of it (its own files are built after, on this thread), and the
    // heaviest subtrees are started first. The log line below says how the files were spread.
    constexpr u64 NotCounted = ~u64{0};
    std::vector<u64> counted(toc->dirs.size(), NotCounted);
    const std::function<u64(u32)> files_below = [&](u32 dir) -> u64 {
        if (counted[dir] == NotCounted) {
            u64 count = 0;
            const DirNode& node = toc->dirs[dir];
            for (u64 slot = node.first_child; slot < u64{node.first_child} + node.child_count; ++slot) {
                const u32 child = toc->children[slot];
                count += child < toc->dirs.size() ? files_below(child) : 1;
            }
            counted[dir] = count;
        }
        return counted[dir];
    };
    const auto weight = [&files_below](u32 dir) { return files_below(dir); };
    const u64 total_files = files_below(dir_index);
    if (threads > 1 && TreeBalanceOn() && !jobs.empty()) {
        const u64 most = (std::max<u64>)(total_files / (2 * threads), 1);
        for (int split = 0; split < 1024; ++split) {
            const auto heaviest = std::ranges::max_element(jobs, {}, weight);
            const u64 heaviest_files = files_below(*heaviest);
            const std::vector<u32> below = child_dirs(*heaviest);
            u64 in_subdirs = 0;
            for (const u32 dir : below) {
                in_subdirs += files_below(dir);
            }
            if (heaviest_files <= most || below.empty() || in_subdirs * 2 < heaviest_files) {
                break;
            }
            jobs.erase(heaviest);
            jobs.insert(jobs.end(), below.begin(), below.end());
        }
        std::ranges::stable_sort(jobs, std::ranges::greater{}, weight);
    }
    u64 largest_job = 0;
    u64 in_jobs = 0;
    for (const u32 dir : jobs) {
        largest_job = (std::max)(largest_job, files_below(dir));
        in_jobs += files_below(dir);
    }
    std::unordered_map<u32, VirtualDir> prebuilt;
    if (threads > 1 && jobs.size() > 1) {
        std::vector<VirtualDir> built(jobs.size());
        std::atomic<std::size_t> next_job{0};
        const auto work = [&] {
            ZstdProbe worker_probe;
            active_zstd_probe = &worker_probe;
            TreeBuild worker_build{nullptr, known ? &*known : nullptr, &found_mutex, &found};
            active_tree_build = &worker_build;
            for (std::size_t job; (job = next_job.fetch_add(1)) < jobs.size();) {
                auto sub = std::make_shared<VectorVfsDirectory>(std::vector<VirtualFile>{},
                                                                std::vector<VirtualDir>{}, toc->dirs[jobs[job]].name);
                BuildDirTree(jobs[job], *sub, serve_stand_ins);
                built[job] = std::move(sub);
            }
            active_tree_build = nullptr;
            active_zstd_probe = nullptr;
        };
        std::vector<std::thread> pool;
        for (unsigned i = 1; i < threads && i < jobs.size(); ++i) {
            pool.emplace_back(work);
        }
        work();
        for (auto& thread : pool) {
            thread.join();
        }
        // (the calling thread's probe again: work() cleared it)
        active_zstd_probe = &probe;
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            prebuilt.emplace(jobs[i], std::move(built[i]));
        }
    }
    TreeBuild build{prebuilt.empty() ? nullptr : &prebuilt, known ? &*known : nullptr, &found_mutex, &found};
    TreeBuild* const outer_build = std::exchange(active_tree_build, &build);
    BuildDirTree(dir_index, *out, serve_stand_ins);
    active_tree_build = outer_build;
    if (ProbeCacheOn() && !known) {
        SaveProbeCache(probe_path, std::move(found));
    }
    // (with the files of the largest subtree and those built on the calling thread after the others, if it ran
    // any: all of them with one thread)
    LOG_INFO(Loader,
             "Boot timing: NUP RomFS tree on {} threads ({} subtrees, largest {} of {} files, {} built after) in "
             "{:.0f} ms, .zs probes {}",
             threads, jobs.size(), largest_job, total_files,
             prebuilt.empty() ? total_files : total_files - (std::min)(in_jobs, total_files),
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
             known ? fmt::format("from {} ({} damaged)", probe_path.filename().string(), known->size())
                   : std::string{"made and kept"});
    return out;
}

VirtualDir NupContainer::GetExeFSDir(std::size_t package_index) {
    if (package_index >= toc->packages.size() || toc->packages[package_index].exefs_dir == NoDir) {
        return nullptr;
    }
    if (exefs_dir_cache.size() <= package_index) {
        exefs_dir_cache.resize(toc->packages.size());
    }
    if (exefs_dir_cache[package_index] == nullptr) {
        auto dir = BuildPackageDir(toc->packages[package_index].exefs_dir, false);
        if (dir->GetFiles().empty() && dir->GetSubdirectories().empty()) {
            return nullptr;
        }
        exefs_dir_cache[package_index] = std::move(dir);
    }
    return exefs_dir_cache[package_index];
}

VirtualDir NupContainer::GetRomFSDir(std::size_t package_index) {
    if (package_index >= toc->packages.size() || toc->packages[package_index].romfs_dir == NoDir) {
        return nullptr;
    }
    if (romfs_dir_cache.size() <= package_index) {
        romfs_dir_cache.resize(toc->packages.size());
    }
    if (romfs_dir_cache[package_index] == nullptr) {
        // Only the game sees stand-ins; extraction and other package readers get stored bytes.
        // (EglantinePS5: a joined file was compared with its originals byte for byte, so nothing stands in there.)
        romfs_dir_cache[package_index] = BuildPackageDir(toc->packages[package_index].romfs_dir, !toc->joined);
    }
    return romfs_dir_cache[package_index];
}

VirtualDir NupContainer::GetPackageDir(std::size_t package_index) {
    if (package_index >= toc->packages.size()) {
        return nullptr;
    }
    return BuildPackageDir(toc->packages[package_index].root_dir, false);
}

VirtualDir NupContainer::GetPackageSubdirectory(std::size_t package_index, std::string_view path) {
    if (status != Loader::ResultStatus::Success || package_index >= toc->packages.size()) {
        return nullptr;
    }
    u32 index = toc->packages[package_index].root_dir;
    while (!path.empty()) {
        const auto separator = path.find('/');
        const auto name = path.substr(0, separator);
        const auto& directory = toc->dirs[index];
        const auto child_dirs =
            std::span{toc->children}.subspan(directory.first_child, directory.child_count);
        const auto child = std::ranges::find_if(child_dirs, [this, name](u32 entry) {
            return entry < toc->dirs.size() && toc->dirs[entry].name == name;
        });
        if (child == child_dirs.end()) {
            return nullptr;
        }
        index = *child;
        if (separator == std::string_view::npos) {
            return BuildPackageDir(index, false);
        }
        path.remove_prefix(separator + 1);
    }
    return nullptr;
}

VirtualDir NupContainer::MergeShadowDirs(const VirtualDir& base, const VirtualDir& overlay) {
    if (base == nullptr) {
        return overlay;
    }
    if (overlay == nullptr) {
        return base;
    }

    std::map<std::string, VirtualFile, std::less<>> file_map;
    for (const auto& entry : base->GetFiles()) {
        file_map.insert_or_assign(entry->GetName(), entry);
    }
    for (const auto& entry : overlay->GetFiles()) {
        file_map.insert_or_assign(entry->GetName(), entry);
    }

    std::map<std::string, VirtualDir, std::less<>> dir_map;
    for (const auto& entry : base->GetSubdirectories()) {
        dir_map.insert_or_assign(entry->GetName(), entry);
    }
    for (const auto& entry : overlay->GetSubdirectories()) {
        const auto it = dir_map.find(entry->GetName());
        if (it != dir_map.end()) {
            dir_map.insert_or_assign(entry->GetName(), MergeShadowDirs(it->second, entry));
        } else {
            dir_map.insert_or_assign(entry->GetName(), entry);
        }
    }

    std::vector<VirtualFile> merged_files;
    merged_files.reserve(file_map.size());
    for (const auto& [_, entry] : file_map) {
        merged_files.push_back(entry);
    }
    std::vector<VirtualDir> merged_dirs;
    merged_dirs.reserve(dir_map.size());
    for (const auto& [_, entry] : dir_map) {
        merged_dirs.push_back(entry);
    }
    return std::make_shared<VectorVfsDirectory>(std::move(merged_files), std::move(merged_dirs),
                                                base->GetName());
}

std::vector<u8> NupContainer::ReadExtentRaw(const FileNode& node) const {
    return file->ReadBytes(static_cast<std::size_t>(node.extent_size),
                           static_cast<std::size_t>(node.extent_offset));
}

Loader::ResultStatus NupContainer::VerifyIntegrity(
    std::function<bool(std::size_t, std::size_t)> progress_callback) const {
    const std::size_t total = toc->files.size();
    for (std::size_t i = 0; i < total; ++i) {
        const FileNode& node = toc->files[i];
        std::vector<u8> content;
        if (node.size == 0) {
            content = ReadExtentRaw(node);
        } else if (node.codec == CodecRaw) {
            content = ReadExtentRaw(node);
        } else {
            // Decoded from the container itself (no hash: a kept copy is not what is checked).
            NupVfsFile view(file, node.extent_offset, node.extent_size, node.size, node.name,
                            cache, i, {});
            content = view.ReadAllBytes();
        }
        if (content.size() != node.size) {
            LOG_ERROR(Loader, "NUP integrity check failed for {}: short read", node.name);
            return Loader::ResultStatus::ErrorIntegrityVerificationFailed;
        }
        std::array<u8, 0x20> hash{};
        if (!Sha256(content.data(), content.size(), hash) || hash != node.sha256) {
            LOG_ERROR(Loader, "NUP integrity check failed for {}: SHA-256 mismatch", node.name);
            return Loader::ResultStatus::ErrorIntegrityVerificationFailed;
        }
        if (progress_callback && !progress_callback(i + 1, total)) {
            return Loader::ResultStatus::ErrorIntegrityVerificationFailed;
        }
    }
    return Loader::ResultStatus::Success;
}

} // namespace FileSys
