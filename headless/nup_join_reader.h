// SPDX-License-Identifier: GPL-3.0-or-later
// A joined .nup file (nup_join.h) read with the emulator's own reader: compared with what it was made from, and the base
// game's program file put together again out of it (nup_base_layout.h).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "nup_base_layout.h"
#include "nup_join.h"

#include "core/file_sys/nup_container.h"
#include "core/file_sys/vfs/vfs.h"

namespace Eden::NupJoin {

// The base game's program file, from a joined file's base package.
class BaseProgram final : public FileSys::VfsFile {
public:
    // Null when the file does not hold it.
    static std::shared_ptr<BaseProgram> Open(FileSys::NupContainer& nup) {
        const auto base = nup.FindBasePackage();
        const auto root = base && nup.IsJoined() ? nup.GetPackageDir(*base) : nullptr;
        const auto layout = root ? root->GetFile(NupBase::kLayoutName) : nullptr;
        auto file = std::shared_ptr<BaseProgram>(new BaseProgram);
        file->rest_ = root ? root->GetFile(NupBase::kRestName) : nullptr;
        if (!layout || !file->rest_) return nullptr;
        std::vector<std::uint64_t> sizes;
        const std::function<void(const FileSys::VirtualDir&)> walk = [&](const FileSys::VirtualDir& dir) {
            if (!dir) return;
            for (const auto& folder : dir->GetSubdirectories()) walk(folder);
            for (const auto& one : dir->GetFiles())
                if (one->GetSize() != 0) {
                    sizes.push_back(one->GetSize());
                    file->files_.push_back(one);
                }
        };
        walk(root->GetSubdirectory("exefs"));
        walk(root->GetSubdirectory("romfs"));
        const auto bytes = layout->ReadAllBytes();
        const auto read = NupBase::Read(std::string(bytes.begin(), bytes.end()), sizes);
        if (!read) return nullptr;
        file->size_ = read->first;
        file->pieces_ = NupBase::Pieces(read->first, read->second);
        return !file->pieces_.empty() && NupBase::RestSize(file->pieces_) == file->rest_->GetSize() ? file : nullptr;
    }

    // Whether all of a file (counted as nup_base_layout.h does) is read for it: not of one that shares its place.
    std::vector<bool> Whole() const {
        std::vector<bool> whole(files_.size(), false);
        for (const NupBase::Piece& piece : pieces_)
            if (piece.file != NupBase::Piece::kRest) whole[piece.file] = piece.size == files_[piece.file]->GetSize();
        return whole;
    }

    std::string GetName() const override { return "base.nca"; }
    std::size_t GetSize() const override { return static_cast<std::size_t>(size_); }
    bool Resize(std::size_t) override { return false; }
    FileSys::VirtualDir GetContainingDirectory() const override { return nullptr; }
    bool IsWritable() const override { return false; }
    bool IsReadable() const override { return true; }
    std::size_t Write(const u8*, std::size_t, std::size_t) override { return 0; }
    bool Rename(std::string_view) override { return false; }
    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (offset >= size_) return 0;
        length = static_cast<std::size_t>(std::min<std::uint64_t>(length, size_ - offset));
        auto piece = std::upper_bound(pieces_.begin(), pieces_.end(), offset, [](std::uint64_t at, const NupBase::Piece& p) { return at < p.at; });
        std::size_t done = 0;
        for (--piece; done < length && piece != pieces_.end(); ++piece) {
            const std::uint64_t into = offset + done - piece->at;
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(length - done, piece->size - into));
            const auto& from = piece->file == NupBase::Piece::kRest ? rest_ : files_[piece->file];
            const std::size_t got = from->Read(data + done, now, static_cast<std::size_t>(piece->from + into));
            done += got;
            if (got != now) break;
        }
        return done;
    }

private:
    BaseProgram() = default;
    std::uint64_t size_ = 0;
    std::vector<NupBase::Piece> pieces_;
    std::vector<FileSys::VirtualFile> files_;
    FileSys::VirtualFile rest_;
};

// The written file as the game will see it, against what it was made from: the base game alone and with each update, every
// path and size, the code that starts, and all content byte for byte (once where files share it; that they do is their
// SHA-256). `more`: asked with the open file. `whole`: the base's program file, compared too when the file is to hold it.
inline Error SameContent(const Game& game, const std::vector<Stored>& places, const FileSys::VirtualFile& file, const FileSys::VirtualFile& whole,
                         const Watcher& watch, const std::function<bool(FileSys::NupContainer&)>& more = {}) {
    FileSys::NupContainer nup(file);
    if (nup.GetStatus() != Loader::ResultStatus::Success || !nup.IsJoined() || !nup.HoldsVersions() || nup.GetPackages().size() != game.parts.size())
        return Error::different;
    std::vector<FileSys::VirtualFile> read(game.items.size()); // as the reader gives each item
    const std::function<bool(const Tree&, const FileSys::VirtualDir&)> same = [&](const Tree& tree, const FileSys::VirtualDir& dir) {
        if (!dir) return tree.Empty();
        const auto files = dir->GetFiles();
        const auto folders = dir->GetSubdirectories();
        if (files.size() != tree.files.size() || folders.size() != tree.folders.size()) return false;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const Item& item = game.items[tree.files[i]];
            if (files[i]->GetName() != item.name || files[i]->GetSize() != item.size) return false;
            if (!read[tree.files[i]]) read[tree.files[i]] = files[i];
        }
        for (std::size_t i = 0; i < folders.size(); ++i)
            if (folders[i]->GetName() != tree.folders[i].name || !same(tree.folders[i], folders[i])) return false;
        return true;
    };
    for (std::size_t i = 0; i < game.parts.size(); ++i) {
        if (watch.Stop()) return Error::cancelled;
        const Part& part = game.parts[i];
        const auto& package = nup.GetPackages()[i];
        nup.ChooseUpdate(part.kind == 1 ? part.version : 0);
        const auto update = nup.FindUpdatePackage();
        const auto program = nup.SelectProgram();
        if (package.title_id != part.title || package.version != part.version || nup.UpdateMissing() || (part.kind == 1 ? update != i : update.has_value()) ||
            !program || program->program_id != part.title || !same(part.exefs, program->exefs) || !same(part.romfs, nup.GetMergedRomFSDir(update)))
            return Error::different;
        const auto root = part.notes.empty() ? nullptr : nup.GetPackageDir(i);
        for (const std::uint32_t note : part.notes)
            if (!(read[note] = root->GetFile(game.items[note].name)) || read[note]->GetSize() != game.items[note].size) return Error::different;
    }
    if (more && !more(nup)) return Error::different;
    std::uint64_t bytes = 0, done = 0;
    std::map<std::uint64_t, std::uint32_t> first; // of each place in the file
    const auto program = whole ? BaseProgram::Open(nup) : nullptr;
    if (whole && (!program || program->GetSize() != whole->GetSize())) return Error::different;
    std::set<std::uint64_t> seen; // places that are compared with the base's program file, below
    if (whole) {
        bytes += whole->GetSize();
        const std::vector<bool> all = program->Whole();
        std::size_t at = 0;
        const auto look = [&](std::uint32_t index) {
            if (game.items[index].size != 0 && all[at++]) seen.insert(places[index].offset);
        };
        Walk(game.parts[0].exefs, look);
        Walk(game.parts[0].romfs, look);
        for (const std::uint32_t note : game.parts[0].notes)
            if (game.items[note].name == NupBase::kRestName) seen.insert(places[note].offset);
    }
    for (std::uint32_t i = 0; i < game.items.size(); ++i) {
        if (!read[i]) return Error::different; // (nobody sees it: it should not be there)
        if (game.items[i].size != 0 && !seen.contains(places[i].offset) && first.try_emplace(places[i].offset, i).second) bytes += game.items[i].size;
    }
    // Each reader's thread (Game::beside) reads the originals; the written file is read, decoded and compared by several,
    // this one among them.
    struct Piece {
        const FileSys::VfsFile* from = nullptr;
        std::uint32_t item = 0;
        bool program = false; // of the base's program file, not of an item
        std::uint64_t at = 0;
        std::size_t size = 0;
        std::vector<u8> original;
    };
    std::vector<Piece> pieces;
    const auto cut = [&](std::uint64_t size, Piece piece) {
        for (piece.at = 0; piece.at < size; piece.at += piece.size) {
            piece.size = static_cast<std::size_t>(std::min<std::uint64_t>(kStep, size - piece.at));
            pieces.push_back(piece);
        }
    };
    for (const auto& [offset, index] : first) cut(game.items[index].size, {read[index].get(), index, false, 0, 0, {}});
    if (whole) cut(whole->GetSize(), {program.get(), 0, true, 0, 0, {}});
    detail::Line<Piece> line;
    std::mutex lock;
    Error error = Error::none;
    const auto end = [&](Error why) {
        {
            const std::lock_guard held(lock);
            if (error == Error::none) error = why;
        }
        line.Close();
    };
    std::atomic<std::size_t> next{0}, readers{1};
    const auto read_all = [&](const Game::Read& items, const std::function<bool(void*, std::size_t, std::uint64_t)>& program_file) {
        for (std::size_t i; (i = next++) < pieces.size();) {
            if (watch.Stop()) return end(Error::cancelled);
            Piece piece = pieces[i];
            piece.original.resize(piece.size);
            if (!(piece.program ? program_file(piece.original.data(), piece.size, piece.at) : items(piece.item, piece.original.data(), piece.size, piece.at)))
                return end(Error::read);
            if (!line.Put(std::move(piece))) return;
        }
        if (--readers == 0) line.End(); // (the last one)
    };
    const auto compare = [&] {
        std::vector<u8> made;
        while (const std::optional<Piece> piece = line.Take()) {
            if (watch.Stop()) return end(Error::cancelled);
            const std::size_t size = piece->original.size();
            made.resize(size);
            if (piece->from->Read(made.data(), size, static_cast<std::size_t>(piece->at)) != size) return end(Error::read);
            if (std::memcmp(made.data(), piece->original.data(), size) != 0) return end(Error::different);
            const std::lock_guard held(lock);
            done += size;
            if (watch.progress) watch.progress(done, bytes);
        }
    };
    const auto guarded = [&](const std::function<void()>& work) {
        try {
            work();
        } catch (const std::exception&) {
            end(Error::read);
        }
    };
    {
        std::vector<std::unique_ptr<detail::Beside>> others;
        for (const Game::Reader& reader : game.beside) {
            if (whole && !reader.whole) continue;
            ++readers;
            others.push_back(std::make_unique<detail::Beside>([&] { guarded([&] { read_all(reader.read, reader.whole); }); }));
            if (!others.back()->started()) --readers;
        }
        detail::Beside reading([&] {
            guarded([&] {
                read_all(game.read, [&](void* to, std::size_t size, std::uint64_t at) {
                    return whole->Read(static_cast<u8*>(to), size, static_cast<std::size_t>(at)) == size;
                });
            });
        });
        if (!reading.started()) end(Error::read);
        for (unsigned i = 1; i < std::min(watch.threads, 4u); ++i)
            others.push_back(std::make_unique<detail::Beside>([&] {
                if (watch.on_thread) watch.on_thread();
                guarded(compare);
            }));
        guarded(compare);
    }
    return error == Error::none && done != bytes ? Error::different : error;
}

} // namespace Eden::NupJoin
