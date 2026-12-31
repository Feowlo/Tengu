// SPDX-License-Identifier: GPL-3.0-or-later
// See game_file_read.h.
#include "game_file_read.h"

#include <cstdio>
#include <memory>
#include <mutex>

#include "common/fs/path_util.h"
#include "content_facts.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/loader/loader.h"

namespace Eden {
namespace {

std::optional<std::vector<unsigned char>> Take(const FileSys::VirtualDir& game, const std::string& path, std::size_t most) {
    const auto file = game ? game->GetFileRelative(path) : FileSys::VirtualFile{};
    if (!file || file->GetSize() == 0 || file->GetSize() > most) return std::nullopt;
    std::vector<unsigned char> bytes(file->GetSize());
    return file->Read(bytes.data(), bytes.size(), 0) == bytes.size() ? std::optional(std::move(bytes)) : std::nullopt;
}

} // namespace

std::optional<std::vector<unsigned char>> ReadGameFile(const std::vector<std::string>& files, std::uint64_t title_id, const std::string& keys,
                                                       const std::string& path, std::size_t most, const std::function<bool()>& stop) {
    const std::uint64_t game = FileSys::GetBaseTitleID(title_id);
    try {
        FileSys::RealVfsFilesystem vfs;
        FileSys::VirtualFile base, update;
        std::uint32_t newest = 0;
        for (const std::string& name : files) {
            if (stop()) return std::nullopt;
            const std::lock_guard opening(Compat::Opening());
            Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys);
            const auto file = vfs.OpenFile(name, FileSys::OpenMode::Read);
            const auto kind = Compat::PackageKind(file);
            if (file && kind == Package::Kind::nup && !base) { // (it holds its updates)
                FileSys::NupContainer container(file);
                if (container.GetStatus() != Loader::ResultStatus::Success || !container.FindBasePackage()) return std::nullopt;
                return Take(container.GetMergedRomFSDir(container.FindUpdatePackage()), path, most);
            }
            if (!file || (kind != Package::Kind::nsp && kind != Package::Kind::xci)) continue;
            FileSys::ManualContentProvider provider;
            FileSys::ManualContentProvider::ScanObserver observer;
            observer.entry = [&](FileSys::TitleType type, FileSys::ContentRecordType record, std::uint64_t id, std::uint32_t version,
                                 const std::string&, const FileSys::VirtualFile& entry) {
                if (FileSys::GetBaseTitleID(id) != game || !entry || record != FileSys::ContentRecordType::Program) return;
                if (type == FileSys::TitleType::Application && !base) base = entry;
                if (type == FileSys::TitleType::Update && (!update || version > newest)) update = entry, newest = version;
            };
            (void)provider.AddEntriesFromContainer(file, false, std::nullopt, &observer);
        }
        if (!base || stop()) return std::nullopt;
        const std::lock_guard opening(Compat::Opening());
        const auto own = std::make_shared<FileSys::NCA>(base, nullptr);
        if (own->GetStatus() != Loader::ResultStatus::Success) return std::nullopt;
        std::shared_ptr<FileSys::NCA> newer;
        if (update) {
            newer = std::make_shared<FileSys::NCA>(update, own.get());
            // (Without what the update says nothing is said at all.)
            if (newer->GetStatus() != Loader::ResultStatus::Success) return std::nullopt;
        }
        if (stop()) return std::nullopt;
        const auto data = (newer ? newer : own)->GetRomFS();
        return data ? Take(FileSys::ExtractRomFS(data), path, most) : std::nullopt;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] game file: %s\n", error.what());
        return std::nullopt;
    }
}

} // namespace Eden
