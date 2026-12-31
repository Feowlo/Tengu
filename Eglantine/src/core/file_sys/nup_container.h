// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "core/file_sys/vfs/vfs_types.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"

namespace FileSys {

struct NupDecompressCache;

/**
 * NUP (NX Package) container: stores loose ExeFS/RomFS trees for a base program,
 * its updates and add-on content in one file. Layout:
 *
 *   Superblock (0x80 bytes, magic "NUP\x01")
 *   Table of Contents (packages, dir/file nodes, children array, string pool)
 *   Blob region (per-file extents, raw or zstd codec, 16-byte aligned)
 *
 * Per-package meta TLVs carry NPDM and NACP bytes, title names (default + localized),
 * icons and a display version. All integers little-endian.
 */
class NupContainer {
public:
    static constexpr std::array<u8, 4> HeaderMagic{'N', 'U', 'P', 0x01};
    /// Memory budget for decoded zstd members.
    static constexpr std::size_t DefaultCacheCap = 512 * 1024 * 1024;

    enum class PackageKind : u8 {
        Base = 0,
        Update = 1,
        Addon = 2,
    };


    struct PackageInfo {
        u64 title_id{};
        u32 version{};
        PackageKind kind{};
        bool standalone_update{};
        u32 root_dir{};
        u32 exefs_dir{};
        u32 romfs_dir{};
        u64 meta_offset{};
        u32 meta_size{};

        std::vector<u8> npdm;
        std::vector<u8> nacp;
        std::string title_name;
        std::string publisher;
        std::string source_dump;
        std::vector<std::pair<std::string, std::string>> localized_titles;
        std::vector<u8> icon;
        std::vector<std::pair<std::string, std::vector<u8>>> localized_icons;
        std::string display_version;
    };

    struct ProgramSelection {
        std::size_t package_index;
        VirtualDir exefs;
        u64 program_id;
        std::optional<u64> embedded_program_id;
    };

    /// Quick magic check without a full parse.
    static bool IsNupFile(const VirtualFile& file);

    /// Deletes spill files in `dir` whose owning process ended (and old-format ones over an
    /// hour old). Runs once per process for the default spill directory.
    static void RemoveLeftoverSpills(const std::filesystem::path& dir);
    /// The process ID spill file names start with.
    static u64 CurrentProcessIdForSpills();
    /// (EglantinePS5) Removes kept copies (`<sha256>.bin`) in `dir`, least recently used first, until they take at
    /// most `cap_bytes` (0: no bound); never one this process read or wrote. Runs by itself when the first container
    /// starts and after a member is kept, with EDEN_NUP_KEEP_MIB.
    static void TrimKeptCopiesIn(const std::filesystem::path& dir, u64 cap_bytes);

    /// Recursively merges overlay into a copy of base; overlay paths win.
    static VirtualDir MergeShadowDirs(const VirtualDir& base, const VirtualDir& overlay);

    /// Zstd members larger than half of `memory_cache_cap` are decompressed to a temporary file
    /// in `spill_dir` (the cache directory by default) instead of being held in memory.
    explicit NupContainer(VirtualFile file_, std::size_t memory_cache_cap = DefaultCacheCap,
                          std::filesystem::path spill_dir_ = {});
    ~NupContainer();

    Loader::ResultStatus GetStatus() const {
        return status;
    }

    const std::vector<PackageInfo>& GetPackages() const {
        return toc->packages;
    }

    std::optional<std::size_t> FindPackage(PackageKind kind,
                                           std::optional<u64> title_id = std::nullopt) const;
    std::optional<std::size_t> FindBasePackage() const;
    /// Highest version among Update packages, if any.
    std::optional<std::size_t> FindBestUpdatePackage() const;

    /// (EglantinePS5) Several updates in one file, one of which a start uses (headless/game_versions.h).
    /// JoinedMark, in the superblock's reserved bytes: made from separate files by headless/nup_join.h. Each update of
    /// such a file holds its whole RomFS tree (what it has of the base's names the base's data), so what an update
    /// removed is gone with it.
    static constexpr std::array<u8, 8> JoinedMark{'j', 'o', 'i', 'n', 'e', 'd', '1', 0};
    bool IsJoined() const {
        return toc->joined;
    }
    /// A joined file's compressed members larger than this are independent zstd frames of this size with a seek table
    /// (zstd's seekable format): a read decodes the frames it touches, whatever the member's size, and nothing
    /// decoded goes to disk.
    static constexpr u64 JoinedFrame = 256 * 1024;
    /// Whether its updates are listed and chosen one by one: a joined file, or one with several updates that are all
    /// whole. Any other file is played with the newest update it holds, as ever.
    bool HoldsVersions() const {
        return toc->holds_versions;
    }
    /// Takes the update this start is to use from the game's disabled add-ons ("Update!<version>": that one,
    /// "Update": none; neither: the newest). Only for a file that HoldsVersions.
    void UseChosenUpdate();
    /// The same, said outright: a version, 0: none, nothing: the newest.
    void ChooseUpdate(std::optional<u32> version);
    /// The update in use: the newest, or what UseChosenUpdate took. Nothing without one (UpdateMissing: the chosen one
    /// is not in the file, which is then not to be started).
    std::optional<std::size_t> FindUpdatePackage() const;
    bool UpdateMissing() const {
        return update_missing;
    }
    /// The base's RomFS with an update over it (nothing: without one), as the game sees it.
    VirtualDir GetMergedRomFSDir(std::optional<std::size_t> update);
    std::optional<ProgramSelection> SelectProgram();
    /// Highest version of the selected Switch 2 program's marked upgrade pack, if any.
    std::optional<std::size_t> FindUpgradePack(u64 program_id);

    /// Opens a member file by node index; raw extents are zero-copy views into
    /// the container, zstd extents are decompressed only as far as reads reach,
    /// cached in memory or, when large, in a temporary file.
    VirtualFile OpenFile(std::size_t file_index);

    VirtualDir GetExeFSDir(std::size_t package_index);
    VirtualDir GetRomFSDir(std::size_t package_index);
    VirtualDir GetPackageDir(std::size_t package_index);
    VirtualDir GetPackageSubdirectory(std::size_t package_index, std::string_view path);

    /// Stream-hashes every member file against its stored SHA-256.
    Loader::ResultStatus VerifyIntegrity(
        std::function<bool(std::size_t, std::size_t)> progress_callback) const;

    std::size_t GetFileCount() const {
        return toc->files.size();
    }

    bool IsZstdMember(std::size_t file_index) const {
        return file_index < toc->files.size() && toc->files[file_index].size != 0 &&
               toc->files[file_index].codec != 0;
    }

private:
    struct DirNode {
        std::string name;
        u32 first_child{};
        u32 child_count{};
    };

    struct FileNode {
        std::string name;
        u64 size{};
        std::array<u8, 0x20> sha256{};
        u64 extent_offset{};
        u64 extent_size{};
        u8 codec{};
    };

    /// (EglantinePS5, boot time) The parsed table of contents and package metadata. Never changed once parsed, so
    /// the containers of one file on disk share it (EDEN_NUP_TOC_SHARE): a launch opens the game's file 5-6 times.
    struct Toc {
        u64 toc_offset{};
        u64 toc_size{};
        std::array<u8, 0x20> toc_hash{};  ///< (EglantinePS5) names the RomFS probe cache (BuildPackageDir)
        u64 blob_offset{};
        u64 file_size{};
        bool joined{};         ///< (EglantinePS5) JoinedMark
        bool holds_versions{}; ///< (EglantinePS5) HoldsVersions

        std::vector<DirNode> dirs;
        std::vector<FileNode> files;
        std::vector<u32> children;
        std::vector<PackageInfo> packages;

        bool Parse(const VirtualFile& file, Loader::ResultStatus& status);
        bool ParseMeta(const VirtualFile& file, PackageInfo& package);
        bool ValidateDirTree() const;
        /// (EglantinePS5) Whether a file of the base's RomFS has the very data of the newest update's file of its name:
        /// headless/nup_slim.h took the old one out, and neither the base nor an older update is whole any more.
        bool BaseReplaced() const;
    };
    struct TocShare;

    /// The parsed table of contents of `file`, shared with the other containers of the same file when one has it;
    /// `reused` tells which.
    static std::shared_ptr<const Toc> ReadToc(const VirtualFile& file, Loader::ResultStatus& status, bool& reused);

    /// With serve_stand_ins, a .zs member with no zstd header is served from a sound sibling.
    void BuildDirTree(u32 dir_index, VectorVfsDirectory& out, bool serve_stand_ins);
    VirtualFile OpenFileAs(std::size_t file_index, const std::string& name);
    /// Whether a member starts with the zstd frame magic; nothing when it cannot be read.
    std::optional<bool> HasZstdMagic(std::size_t file_index) const;
    /// A sound sibling to serve in place of a damaged .zs member, if any.
    std::optional<std::size_t> FindStandIn(std::size_t damaged,
                                           std::span<const std::size_t> siblings) const;
    VirtualDir BuildPackageDir(u32 dir_index, bool serve_stand_ins);
    std::vector<u8> ReadExtentRaw(const FileNode& node) const;

    VirtualFile file;
    Loader::ResultStatus status{Loader::ResultStatus::ErrorNullFile};

    /// Never null; read only (other containers of the same file may hold it).
    std::shared_ptr<const Toc> toc;

    /// (EglantinePS5, UseChosenUpdate) The version to use, 0: none; nothing: the newest.
    std::optional<u32> chosen_update;
    bool update_missing{};

    std::vector<VirtualDir> exefs_dir_cache;
    std::vector<VirtualDir> romfs_dir_cache;

    std::shared_ptr<NupDecompressCache> cache;
};

} // namespace FileSys
