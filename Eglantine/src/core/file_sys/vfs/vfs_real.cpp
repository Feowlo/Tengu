#if !defined(__PROSPERO__) // not PS5
#else // PS5
#include <cstdio>
#include "headless/native_directory_metadata.h"
#endif // PS5
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/assert.h"
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/vfs/parallel_read.h" // EglantinePS5
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/read_times.h" // EglantinePS5

// For FileTimeStampRaw
#include <sys/stat.h>

#ifdef _WIN32
#include <cstdio> // _getmaxstdio
#else
#include <sys/resource.h> // getrlimit
#endif

#ifdef _MSC_VER
#define stat _stat64
#endif

#ifdef __ANDROID__
#include "common/fs/fs_android.h"
#endif

#if defined(__PROSPERO__)
extern "C" void eden_storage_wrote(const char* who, unsigned long long bytes, unsigned writes, unsigned long long ns) __attribute__((weak)); // (EglantinePS5: headless/storage_writes.h)
#endif

namespace FileSys {

namespace FS = Common::FS;

namespace {

// Files the cache keeps open. It has to stay below the process's open-file limit (the C runtime's
// on Windows, RLIMIT_NOFILE elsewhere) with room to spare: at the limit every other open fails
// (saves, shader caches, and the cache's own next file, which it only evicts for once it reaches
// its cap).
size_t MaxOpenFiles() {
#ifdef _WIN32
    static const size_t limit = static_cast<size_t>((std::max)(_getmaxstdio() - 512, 64));
#else
    static const size_t limit = [] {
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY) {
            return size_t{8192};
        }
        return static_cast<size_t>(std::max<rlim_t>(rl.rlim_cur, 576) - 512);
    }();
#endif
#if !defined(__PROSPERO__) // not PS5
    return (std::min)(size_t{8192}, limit);
#else // PS5
    return (std::min)(size_t{128}, limit);
#endif // PS5
}

bool IsWithinRoot(std::string_view root, std::string_view full_path) {
    if (root.empty())
        return true;

    if (full_path.size() < root.size() || full_path.substr(0, root.size()) != root)
        return false;

    return full_path.size() == root.size() || full_path[root.size()] == '/' || full_path[root.size()] == '\\';
}

constexpr FS::FileAccessMode ModeFlagsToFileAccessMode(OpenMode mode) {
    switch (mode) {
    case OpenMode::Read:
        return FS::FileAccessMode::Read;
    case OpenMode::Write:
    case OpenMode::ReadWrite:
    case OpenMode::AllowAppend:
    case OpenMode::All:
        return FS::FileAccessMode::ReadWrite;
    default:
        return {};
    }
}

// EglantinePS5 (EDEN_VFS_SAVE_UNLOCKED, default 1; 0 = as before): a write, a flush, a resize, a size
// query and the close of a written file ran under list_lock, so every other file's open, size query and
// read waited for a save (up to 406 ms in one write on the console). They now hold the file's own lock
// only. With 0 list_lock is kept until they are done.
void ReleaseForIo(std::unique_lock<std::mutex>& list) {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_VFS_SAVE_UNLOCKED");
        return !(value != nullptr && value[0] == '0');
    }();
    if (on) {
        list.unlock();
    }
}

void LockAgain(std::unique_lock<std::mutex>& list) {
    if (!list.owns_lock()) {
        list.lock();
    }
}

} // Anonymous namespace

#if !defined(__PROSPERO__) // not PS5
RealVfsFilesystem::RealVfsFilesystem() : RealVfsFilesystem(MaxOpenFiles()) {}
#else // PS5
RealVfsFilesystem::RealVfsFilesystem() : RealVfsFilesystem(MaxOpenFiles()) {
    std::fprintf(stderr, "EDEN_VFS_CACHE max_open_files=%zu\n", MaxOpenFiles());
}
#endif // PS5

RealVfsFilesystem::RealVfsFilesystem(std::size_t max_open_files_)
    : VfsFilesystem(nullptr), max_open_files(max_open_files_) {}

RealVfsFilesystem::~RealVfsFilesystem() {
    in_dtor = true;
}

std::string RealVfsFilesystem::GetName() const {
    return "Real";
}

bool RealVfsFilesystem::IsReadable() const {
    return true;
}

bool RealVfsFilesystem::IsWritable() const {
    return true;
}

VfsEntryType RealVfsFilesystem::GetEntryType(std::string_view path_) const {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    if (!FS::Exists(path)) {
        return VfsEntryType::None;
    }
    if (FS::IsDir(path)) {
        return VfsEntryType::Directory;
    }

    return VfsEntryType::File;
}

VirtualFile RealVfsFilesystem::OpenFileFromEntry(std::string_view path_, std::optional<u64> size,
                                                 OpenMode perms) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    while (true) {
        {
            std::scoped_lock lk{list_lock};
            const auto it = cache.find(path);
            if (it == cache.end()) {
                return NewReferenceLocked(path, size, perms);
            }
            if (auto file = it->second.file.lock(); file) {
                return file;
            }
        }
        // Its last user is gone and is closing it, or is about to: wait for that (or do it here), so
        // that what it wrote is in the file before it is opened again.
        auto lock = LockPath(path);
        if (!lock.reference) {
            continue;
        }
        if (auto file = cache.find(path)->second.file.lock(); file) {
            return file;
        }
        CloseReference(*lock.reference, lock.list);
        if (const auto it = cache.find(path);
            it != cache.end() && it->second.reference == lock.reference) {
            DetachPathLocked(path);
        }
        // The caller's size may be from before that close.
        size.reset();
    }
}

RealVfsFilesystem::PathLock RealVfsFilesystem::LockPath(const std::string& path) {
    while (true) {
        ListLock list{list_lock};
        const auto it = cache.find(path);
        if (it == cache.end()) {
            return {nullptr, {}, std::move(list)};
        }
        auto reference = it->second.reference;
        list.unlock();
        std::unique_lock io{reference->io};
        list.lock();
        // It may have been closed, renamed or replaced while this waited.
        if (const auto now = cache.find(path);
            now != cache.end() && now->second.reference == reference) {
            return {std::move(reference), std::move(io), std::move(list)};
        }
        list.unlock();
    }
}

// The cache must have no entry for the path.
VirtualFile RealVfsFilesystem::NewReferenceLocked(const std::string& path, std::optional<u64> size,
                                                  OpenMode perms) {
    if (!size && !FS::IsFile(path)) {
        return nullptr;
    }

    auto reference = std::make_shared<FileReference>();
    reference->path = path;
    reference->size = size;
    auto file = std::make_shared<RealVfsFile>(*this, reference, perms);
    InsertReferenceIntoListLocked(*reference);
    cache[path] = {file, std::move(reference)};

    return file;
}

VirtualFile RealVfsFilesystem::OpenFile(std::string_view path_, OpenMode perms) {
    return OpenFileFromEntry(path_, {}, perms);
}

VirtualFile RealVfsFilesystem::CreateFile(std::string_view path_, OpenMode perms) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    // Waits for a write to this path that is under way: its end must not land in the new file.
    auto lock = LockPath(path);
#ifdef _WIN32
    if (lock.reference) {
        CloseReference(*lock.reference, lock.list);
    }
#else
    // Nor what an old handle has written but still keeps in its buffer.
    if (lock.reference && lock.reference->wrote && lock.reference->file) {
        const auto file = lock.reference->file;
        ReleaseForIo(lock.list);
        void(file->Flush()); // (an error stays with the stream; its close reports it)
        LockAgain(lock.list);
    }
#endif

    // Current usages of CreateFile expect to delete the contents of an existing file.
    if (FS::IsFile(path)) {
        FS::IOFile temp{path, FS::FileAccessMode::Write, FS::FileType::BinaryFile};

        if (!temp.IsOpen()) {
            return nullptr;
        }
    } else if (!FS::NewFile(path)) {
        return nullptr;
    }

    if (const auto entry = cache.find(path); entry != cache.end()) {
        entry->second.reference->size.reset();
        DetachPathLocked(path);
    }
    return NewReferenceLocked(path, {}, perms);
}

VirtualFile RealVfsFilesystem::CopyFile(std::string_view old_path_, std::string_view new_path_) {
    // Unused
    return nullptr;
}

VirtualFile RealVfsFilesystem::MoveFile(std::string_view old_path_, std::string_view new_path_) {
    const auto old_path = FS::SanitizePath(old_path_, FS::DirectorySeparator::PlatformDefault);
    const auto new_path = FS::SanitizePath(new_path_, FS::DirectorySeparator::PlatformDefault);
    {
        auto lock = LockPath(old_path);
        if (!RenameFile(lock.reference.get(), old_path, new_path, lock.list)) {
            return nullptr;
        }
    }
    return OpenFile(new_path, OpenMode::ReadWrite);
}

// `source`: the old path's reference with its io lock held, or null when the cache has none.
bool RealVfsFilesystem::RenameFile(FileReference* source, std::string old_path,
                                   const std::string& new_path, ListLock& list) {
    if (old_path == new_path) {
        return false;
    }
#ifdef _WIN32
    if (source) {
        CloseReference(*source, list);
    }
#endif
    if (!FS::RenameFile(old_path, new_path)) {
        return false;
    }

    DetachPathLocked(new_path);
    if (source) {
        if (const auto it = cache.find(old_path);
            it != cache.end() && it->second.reference.get() == source) {
            auto entry = cache.extract(it);
            entry.key() = new_path;
            source->path = new_path;
            cache.insert(std::move(entry));
        }
#ifndef _WIN32
        // After the new name is known: this lets go of the list lock.
        CloseReference(*source, list, &old_path);
#endif
    }
    return true;
}

bool RealVfsFilesystem::DeleteFile(std::string_view path_) {
    return DeleteFileWithResult(path_).IsSuccess();
}

Result RealVfsFilesystem::DeleteFileWithResult(std::string_view path_) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    auto lock = LockPath(path);
#ifdef _WIN32
    if (lock.reference) {
        CloseReference(*lock.reference, lock.list);
    }
#endif
    std::error_code ec;
    if (!FS::RemoveFile(std::filesystem::path{FS::ToU8String(path)}, ec)) {
#ifdef _WIN32
        if (ec == std::error_code{ERROR_SHARING_VIOLATION, std::system_category()} ||
            ec == std::error_code{ERROR_LOCK_VIOLATION, std::system_category()}) {
            return ResultTargetLocked;
        }
#endif
        if (ec == std::errc::permission_denied || ec == std::errc::read_only_file_system) {
            return ResultPermissionDenied;
        }
        if (ec == std::errc::invalid_argument || ec == std::errc::is_a_directory) {
            return ResultInvalidPath;
        }
        return ResultUnknown;
    }
    DetachPathLocked(path);
    return ResultSuccess;
}

VirtualDir RealVfsFilesystem::OpenDirectory(std::string_view path_, OpenMode perms) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    return std::make_shared<RealVfsDirectory>(*this, path, perms);
}

VirtualDir RealVfsFilesystem::CreateDirectory(std::string_view path_, OpenMode perms) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    if (!FS::CreateDirs(path)) {
        return nullptr;
    }
    return std::make_shared<RealVfsDirectory>(*this, path, perms);
}

VirtualDir RealVfsFilesystem::CopyDirectory(std::string_view old_path_,
                                            std::string_view new_path_) {
    // Unused
    return nullptr;
}

VirtualDir RealVfsFilesystem::MoveDirectory(std::string_view old_path_,
                                            std::string_view new_path_) {
    const auto old_path = FS::SanitizePath(old_path_, FS::DirectorySeparator::PlatformDefault);
    const auto new_path = FS::SanitizePath(new_path_, FS::DirectorySeparator::PlatformDefault);

    if (!FS::RenameDir(old_path, new_path)) {
        return nullptr;
    }
    return OpenDirectory(new_path, OpenMode::ReadWrite);
}

bool RealVfsFilesystem::DeleteDirectory(std::string_view path_) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    return FS::RemoveDirRecursively(path);
}

// May let go of the list lock for a while. A caller that keeps using reference.file after it has let go
// of the list lock holds the reference's io lock, or its own shared_ptr of the file.
void RealVfsFilesystem::RefreshReference(FileReference& reference, OpenMode perms, ListLock& list) {
    if (!reference.file && !reference.detached) {
        this->MakeRoom(reference, list);
    }

    // Temporarily remove from list.
    this->RemoveReferenceFromListLocked(reference);

    // Restore file if needed.
    if (!reference.file && !reference.detached) {
        reference.file = FS::FileOpen(reference.path, ModeFlagsToFileAccessMode(perms),
                                      FS::FileType::BinaryFile);
        if (reference.file) {
            num_open_files++;
        }
    }

    // Reinsert into list.
    this->InsertReferenceIntoListLocked(reference);
}

void RealVfsFilesystem::DropReference(FileReference& reference) {
    if (in_dtor)
        return;

    std::scoped_lock io{reference.io};
    ListLock list{list_lock};

    // Close the file. The cache keeps its entry until that is done: who opens the path meanwhile waits
    // for it (OpenFileFromEntry), and so reads all that was written.
    CloseReference(reference, list);

    // Remove from list.
    this->RemoveReferenceFromListLocked(reference);
    if (const auto it = cache.find(reference.path);
        it != cache.end() && it->second.reference.get() == &reference) {
        cache.erase(it);
    }
}

void RealVfsFilesystem::DetachPathLocked(const std::string& path) {
    if (const auto entry = cache.find(path); entry != cache.end()) {
        entry->second.reference->detached = true;
        cache.erase(entry);
    }
}

// The caller holds the reference's io lock. Lets go of the list lock while a written file is closed.
// `watched_path`: where its writeback observers look for it, when it was just renamed.
void RealVfsFilesystem::CloseReference(FileReference& reference, ListLock& list,
                                       const std::string* watched_path) {
    if (!reference.file) {
        return;
    }
    RemoveReferenceFromListLocked(reference);
    const auto file = std::exchange(reference.file, nullptr);
    const bool wrote = std::exchange(reference.wrote, false);
    num_open_files--;
    InsertReferenceIntoListLocked(reference);
    if (!wrote) {
        return;
    }

    const std::string path = watched_path ? *watched_path : reference.path;
    ReleaseForIo(list);
    const bool had_error = file->HasError();
    const bool failed = !file->Close() || had_error;
    LockAgain(list);
    if (failed) {
        reference.pending_close_error = true;
        for (const auto& observer : writeback_observers) {
            if (IsWithinRoot(observer.path, path)) {
                if (const auto observed = observer.failed.lock()) {
                    observed->store(true);
                }
            }
        }
    }
}

// Closes the files used longest ago until one more can be opened. A file in use is passed over (its io
// lock is taken); with all in use the limit is exceeded, by one file per thread at most.
void RealVfsFilesystem::MakeRoom(const FileReference& wanted, ListLock& list) {
    while (!wanted.file && num_open_files >= max_open_files) {
        FileReference* oldest = nullptr;
        std::unique_lock<std::mutex> io;
        for (auto it = open_references.end(); it != open_references.begin();) {
            --it;
            io = std::unique_lock{it->io, std::try_to_lock};
            if (io.owns_lock()) {
                oldest = &*it;
                break;
            }
        }
        if (!oldest) {
            return;
        }
        CloseReference(*oldest, list);
    }
}

void RealVfsFilesystem::InsertReferenceIntoListLocked(FileReference& reference) {
    if (reference.file) {
        open_references.push_front(reference);
    } else {
        closed_references.push_front(reference);
    }
}

void RealVfsFilesystem::RemoveReferenceFromListLocked(FileReference& reference) {
    if (reference.file) {
        open_references.erase(open_references.iterator_to(reference));
    } else {
        closed_references.erase(closed_references.iterator_to(reference));
    }
}

RealVfsFile::RealVfsFile(RealVfsFilesystem& base_, std::shared_ptr<FileReference> reference_,
                         OpenMode perms_)
    : base(base_), reference(std::move(reference_)), perms(perms_) {}

RealVfsFile::~RealVfsFile() {
    base.DropReference(*reference);
}

std::string RealVfsFile::GetName() const {
    std::scoped_lock lk{base.list_lock};
    const auto& path = reference->path;
#ifdef __ANDROID__
    if (path[0] != '/') {
        return FS::Android::GetFilename(path);
    }
#endif
    // The last path component.
    const auto end = path.find_last_not_of("\\/");
    if (end == std::string::npos) {
        return "";
    }
    const auto separator = path.find_last_of("\\/", end);
    const auto begin = separator == std::string::npos ? 0 : separator + 1;
    return path.substr(begin, end + 1 - begin);
}

std::size_t RealVfsFile::GetSize() const {
    {
        std::scoped_lock lk{base.list_lock};
        if (reference->size && !reference->detached) {
            return *reference->size;
        }
    }
    std::scoped_lock io{reference->io};
    std::unique_lock list{base.list_lock};
    base.RefreshReference(*reference, perms, list);
    const auto file = reference->file;
    ReleaseForIo(list);
    return file ? file->GetSize() : 0;
}

bool RealVfsFile::CanOpen() const {
    std::scoped_lock io{reference->io};
    std::unique_lock list{base.list_lock};
    base.RefreshReference(*reference, perms, list);
    const auto file = reference->file;
    ReleaseForIo(list);
    return file != nullptr;
}

bool RealVfsFile::Resize(std::size_t new_size) {
    std::scoped_lock io{reference->io};
    std::unique_lock list{base.list_lock};
    reference->size.reset();
    base.RefreshReference(*reference, perms, list);
    const auto file = reference->file;
    ReleaseForIo(list);
    return file ? file->SetSize(new_size) : false;
}

VirtualDir RealVfsFile::GetContainingDirectory() const {
    std::string parent;
    {
        std::scoped_lock lk{base.list_lock};
        parent = FS::GetParentPath(reference->path);
    }
    return base.OpenDirectory(parent, perms);
}

bool RealVfsFile::IsWritable() const {
    return True(perms & OpenMode::Write);
}

bool RealVfsFile::IsReadable() const {
    return True(perms & OpenMode::Read);
}

// EglantinePS5 (boot time, EDEN_VFS_PREAD, default 1; 0 = as before): every read of every host file took the file system's
// one lock for its seek and its read, so the game's loading threads and the file service read one at a time (a game's
// whole RomFS is one host file, the NUP). A file opened only for reading is now read with pread outside the lock: the
// lock is held to open it again if the open-file cache had closed it and to take a reference to it, which keeps it open
// while it is read even if the cache closes it meanwhile (a file opened for writing, or written, reads as before).
static bool UnlockedReads() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_VFS_PREAD");
        return !(value != nullptr && value[0] == '0');
    }();
    return on;
}

std::size_t RealVfsFile::Read(u8* data, std::size_t length, std::size_t offset) const {
    const ReadTimes::Disk timed{length};
    if (UnlockedReads() && !True(perms & OpenMode::Write)) {
        std::shared_ptr<FS::IOFile> held;
        {
            std::unique_lock list{base.list_lock};
            base.RefreshReference(*reference, perms, list);
            if (!reference->file) {
                return 0;
            }
            if (!reference->wrote) {
                held = reference->file;
            }
        }
        if (held) {
            const std::size_t got = ReadAtInParallel(*held, data, length, static_cast<s64>(offset));
            if (got != SIZE_MAX) {
                return got;
            }
        }
    }
    std::scoped_lock io{reference->io};
    std::unique_lock list{base.list_lock};
    base.RefreshReference(*reference, perms, list);
    const auto file = reference->file;
    ReleaseForIo(list);
    if (!file || !file->Seek(static_cast<s64>(offset))) {
        return 0;
    }
    return file->ReadSpan(std::span{data, length});
}

std::size_t RealVfsFile::Write(const u8* data, std::size_t length, std::size_t offset) {
    std::scoped_lock io{reference->io};
    std::unique_lock list{base.list_lock};
    reference->size.reset();
    base.RefreshReference(*reference, perms, list);
    const auto file = reference->file;
    ReleaseForIo(list);
    if (!file || !file->Seek(static_cast<s64>(offset))) {
        return 0;
    }
#if defined(__PROSPERO__)
    const auto began = std::chrono::steady_clock::now();
#endif
    const auto written = file->WriteSpan(std::span{data, length});
#if defined(__PROSPERO__)
    if (eden_storage_wrote)
        eden_storage_wrote("game_files", written, 1, static_cast<unsigned long long>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - began).count()));
#endif
    // (The io lock is still held: nobody closes the file before this is noted.)
    LockAgain(list);
    reference->wrote |= written != 0;
    return written;
}

bool RealVfsFile::Flush() {
    if (!IsWritable()) {
        return true;
    }
    std::scoped_lock io{reference->io};
    std::unique_lock list{base.list_lock};
    const bool close_failed = std::exchange(reference->pending_close_error, false);
    const auto file = reference->file;
    ReleaseForIo(list);
    const bool flushed = !file || (file->Flush() && !file->HasError());
    return flushed && !close_failed;
}

bool RealVfsFile::Rename(std::string_view name) {
    std::scoped_lock io{reference->io};
    std::unique_lock list{base.list_lock};
    if (reference->detached) {
        return false;
    }
    const auto& path = reference->path;
    const auto new_path = FS::SanitizePath(FS::GetParentPath(path) + '/' + std::string(name),
                                           FS::DirectorySeparator::PlatformDefault);
    return base.RenameFile(reference.get(), path, new_path, list);
}

// TODO(DarkLordZach): MSVC would not let me combine the following two functions using 'if
// constexpr' because there is a compile error in the branch not used.

template <>
std::vector<VirtualFile> RealVfsDirectory::IterateEntries<RealVfsFile, VfsFile>() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }

    std::vector<VirtualFile> out;

    const FS::DirEntryCallable callback = [this,
                                           &out](const std::filesystem::directory_entry& entry) {
        const auto full_path_string = FS::PathToUTF8String(entry.path());

        out.emplace_back(base.OpenFileFromEntry(full_path_string, entry.file_size(), perms));

        return true;
    };

    FS::IterateDirEntries(path, callback, FS::DirEntryFilter::File);

    return out;
}

template <>
std::vector<VirtualDir> RealVfsDirectory::IterateEntries<RealVfsDirectory, VfsDirectory>() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }

    std::vector<VirtualDir> out;

    const FS::DirEntryCallable callback = [this,
                                           &out](const std::filesystem::directory_entry& entry) {
        const auto full_path_string = FS::PathToUTF8String(entry.path());

        out.emplace_back(base.OpenDirectory(full_path_string, perms));

        return true;
    };

    FS::IterateDirEntries(path, callback, FS::DirEntryFilter::Directory);

    return out;
}

RealVfsDirectory::RealVfsDirectory(RealVfsFilesystem& base_, const std::string& path_,
                                   OpenMode perms_)
    : base(base_), path(FS::RemoveTrailingSlash(path_)), parent_path(FS::GetParentPath(path)),
      path_components(FS::SplitPathComponentsCopy(path)), perms(perms_) {
    if (!FS::Exists(path) && True(perms & OpenMode::Write)) {
        void(FS::CreateDirs(path));
    }
}

RealVfsDirectory::~RealVfsDirectory() = default;

std::shared_ptr<const std::atomic_bool> RealVfsDirectory::WatchWritebackErrors() {
    auto failed = std::make_shared<std::atomic_bool>(false);
    std::scoped_lock lk{base.list_lock};
    std::erase_if(base.writeback_observers,
                  [](const auto& observer) { return observer.failed.expired(); });
    base.writeback_observers.push_back({path, failed});
    return failed;
}

VirtualFile RealVfsDirectory::GetFileRelative(std::string_view relative_path) const {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(relative_path));
    if (!FS::Exists(full_path) || FS::IsDir(full_path)
        || !IsWithinRoot(FS::SanitizePath(path), full_path)) {
        return nullptr;
    }
    return base.OpenFile(full_path, perms);
}

VirtualDir RealVfsDirectory::GetDirectoryRelative(std::string_view relative_path) const {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(relative_path));
    if (!FS::Exists(full_path) || !FS::IsDir(full_path)
        || !IsWithinRoot(FS::SanitizePath(path), full_path)) {
        return nullptr;
    }
    return base.OpenDirectory(full_path, perms);
}

VirtualFile RealVfsDirectory::GetFile(std::string_view name) const {
    return GetFileRelative(name);
}

VirtualDir RealVfsDirectory::GetSubdirectory(std::string_view name) const {
    return GetDirectoryRelative(name);
}

VirtualFile RealVfsDirectory::CreateFileRelative(std::string_view relative_path) {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(relative_path));
    if (!FS::CreateParentDirs(full_path) || !IsWithinRoot(FS::SanitizePath(path), full_path)) {
        return nullptr;
    }
    return base.CreateFile(full_path, perms);
}

VirtualDir RealVfsDirectory::CreateDirectoryRelative(std::string_view relative_path) {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(relative_path));
    return base.CreateDirectory(full_path, perms);
}

bool RealVfsDirectory::DeleteSubdirectoryRecursive(std::string_view name) {
    const auto full_path = FS::SanitizePath(this->path + '/' + std::string(name));
    return FS::RemoveDirRecursively(full_path);
}

std::vector<VirtualFile> RealVfsDirectory::GetFiles() const {
#if !defined(__PROSPERO__) // not PS5
    return IterateEntries<RealVfsFile, VfsFile>();
#else // PS5
    if (perms == OpenMode::AllowAppend) return {};
    std::error_code error;
    const auto entries = Eden::ReadNativeDirectoryMetadata(path, false, error);
    if (error) { LOG_ERROR(Common_Filesystem, "Directory enumeration failed: {}: {}", path, error.message()); return {}; }
    std::vector<VirtualFile> out;
    out.reserve(entries.size());
    for (const auto& entry : entries)
        out.push_back(base.OpenFileFromEntry(FS::PathToUTF8String(entry.path), entry.size, perms));
    return out;
#endif // PS5
}

FileTimeStampRaw RealVfsDirectory::GetFileTimeStamp(std::string_view path_) const {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(path_));
    const auto fs_path = std::filesystem::path{FS::ToU8String(full_path)};

#ifdef _WIN32
    struct _stat64 file_status;
    const auto stat_result = _wstat64(fs_path.c_str(), &file_status);
#else
    struct stat file_status;
    const auto stat_result = stat(fs_path.c_str(), &file_status);
#endif

    if (stat_result != 0) {
        return {};
    }

    return {
        .created{static_cast<u64>(file_status.st_ctime)},
        .accessed{static_cast<u64>(file_status.st_atime)},
        .modified{static_cast<u64>(file_status.st_mtime)},
    };
}

std::vector<VirtualDir> RealVfsDirectory::GetSubdirectories() const {
#if !defined(__PROSPERO__) // not PS5
    return IterateEntries<RealVfsDirectory, VfsDirectory>();
#else // PS5
    if (perms == OpenMode::AllowAppend) return {};
    std::error_code error;
    const auto entries = Eden::ReadNativeDirectoryMetadata(path, true, error);
    if (error) { LOG_ERROR(Common_Filesystem, "Directory enumeration failed: {}: {}", path, error.message()); return {}; }
    std::vector<VirtualDir> out;
    out.reserve(entries.size());
    for (const auto& entry : entries)
        out.push_back(base.OpenDirectory(FS::PathToUTF8String(entry.path), perms));
    return out;
#endif // PS5
}

bool RealVfsDirectory::IsWritable() const {
    return True(perms & OpenMode::Write);
}

bool RealVfsDirectory::IsReadable() const {
    return True(perms & OpenMode::Read);
}

std::string RealVfsDirectory::GetName() const {
    return path_components.empty() ? "" : std::string(path_components.back());
}

VirtualDir RealVfsDirectory::GetParentDirectory() const {
    if (path_components.size() <= 1) {
        return nullptr;
    }

    return base.OpenDirectory(parent_path, perms);
}

VirtualDir RealVfsDirectory::CreateSubdirectory(std::string_view name) {
    const std::string subdir_path = (path + '/').append(name);
    return base.CreateDirectory(subdir_path, perms);
}

VirtualFile RealVfsDirectory::CreateFile(std::string_view name) {
    const std::string file_path = (path + '/').append(name);
    return base.CreateFile(file_path, perms);
}

bool RealVfsDirectory::DeleteSubdirectory(std::string_view name) {
    const std::string subdir_path = (path + '/').append(name);
    return FS::RemoveDir(subdir_path);
}

bool RealVfsDirectory::DeleteFile(std::string_view name) {
    return DeleteFileWithResult(name).IsSuccess();
}

Result RealVfsDirectory::DeleteFileWithResult(std::string_view name) {
    const std::string file_path = (path + '/').append(name);
    return base.DeleteFileWithResult(file_path);
}

bool RealVfsDirectory::Rename(std::string_view name) {
    const std::string new_name = (parent_path + '/').append(name);
    return base.MoveFile(path, new_name) != nullptr;
}

std::string RealVfsDirectory::GetFullPath() const {
    auto out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

std::map<std::string, VfsEntryType, std::less<>> RealVfsDirectory::GetEntries() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }

    std::map<std::string, VfsEntryType, std::less<>> out;

    const FS::DirEntryCallable callback = [&out](const std::filesystem::directory_entry& entry) {
        const auto filename = FS::PathToUTF8String(entry.path().filename());
        out.insert_or_assign(filename,
                             entry.is_directory() ? VfsEntryType::Directory : VfsEntryType::File);
        return true;
    };

    FS::IterateDirEntries(path, callback);

    return out;
}

} // namespace FileSys
