// SPDX-License-Identifier: GPL-3.0-or-later
// Files read and written by place, room on a storage for what is about to be written, and a rename that is on the disk
// before the next step.
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Eden::Disk {

class Handle {
public:
    explicit Handle(int fd) : fd_(fd) {}
    ~Handle() { if (fd_ >= 0) ::close(fd_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
    bool Close() { return ::close(std::exchange(fd_, -1)) == 0; }

private:
    int fd_;
};
inline bool ReadAt(int fd, void* data, std::size_t size, std::uint64_t offset) {
    auto* out = static_cast<char*>(data);
    while (size > 0) {
        const ssize_t got = ::pread(fd, out, size, static_cast<off_t>(offset));
        if (got <= 0) return false;
        out += got;
        size -= static_cast<std::size_t>(got);
        offset += static_cast<std::uint64_t>(got);
    }
    return true;
}
inline bool WriteAll(int fd, const void* data, std::size_t size) {
    const auto* from = static_cast<const char*>(data);
    while (size > 0) {
        const ssize_t put = ::write(fd, from, size);
        if (put <= 0) return false;
        from += put;
        size -= static_cast<std::size_t>(put);
    }
    return true;
}

inline constexpr std::uint64_t kSpareSpace = 256ull << 20; // left free on the storage

// What is free where `folder` is; nothing when it cannot be told. The console never tells an app of more than 16 GiB:
// that much may be any amount (its page helper is told the truth: disk_writer.h).
inline constexpr std::uint64_t kMostTold = 16ull << 30;
inline std::optional<std::uint64_t> Told(std::uint64_t free_bytes, [[maybe_unused]] std::uint64_t most = kMostTold) {
    return free_bytes >= most ? std::nullopt : std::optional(free_bytes);
}
inline std::optional<std::uint64_t> FreeBytes(const std::string& folder) {
    struct statvfs space {};
    if (statvfs(folder.c_str(), &space) != 0 || space.f_frsize == 0 || space.f_bavail > space.f_bfree) return std::nullopt;
    const std::uint64_t free_bytes = static_cast<std::uint64_t>(space.f_bavail) * static_cast<std::uint64_t>(space.f_frsize);
#if defined(__PROSPERO__)
    return Told(free_bytes);
#else
    return free_bytes;
#endif
}

// Whether `bytes` fit where `folder` is, with room to spare; true when it cannot be told (a full
// drive then fails the write).
inline bool RoomFor(const std::string& folder, std::uint64_t bytes) {
    const std::optional<std::uint64_t> free_bytes = FreeBytes(folder);
    return !free_bytes || (*free_bytes > kSpareSpace && *free_bytes - kSpareSpace >= bytes);
}

// The names in a folder on the disk. False: a drive that cannot do it for a folder, or one that is gone.
inline bool SyncFolder(const std::string& folder) {
    const Handle opened(::open(folder.c_str(), O_RDONLY | O_DIRECTORY));
    return opened && ::fsync(opened.get()) == 0;
}
// The same for a drive that may not do it for a folder at all: that says nothing against it. (Its files are asked by themselves.)
inline bool FolderSettled(const std::string& folder) {
    const Handle opened(::open(folder.c_str(), O_RDONLY | O_DIRECTORY));
    if (opened && ::fsync(opened.get()) == 0) return true;
    const int why = errno;
    struct stat info {};
    if (::stat(folder.c_str(), &info) != 0) return false;
    const bool never = why == EINVAL || why == ENOTSUP || why == EOPNOTSUPP || why == EACCES || why == EPERM || why == EISDIR || why == EBADF || why == ENOSYS;
    static bool told = false;
    if (never && !std::exchange(told, true)) std::fprintf(stderr, "[Tengu] a folder cannot be brought to this disk (errno %d)\n", why);
    return never;
}
// Known not to be there. (Any other answer is not knowing; and lstat says it of everything on the console.)
inline bool NotThere(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) != 0 && errno == ENOENT;
}

// A whole new file, checked, takes the place of `path`. On a USB drive the old one can be gone before the new one has its
// name (exFAT keeps no journal), and a drive is pulled out at any moment. So the new one is first called <path>.ready:
// a file of that name is whole, and has the place at the next start when nothing is there (FinishReplace, leftovers.h).
inline constexpr const char* kReady = ".ready";
inline bool Replace(const std::string& whole, const std::string& path) {
    const std::string ready = path + kReady, folder = path.substr(0, path.find_last_of('/'));
    if (std::rename(whole.c_str(), ready.c_str()) != 0) return false;
    (void)SyncFolder(folder);
    if (std::rename(ready.c_str(), path.c_str()) != 0) {
        struct stat info {};
        if (::stat(path.c_str(), &info) == 0) return (void)::unlink(ready.c_str()), false;
        if (std::rename(ready.c_str(), path.c_str()) != 0) return false; // (it stays, for the next start)
    }
    (void)SyncFolder(folder);
    return true;
}
// What a stopped Replace left: `ready` ends in kReady. True: it was not needed and is deleted.
inline bool FinishReplace(const std::string& ready) {
    const std::string path = ready.substr(0, ready.size() - std::string(kReady).size());
    struct stat info {};
    if (::stat(path.c_str(), &info) == 0) return ::unlink(ready.c_str()) == 0;
    if (NotThere(path) && std::rename(ready.c_str(), path.c_str()) == 0) (void)SyncFolder(path.substr(0, path.find_last_of('/')));
    return false;
}

} // namespace Eden::Disk
