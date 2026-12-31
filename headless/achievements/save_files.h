// SPDX-License-Identifier: GPL-3.0-or-later
// A title's save data: where it is, and reading it in place. Never written. For achievements.cpp alone.
#pragma once
#include "engine_files.h"
#include "achievements.h"

#include <atomic>
#include <dirent.h>

namespace Eden::Achievements {
namespace {
using namespace TrophyNx;

constexpr std::size_t kWholeFile = 8u << 20;     // a save file up to this is read at once
constexpr std::size_t kReaderMemory = 64u << 20; // what a reader may use for the values it keeps
// The folders a title's save data can be in (core/file_sys/savedata_factory.cpp): the user's, then the device's.
std::vector<std::string> SaveFolders(const Start& s) {
    const std::string title = Hex(BaseTitle(s.title));
    std::vector<std::string> folders;
    if (s.save_suffix.empty() && s.user.size() == 32) {
        // "account/<ID>/<title>/0": the ID byte by byte, where the usual folder has its two halves as numbers
        std::string id;
        for (const std::size_t half : {std::size_t{16}, std::size_t{0}})
            for (std::size_t at = 16; at > 0; at -= 2) id += s.user.substr(half + at - 2, 2);
        folders.push_back(s.save_root + "/account/" + Lower(id) + "/" + title + "/0");
    }
    folders.push_back(s.save_root + "/0000000000000000/" + s.user + "/" + title + s.save_suffix);
    if (s.save_suffix.empty()) folders.push_back(s.save_root + "/device/" + title + "/0");
    folders.push_back(s.save_root + "/0000000000000000/" + std::string(32, '0') + "/" + title + s.save_suffix);
    return folders;
}

// A save read in place, with opens of its own. Read only.
class SaveFiles final : public SaveSource {
public:
    // stop: once true nothing more is read, and what was read is not whole.
    SaveFiles(std::vector<std::string> folders, bool whole, const std::atomic<bool>* stop = nullptr)
        : folders_(std::move(folders)), whole_(whole), stop_(stop) {}
    ~SaveFiles() override { close(); }
    bool open(std::uint64_t) override {
        for (const std::string& folder : folders_) {
            struct stat info{};
            if (::stat(folder.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) return true;
        }
        return false;
    }
    void close() override {
        if (file_) std::fclose(file_);
        file_ = nullptr;
        name_.clear();
        std::vector<std::uint8_t>().swap(held_);
    }
    std::string lastError() override { return "is not there"; }
    bool Find(const std::string& name, struct stat& info, std::string* path = nullptr) const {
        if (name.empty() || name.find("..") != std::string::npos) return false;
        for (const std::string& folder : folders_) {
            const std::string full = folder + "/" + name;
            if (::stat(full.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
            if (path) *path = full;
            return true;
        }
        return false;
    }
    bool fileSize(const std::string& name, std::uint64_t& size) override {
        struct stat info{};
        if (!Find(name, info)) return false;
        size = static_cast<std::uint64_t>(info.st_size);
        return true;
    }
    bool readAll(const std::string& name, std::vector<std::uint8_t>& out) override {
        struct stat info{};
        std::string path;
        if (Stopped() || !Find(name, info, &path) || static_cast<std::uint64_t>(info.st_size) > kReaderMemory) return false;
        std::FILE* file = std::fopen(path.c_str(), "rb");
        if (!file) return false;
        out.resize(static_cast<std::size_t>(info.st_size));
        const std::size_t got = out.empty() ? 0 : std::fread(out.data(), 1, out.size(), file);
        std::fclose(file);
        read_ += got;
        return got == out.size();
    }
    bool readAt(const std::string& name, std::uint64_t offset, void* to, std::size_t bytes) override {
        if (Stopped()) return false;
        if (name_ != name) {
            close();
            struct stat info{};
            std::string path;
            if (!Find(name, info, &path)) return false;
            size_ = static_cast<std::uint64_t>(info.st_size);
            if (size_ <= kWholeFile) {
                if (!readAll(name, held_)) return false;
                size_ = held_.size();
            } else if (!(file_ = std::fopen(path.c_str(), "rb"))) {
                return false;
            }
            name_ = name;
        }
        if (offset > size_ || bytes > size_ - offset) return false;
        if (!file_) {
            if (bytes) std::memcpy(to, held_.data() + offset, bytes);
            return true;
        }
        read_ += bytes;
        return ::fseeko(file_, static_cast<off_t>(offset), SEEK_SET) == 0 && std::fread(to, 1, bytes, file_) == bytes;
    }
    // Streaming: the readers go through a file in pieces and keep the rules' values only.
    bool streaming() const override { return !whole_; }
    std::size_t memoryAvailable() override { return kReaderMemory; }
    void listSaveFiles(std::vector<std::pair<std::string, std::uint64_t>>& out) override {
        out.clear();
        for (const std::string& folder : folders_) {
            std::vector<std::pair<std::string, std::uint64_t>> files;
            listFilesRecursive(folder + "/", "", files);
            for (auto& file : files)
                if (std::none_of(out.begin(), out.end(), [&](const auto& f) { return f.first == file.first; }))
                    out.push_back(std::move(file));
        }
        std::sort(out.begin(), out.end());
    }
    std::uint64_t BytesRead() const { return read_; }
    bool Stopped() const { return stop_ != nullptr && stop_->load(std::memory_order_relaxed); }
    // Surely no save: each folder is missing or can be read, and there is no file in any of them.
    bool Nothing() {
        for (const std::string& folder : folders_) {
            if (DIR* const open = ::opendir(folder.c_str())) ::closedir(open);
            else if (errno != ENOENT && errno != ENOTDIR) return false;
        }
        std::vector<std::pair<std::string, std::uint64_t>> files;
        listSaveFiles(files);
        return files.empty();
    }

private:
    std::vector<std::string> folders_;
    bool whole_;
    const std::atomic<bool>* stop_;
    std::string name_;
    std::FILE* file_ = nullptr;
    std::vector<std::uint8_t> held_;
    std::uint64_t size_ = 0, read_ = 0;
};

} // namespace
} // namespace Eden::Achievements
