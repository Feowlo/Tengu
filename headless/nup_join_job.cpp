// SPDX-License-Identifier: GPL-3.0-or-later
// See nup_join_job.h.
#include "nup_join_job.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <mutex>
#include <optional>
#include <tuple>

#define EDEN_JOIN_OPENSSL
#include "content_facts.h"
#include "nup_join_reader.h"

#include "common/fs/path_util.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/decrypted_nca.h"
#include "core/file_sys/fssystem/fssystem_crypto_configuration.h"
#include "core/file_sys/fssystem/fssystem_compression_configuration.h"
#include "core/file_sys/fssystem/fssystem_nca_file_system_driver.h"
#include "core/file_sys/partition_filesystem.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/loader/loader.h"

namespace Eden::NupJoin {
namespace {

using FileSys::VirtualDir;
using FileSys::VirtualFile;

struct Program {
    std::uint32_t version = 0;
    std::string label;
    VirtualFile file, control;
};
struct Control {
    std::vector<std::uint8_t> nacp, icon;
    std::string version, title, publisher;
};
Control ReadControl(const VirtualFile& file) {
    Control control;
    if (!file) return control;
    const FileSys::NCA nca(file);
    if (nca.GetStatus() != Loader::ResultStatus::Success || !nca.GetRomFS()) return control;
    const VirtualDir dir = FileSys::ExtractRomFS(nca.GetRomFS());
    if (!dir) return control;
    if (const VirtualFile nacp = dir->GetFile("control.nacp")) {
        const FileSys::NACP read(nacp);
        control.nacp = nacp->ReadAllBytes();
        control.version = read.GetVersionString();
        control.title = read.GetApplicationName();
        control.publisher = read.GetDeveloperName();
    }
    for (const char* language : FileSys::LANGUAGE_NAMES)
        if (const VirtualFile icon = dir->GetFile(std::string{"icon_"} + language + ".dat")) {
            control.icon = icon->ReadAllBytes();
            break;
        }
    return control;
}

// The originals, open.
struct Open {
    Sources sources;
    Game game;
    VirtualFile whole; // the base game's program file, decrypted; none: it cannot be put together again

    std::shared_ptr<FileSys::RealVfsFilesystem> vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    std::vector<std::shared_ptr<FileSys::NCA>> programs;
    std::vector<VirtualFile> files; // of game.items
    std::string layout;
    std::vector<NupBase::Piece> pieces;
    std::vector<Control> controls;

    bool Find(const std::vector<std::string>& paths, std::uint64_t title, const std::string& keys, const std::function<bool()>& stop) {
        std::optional<Program> base;
        std::vector<Program> updates;
        for (const std::string& path : paths) {
            if (stop && stop()) return sources.why = Why::stopped, false;
            struct stat info {};
            const std::lock_guard opening(Compat::Opening());
            Common::FS::SetEdenPath(Common::FS::EdenPath::KeysDir, keys);
            const VirtualFile file = vfs->OpenFile(path, FileSys::OpenMode::Read);
            const auto kind = Compat::PackageKind(file);
            if (!file || ::stat(path.c_str(), &info) != 0 || (kind != Package::Kind::nsp && kind != Package::Kind::xci)) {
                if (&path == &paths.front()) return false;
                continue;
            }
            std::optional<Program> own_base, own_update;
            bool locked = false, more = false;
            VirtualFile base_control, update_control;
            FileSys::ManualContentProvider provider;
            FileSys::ManualContentProvider::ScanObserver observer;
            observer.locked = [&](const FileSys::LockedContent&) { locked = true; };
            observer.entry = [&](FileSys::TitleType type, FileSys::ContentRecordType record, std::uint64_t id, std::uint32_t version,
                                 const std::string& label, const VirtualFile& entry) {
                using Record = FileSys::ContentRecordType;
                const bool update = type == FileSys::TitleType::Update;
                if (!entry || (record != Record::Program && record != Record::Control && record != Record::Data)) return;
                if ((!update && type != FileSys::TitleType::Application) || id != (update ? FileSys::GetUpdateTitleID(title) : title)) {
                    more = true;
                    return;
                }
                if (record == Record::Control) (update ? update_control : base_control) = entry;
                if (record != Record::Program) return;
                std::optional<Program>& own = update ? own_update : own_base;
                more = more || own.has_value();
                own = Program{version, label, entry, {}};
            };
            (void)provider.AddEntriesFromContainer(file, false, std::nullopt, &observer);
            if (&path != &paths.front() && !own_update && !locked) continue; // (add-ons, or another game's: they stay as they are)
            if (locked || (&path == &paths.front() && !own_base)) return false;
            if (more || (&path != &paths.front() && own_base)) return sources.why = Why::more, false;
            if (own_base) {
                own_base->control = base_control;
                if (const VirtualFile meta = provider.GetEntryRaw(title, FileSys::ContentRecordType::Meta))
                    (void)Compat::ReadMeta(meta, &own_base->version, nullptr);
                base = std::move(own_base);
            }
            if (own_update) {
                own_update->control = update_control;
                const std::uint32_t version = own_update->version;
                if (version == 0) return false; // (nothing would tell it from another)
                if (std::any_of(updates.begin(), updates.end(), [&](const Program& known) { return known.version == version; })) {
                    if (!own_base && &path != &paths.front()) continue; // (the same update twice: the other file stays)
                } else {
                    updates.push_back(std::move(*own_update));
                }
            }
            sources.files.push_back({path, static_cast<std::uint64_t>(info.st_size), static_cast<long long>(info.st_mtime)});
            sources.apart += static_cast<std::uint64_t>(info.st_size);
        }
        if (!base) return false;
        if (updates.empty()) return sources.why = Why::alone, false;
        std::sort(updates.begin(), updates.end(), [](const Program& a, const Program& b) { return a.version < b.version; });
        const std::lock_guard opening(Compat::Opening());
        if (!Add(0, title, *base)) return false;
        KeepLayout(base->file);
        for (const Program& update : updates) {
            if (stop && stop()) return sources.why = Why::stopped, false;
            if (!Add(1, title, update)) return false;
            sources.updates.insert(sources.updates.begin(), update.version);
        }
        game.read = [this](std::uint32_t item, void* to, std::size_t size, std::uint64_t offset) { return Read(item, static_cast<u8*>(to), size, offset); };
        sources.why = Why::none;
        sources.bytes = game.Bytes();
        sources.most = SizeBound(game);
        sources.later = whole != nullptr;
        return true;
    }

private:
    std::uint32_t AddItem(const std::string& name, std::uint64_t size, VirtualFile file) {
        game.items.push_back({name, size});
        files.push_back(std::move(file));
        return static_cast<std::uint32_t>(files.size() - 1);
    }
    Tree Files(const VirtualDir& dir) {
        Tree tree;
        if (!dir) return tree;
        tree.name = dir->GetName();
        for (const VirtualDir& folder : dir->GetSubdirectories()) tree.folders.push_back(Files(folder));
        for (const VirtualFile& file : dir->GetFiles()) tree.files.push_back(AddItem(file->GetName(), file->GetSize(), file));
        return tree;
    }
    bool Add(std::uint8_t kind, std::uint64_t title, const Program& program) {
        auto nca = std::make_shared<FileSys::NCA>(program.file, kind == 1 ? programs.front().get() : nullptr);
        if (nca->GetStatus() != Loader::ResultStatus::Success || !nca->GetExeFS() || !nca->GetExeFS()->GetFile("main")) {
            std::fprintf(stderr, "[Tengu] one file: %s %u cannot be read (%d)\n", kind == 1 ? "update" : "game", program.version,
                         static_cast<int>(nca->GetStatus()));
            return false;
        }
        Part part;
        part.kind = kind;
        part.title = title;
        part.version = program.version;
        part.exefs = Files(nca->GetExeFS());
        if (const VirtualFile romfs = nca->GetRomFS()) {
            const VirtualDir dir = FileSys::ExtractRomFS(romfs);
            if (!dir) return false;
            part.romfs = Files(dir);
        } else if (kind == 1) {
            part.romfs = game.parts.front().romfs; // (it changes the code only)
        }
        Control control = ReadControl(program.control);
        if (control.version.empty()) control.version = program.label;
        // (In the order of their numbers, as nup_writer.cpp has them.)
        if (const VirtualFile npdm = nca->GetExeFS()->GetFile("main.npdm")) {
            const std::vector<u8> bytes = npdm->ReadAllBytes();
            AddMeta(part.meta, 1, bytes.data(), bytes.size());
        }
        AddMeta(part.meta, 2, control.nacp.data(), control.nacp.size());
        AddMeta(part.meta, 3, control.icon.data(), control.icon.size());
        AddMeta(part.meta, 4, control.version.data(), control.version.size());
        AddMeta(part.meta, 5, control.title.data(), control.title.size());
        AddMeta(part.meta, 6, control.publisher.data(), control.publisher.size());
        controls.push_back(std::move(control));
        game.parts.push_back(std::move(part));
        programs.push_back(std::move(nca));
        return true;
    }

    // Where the files of a tree lie in the decrypted file. False: they are not the same ones.
    bool Places(const Tree& tree, const VirtualDir& dir, const VirtualFile& in, std::vector<NupBase::Place>& places) const {
        if (!dir) return tree.Empty();
        const auto inside = dir->GetFiles();
        const auto folders = dir->GetSubdirectories();
        if (inside.size() != tree.files.size() || folders.size() != tree.folders.size()) return false;
        for (std::size_t i = 0; i < folders.size(); ++i)
            if (folders[i]->GetName() != tree.folders[i].name || !Places(tree.folders[i], folders[i], in, places)) return false;
        for (std::size_t i = 0; i < inside.size(); ++i) {
            const Item& item = game.items[tree.files[i]];
            if (inside[i]->GetName() != item.name || inside[i]->GetSize() != item.size) return false;
            if (item.size == 0) continue;
            std::uint64_t offset = 0;
            for (VirtualFile at = inside[i]; at != in;) {
                const auto slice = at->GetBackingFileSlice();
                if (!slice) return false;
                offset += slice->second;
                at = slice->first;
            }
            places.push_back({offset, item.size});
        }
        return true;
    }
    // What an update that comes later needs (nup_base_layout.h): only where the base game's files lie in it as they are.
    void KeepLayout(const VirtualFile& program) {
        std::string error;
        const VirtualFile open = FileSys::OpenDecryptedNca(program, error);
        FileSys::NcaReader reader;
        if (!open || R_FAILED(reader.Initialize(open, FileSys::GetCryptoConfiguration(), FileSys::GetNcaCompressionConfiguration()))) return;
        VirtualDir exefs, romfs;
        for (s32 i = 0; i < FileSys::NcaHeader::FsCountMax; ++i) {
            if (!reader.HasFsInfo(i)) continue;
            FileSys::NcaFsHeaderReader header;
            s64 at = 0;
            if (R_FAILED(header.Initialize(reader, i)) || header.ExistsSparseLayer() || header.ExistsCompressionLayer()) return;
            if (header.GetHashType() != FileSys::NcaFsHeader::HashType::None && R_FAILED(header.GetHashTargetOffset(&at))) return;
            const std::uint64_t from = reader.GetFsOffset(i) + static_cast<std::uint64_t>(at), to = reader.GetFsEndOffset(i);
            if (at < 0 || from >= to || to > open->GetSize()) return;
            const auto image = std::make_shared<FileSys::OffsetVfsFile>(open, to - from, from);
            if (header.GetFsType() == FileSys::NcaFsHeader::FsType::RomFs) {
                romfs = FileSys::ExtractRomFS(image);
            } else if (const auto partition = std::make_shared<FileSys::PartitionFilesystem>(image);
                       partition->GetStatus() == Loader::ResultStatus::Success && partition->GetFile("main.npdm")) {
                exefs = partition;
            }
        }
        std::vector<NupBase::Place> places;
        Part& base = game.parts.front();
        if (!Places(base.exefs, exefs, open, places) || !Places(base.romfs, romfs, open, places)) return;
        pieces = NupBase::Pieces(open->GetSize(), places);
        const std::uint64_t rest = NupBase::RestSize(pieces);
        std::fprintf(stderr, "[Tengu] one file: %llu bytes of the game's own file are none of its files\n", static_cast<unsigned long long>(rest));
        if (pieces.empty() || rest > NupBase::RestAtMost(open->GetSize())) return;
        layout = NupBase::Write(open->GetSize(), places);
        base.notes = {AddItem(NupBase::kLayoutName, layout.size(), {}), AddItem(NupBase::kRestName, rest, {})};
        whole = open;
    }

    bool Read(std::uint32_t item, u8* to, std::size_t size, std::uint64_t offset) const {
        if (files[item]) return files[item]->Read(to, size, static_cast<std::size_t>(offset)) == size;
        if (game.items[item].name == NupBase::kLayoutName) return layout.copy(reinterpret_cast<char*>(to), size, static_cast<std::size_t>(offset)) == size;
        // The rest: its pieces, one after the other.
        for (const NupBase::Piece& piece : pieces) {
            if (size == 0) break;
            if (piece.file != NupBase::Piece::kRest || piece.from + piece.size <= offset) continue;
            const std::uint64_t into = offset - piece.from;
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(size, piece.size - into));
            if (whole->Read(to, now, static_cast<std::size_t>(piece.at + into)) != now) return false;
            to += now;
            offset += now;
            size -= now;
        }
        return size == 0;
    }
};

Watcher Watching(const Hooks& hooks, bool comparing) {
    Watcher watch;
    watch.stop = hooks.stop;
    watch.on_thread = hooks.on_thread;
    watch.threads = hooks.threads;
    if (hooks.progress) watch.progress = [&hooks, comparing](std::uint64_t done, std::uint64_t total) { hooks.progress(comparing, done, total); };
    return watch;
}
// What the menu shows of it is what the originals' control data says.
bool SameNames(const Open& open, const FileSys::NupContainer& nup) {
    for (std::size_t i = 0; i < open.controls.size(); ++i) {
        const Control& asked = open.controls[i];
        const auto& package = nup.GetPackages()[i];
        const std::size_t both = std::min(asked.nacp.size(), package.nacp.size());
        if (package.display_version != asked.version || package.icon != asked.icon || package.title_name != asked.title || package.nacp.empty() != asked.nacp.empty() ||
            !std::equal(asked.nacp.begin(), asked.nacp.begin() + static_cast<std::ptrdiff_t>(both), package.nacp.begin()))
            return false;
    }
    return true;
}
// Opened again, a game is the same, item by item.
bool SameItems(const Game& a, const Game& b) {
    return a.items.size() == b.items.size() &&
           std::equal(a.items.begin(), a.items.end(), b.items.begin(), [](const Item& x, const Item& y) { return x.name == y.name && x.size == y.size; });
}
Error MakeIt(const std::vector<std::string>& paths, std::uint64_t title, const std::string& keys, const std::string& to, const Hooks& hooks,
             Disk::Writers* writers, const std::function<bool(const Sources&)>& settled, const std::string& part) {
    Open open;
    if (!open.Find(paths, title, keys, hooks.stop)) return hooks.stop && hooks.stop() ? Error::cancelled : Error::read;
    struct stat info {};
    if (::stat(to.c_str(), &info) == 0) return Error::nothing;
    // The same files opened again, for reading them on more threads (Game::beside).
    const auto began = std::chrono::steady_clock::now();
    const auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };
    std::vector<std::unique_ptr<Open>> more;
    for (int i = 0; i < 2; ++i) {
        auto other = std::make_unique<Open>();
        if (!other->Find(paths, title, keys, hooks.stop) || !SameItems(open.game, other->game) || (open.whole == nullptr) != (other->whole == nullptr)) break;
        Game::Reader reader{other->game.read, {}};
        if (other->whole)
            reader.whole = [in = other->whole](void* to, std::size_t bytes, std::uint64_t at) {
                return in->Read(static_cast<u8*>(to), bytes, static_cast<std::size_t>(at)) == bytes;
            };
        open.game.beside.push_back(std::move(reader));
        more.push_back(std::move(other));
    }
    const double opened = seconds();
    std::vector<Stored> places;
    std::uint64_t size = 0;
    if (const Error error = Write(open.game, part, Watching(hooks, false), writers, &places, &size); error != Error::none) return error;
    const double written = seconds();
    if (!SameTables(open.game, places, part)) return Error::different;
    const VirtualFile made = open.vfs->OpenFile(part, FileSys::OpenMode::Read);
    if (!made || made->GetSize() != size) return Error::read;
    if (const Error error = SameContent(open.game, places, made, open.whole, Watching(hooks, true),
                                        [&](const FileSys::NupContainer& nup) { return SameNames(open, nup); });
        error != Error::none)
        return error;
    std::fprintf(stderr, "[Tengu] one file: %zu readers opened in %.1f s, written in %.1f s, compared in %.1f s\n", 1 + more.size(), opened,
                 written - opened, seconds() - written);
    for (const Original& file : open.sources.files)
        if (::stat(file.path.c_str(), &info) != 0 || static_cast<std::uint64_t>(info.st_size) != file.size || static_cast<long long>(info.st_mtime) != file.time)
            return Error::changed;
    if (hooks.stop && hooks.stop()) return Error::cancelled;
    if (::stat(to.c_str(), &info) == 0) return Error::nothing;
    if (settled && !settled(open.sources)) return Error::write;
    if (std::rename(part.c_str(), to.c_str()) != 0) return Error::write;
    Disk::SyncFolder(to.substr(0, to.find_last_of('/')));
    return Error::none;
}
} // namespace

Sources Look(const std::vector<std::string>& paths, std::uint64_t title, const std::string& keys, const std::function<bool()>& stop) {
    Open open;
    try {
        (void)(!paths.empty() && open.Find(paths, title, keys, stop));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] one file: %s\n", error.what());
        open.sources.why = Why::unreadable;
    }
    return open.sources;
}

Error Make(const std::vector<std::string>& paths, std::uint64_t title, const std::string& keys, const std::string& to, const Hooks& hooks,
           Disk::Writers* writers, const std::function<bool(const Sources&)>& settled) {
    if (paths.empty() || !to.ends_with(".nup")) return Error::nothing;
    const std::string part = to + std::string(kPart);
    Error error = Error::read;
    try {
        error = MakeIt(paths, title, keys, to, hooks, writers, settled, part);
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "[Tengu] one file: %s\n", failure.what());
    }
    if (error != Error::none) (void)::unlink(part.c_str());
    return error;
}

std::vector<Inside> UpdatesIn(const std::string& path) {
    std::vector<Inside> found;
    for (const Held& held : Updates(path)) found.push_back({held.version, held.frees});
    return found;
}

Error TakeOut(const std::string& path, std::uint32_t version, const Hooks& hooks, Disk::Writers* writers) {
    Watcher watch = Watching(hooks, false);
    // (Both halves are one count there.)
    watch.progress = [&](std::uint64_t done, std::uint64_t total) {
        if (hooks.progress) hooks.progress(done > total / 2, done > total / 2 ? done - total / 2 : done, total / 2);
    };
    return Remove(path, version, watch, writers);
}

} // namespace Eden::NupJoin
