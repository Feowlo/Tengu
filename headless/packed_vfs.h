// SPDX-License-Identifier: GPL-3.0-or-later
// A mod's folder with compressed files (mods_pack.h) as the game is to see it: each under its real name and size, any
// part of it readable from any thread. The files stay the emulator's own open ones (vfs_real.h), so they count in its
// budget of open files, and none is opened before it is read, but the shared ones (mods-shared/): whether such a file is
// there and whole decides whether the mod has it at all. If not, the game's own file is used.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/file_sys/vfs/vfs.h"
#include "packed_file.h"
#include "packed_name.h"

namespace Eden::Packed {

// A compressed file on the disk; opened and read when first asked.
class Source {
public:
    Source(FileSys::VirtualFile stored, std::uint64_t real) : stored_(std::move(stored)), real_(real) {}

    std::size_t Read(u8* data, std::size_t length, std::size_t offset) {
        const std::size_t got = Opened().Read(data, length, offset);
        if (got != length && !said_.exchange(true))
            std::fprintf(stderr, "[Tengu] mods: a compressed file is damaged at %zu: %s\n", offset + got, stored_->GetName().c_str());
        return got;
    }
    bool Whole() { return Opened().Open(); } // as far as its table tells

private:
    Reader& Opened() {
        std::call_once(once_, [this] {
            reader_ = std::make_unique<Reader>(
                [file = stored_](void* data, std::size_t size, std::uint64_t offset) {
                    return file->Read(static_cast<u8*>(data), size, offset) == size;
                },
                stored_->GetSize(), real_);
        });
        return *reader_;
    }
    const FileSys::VirtualFile stored_;
    const std::uint64_t real_;
    std::once_flag once_;
    std::unique_ptr<Reader> reader_;
    std::atomic<bool> said_{false};
};

// The shared files, each opened once for all the mods that have it.
class SharedFiles {
public:
    using Open = std::function<FileSys::VirtualFile(const std::string& path)>; // nullptr: it is not there
    SharedFiles(std::string folder, Open open) : folder_(std::move(folder)), open_(std::move(open)) {}

    // nullptr: missing or damaged, said once.
    std::shared_ptr<Source> Find(const Name& name) {
        const std::string file = Make(name.sum, name.size);
        const std::lock_guard lock(mutex_);
        const auto [at, fresh] = known_.try_emplace(file);
        if (!fresh) return at->second;
        auto stored = open_(folder_ + "/" + file);
        const bool there = stored != nullptr;
        if (there) at->second = std::make_shared<Source>(std::move(stored), name.size);
        if (there && at->second->Whole()) return at->second;
        at->second = nullptr;
        std::fprintf(stderr, "[Tengu] mods: the shared file of %s is %s, the game's own is used: %s/%s\n", name.real.c_str(),
                     there ? "damaged" : "missing", kShared, file.c_str());
        return nullptr;
    }

private:
    const std::string folder_;
    const Open open_;
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<Source>> known_;
};

class PlainFile final : public FileSys::VfsFile {
public:
    // entry: what lies in the mod's folder; source: where the content is.
    PlainFile(FileSys::VirtualFile entry, Name name, std::shared_ptr<Source> source)
        : entry_(std::move(entry)), name_(std::move(name)), source_(std::move(source)) {}

    std::string GetName() const override { return name_.real; }
    std::size_t GetSize() const override { return name_.size; }
    bool Resize(std::size_t) override { return false; }
    FileSys::VirtualDir GetContainingDirectory() const override { return entry_->GetContainingDirectory(); }
    bool IsWritable() const override { return false; }
    bool IsReadable() const override { return true; }
    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (offset >= name_.size || length == 0) return 0;
        return source_->Read(data, std::min<std::size_t>(length, name_.size - offset), offset);
    }
    std::size_t Write(const u8*, std::size_t, std::size_t) override { return 0; }
    bool Rename(std::string_view) override { return false; }

private:
    const FileSys::VirtualFile entry_;
    const Name name_;
    const std::shared_ptr<Source> source_;
};

class PlainFolder final : public FileSys::ReadOnlyVfsDirectory {
public:
    PlainFolder(FileSys::VirtualDir stored, std::shared_ptr<SharedFiles> shared) : stored_(std::move(stored)), shared_(std::move(shared)) {}

    std::vector<FileSys::VirtualFile> GetFiles() const override {
        // Each real name once: the plain one (replaced or copied in), else the mod's own compressed one, else a shared one.
        std::vector<FileSys::VirtualFile> files = stored_->GetFiles();
        std::map<std::string, std::pair<int, std::size_t>> best;
        std::vector<std::optional<Name>> names;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const std::string file = files[i]->GetName();
            names.push_back(Parse(file));
            const int rank = !names[i] ? 0 : names[i]->sum.empty() ? 1 : 2;
            const auto [at, fresh] = best.try_emplace(names[i] ? names[i]->real : file, rank, i);
            if (!fresh && rank < at->second.first) at->second = {rank, i};
        }
        std::vector<FileSys::VirtualFile> out;
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (!names[i]) {
                out.push_back(std::move(files[i]));
                continue;
            }
            if (best.at(names[i]->real).second != i) continue;
            auto source = names[i]->sum.empty() ? std::make_shared<Source>(files[i], names[i]->size) : shared_->Find(*names[i]);
            if (source) out.push_back(std::make_shared<PlainFile>(std::move(files[i]), std::move(*names[i]), std::move(source)));
        }
        return out;
    }
    std::vector<FileSys::VirtualDir> GetSubdirectories() const override {
        std::vector<FileSys::VirtualDir> folders = stored_->GetSubdirectories();
        for (auto& folder : folders) folder = std::make_shared<PlainFolder>(std::move(folder), shared_);
        return folders;
    }
    std::string GetName() const override { return stored_->GetName(); }
    FileSys::VirtualDir GetParentDirectory() const override { return stored_->GetParentDirectory(); }
    bool Rename(std::string_view) override { return false; }

private:
    const FileSys::VirtualDir stored_;
    const std::shared_ptr<SharedFiles> shared_;
};

} // namespace Eden::Packed
