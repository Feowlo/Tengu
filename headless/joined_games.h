// SPDX-License-Identifier: GPL-3.0-or-later
// Which .nup files were made of which files of a game (nup_join.h), for as long as the .nup is there: joined-games.txt in
// the settings folder.
//
// While those files are still there too, the game would be in the Library with both: the .nup is then the one that is
// started, and the others are not named, unless an update has come since that the .nup does not have. Once they are
// deleted, what still names them (a PS5 home screen tile, the last games) leads to the .nup.
//
// Lines: "J\t<title ID>\t<started: 0 or 1>\t<name in roms/>", then "F\t<size>\t<time>\t<path>" for each file, the base
// game's first; the path is one in the folder of the game files, unless it begins with a slash. Nothing here needs the emulator.
//
// A game on a USB drive has its .nup beside it there. The console gives a drive another number when it is plugged in again.
#pragma once
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "assets_dir.h"
#include "drive_folders.h"
#include "storage_paths.h"

namespace Eden::JoinedGames {

using DriveFolders::BehindDrive;
using DriveFolders::Drives;
// The path as it is now: on another drive number when it is not under its own. As it was when it is nowhere.
inline std::string OnDrive(const std::string& path) {
    const std::string rest = BehindDrive(path);
    if (rest.empty() || ::access(path.c_str(), F_OK) == 0) return path;
    for (char number = '0'; number <= '7'; ++number)
        if (const std::string other = Drives() + number + rest; ::access(other.c_str(), F_OK) == 0) return other;
    return path;
}
inline std::string NameOf(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }

struct File {
    std::string path;
    std::uint64_t size = 0;
    long long time = 0;
    // As it was when it was read for the .nup.
    bool Here() const {
        struct stat info {};
        return ::stat(OnDrive(path).c_str(), &info) == 0 && static_cast<std::uint64_t>(info.st_size) == size && static_cast<long long>(info.st_mtime) == time;
    }
};
struct Record {
    std::string file; // the .nup, in roms/, or beside the game it is made of on a USB drive
    std::uint64_t title = 0;
    bool started = false; // the game has shown a picture from it
    std::vector<File> files;
};

class Book {
public:
    // files: the folder with roms/ and updates/ in it.
    Book(std::string file, const std::string& files) : file_(std::move(file)), files_(files + "/"), roms_(files + "/roms") { Load(); }

    std::vector<Record> All() const {
        const std::lock_guard lock(lock_);
        return records_;
    }
    // Empty `file`: there is none.
    Record Find(const std::string& name) const {
        const std::lock_guard lock(lock_);
        const auto found = std::find_if(records_.begin(), records_.end(), [&](const Record& record) { return record.file == name; });
        return found == records_.end() ? Record{} : *found;
    }
    // On the disk when it returns true.
    bool Put(const Record& record) {
        const std::lock_guard lock(lock_);
        std::vector<Record> next = records_;
        std::erase_if(next, [&](const Record& known) { return known.file == record.file; });
        next.push_back(record);
        return Save(std::move(next));
    }
    bool Forget(const std::string& name) {
        const std::lock_guard lock(lock_);
        std::vector<Record> next = records_;
        return std::erase_if(next, [&](const Record& known) { return known.file == name; }) == 0 || Save(std::move(next));
    }
    // The .nup lies somewhere else now (its old files are gone; what they were called still leads to it: Now, TileKey).
    void Moved(const std::string& name, const std::string& to) {
        const std::lock_guard lock(lock_);
        std::vector<Record> next = records_;
        for (Record& record : next)
            if (record.file == name && !record.files.empty()) {
                record.file = NameOf(to);
                record.files.front().path = to.substr(0, to.find_last_of('/') + 1) + NameOf(record.files.front().path);
                return (void)Save(std::move(next));
            }
    }
    void Started(const std::string& name) {
        const std::lock_guard lock(lock_);
        std::vector<Record> next = records_;
        for (Record& record : next)
            if (record.file == name && !std::exchange(record.started, true)) return (void)Save(std::move(next));
    }

    // Where a record's .nup is, or would be.
    std::string Place(const Record& record) const {
        if (record.files.empty() || BehindDrive(record.files.front().path).empty()) return roms_ + "/" + record.file;
        const std::string& first = record.files.front().path;
        return OnDrive(first.substr(0, first.find_last_of('/') + 1) + record.file);
    }
    // Where a file the .nup was made of is now. One that lay beside it: on the .nup's own drive, whatever its number is.
    // (Another drive may hold files of the same names: a copy the player made.)
    std::string PathNow(const Record& record, const File& file) const {
        const auto folder = [](const std::string& path) { return path.substr(0, path.find_last_of('/') + 1); };
        if (BehindDrive(file.path).empty() || folder(file.path) != folder(record.files.front().path)) return OnDrive(file.path);
        const std::string one = Place(record);
        return ::access(one.c_str(), F_OK) == 0 ? folder(one) + NameOf(file.path) : OnDrive(file.path);
    }
    // As it was when it was read for the .nup, and there.
    bool Here(const Record& record, const File& file) const {
        struct stat info {};
        return ::stat(PathNow(record, file).c_str(), &info) == 0 && static_cast<std::uint64_t>(info.st_size) == file.size &&
               static_cast<long long>(info.st_mtime) == file.time;
    }
    // Where a file's name in the Library leads now: itself while it is there.
    std::string Now(const std::string& name) const {
        const std::lock_guard lock(lock_);
        if (records_.empty() || ::access((roms_ + "/" + name).c_str(), F_OK) == 0) return name;
        for (const Record& record : records_)
            for (const File& file : record.files)
                if (Is(file, name) && ::access(OnDrive(file.path).c_str(), F_OK) != 0 && ::access(Place(record).c_str(), F_OK) == 0) return record.file;
        return name;
    }
    std::string NowPath(const std::string& path) const {
        if (!BehindDrive(path).empty()) {
            const std::string there = OnDrive(path), name = NameOf(path);
            if (::access(there.c_str(), F_OK) == 0) return there;
            const Record record = Find(Now(name));
            return record.file.empty() || record.file == name ? path : Place(record);
        }
        return path.size() > roms_.size() + 1 && path.compare(0, roms_.size() + 1, roms_ + "/") == 0 ? roms_ + "/" + Now(path.substr(roms_.size() + 1)) : path;
    }
    // What a game's home screen tile is kept by (home_tiles.h): the name it had before it became one file.
    std::string TileKey(const std::string& name) const {
        const Record record = Find(name);
        if (record.files.empty()) return name;
        const std::string& first = record.files.front().path;
        return first.compare(0, roms_.size() + 1, roms_ + "/") == 0 ? first.substr(roms_.size() + 1) : BehindDrive(first).empty() ? name : NameOf(first);
    }

    // Of the files of one game (names in roms/) with the updates each has, the .nup that has all the others have. `folder`:
    // the updates in files of their own. Empty: none has, and which one is started is told as ever.
    struct Member {
        std::string name;
        std::vector<std::uint32_t> updates;
    };
    std::string Whole(const std::vector<Member>& members, const std::vector<std::uint32_t>& folder) const {
        const std::lock_guard lock(lock_);
        std::string found;
        std::size_t most = 0;
        for (const Member& member : members) {
            const auto record = std::find_if(records_.begin(), records_.end(), [&](const Record& known) { return known.file == member.name; });
            if (record == records_.end() || member.updates.empty() || member.updates.size() < most) continue;
            const auto has = [&](std::uint32_t update) { return std::find(member.updates.begin(), member.updates.end(), update) != member.updates.end(); };
            const bool all = std::all_of(folder.begin(), folder.end(), has) && std::all_of(members.begin(), members.end(), [&](const Member& other) {
                if (other.name == member.name) return true;
                if (!std::all_of(other.updates.begin(), other.updates.end(), has)) return false;
                return std::any_of(records_.begin(), records_.end(), [&](const Record& known) { return known.file == other.name; }) ||
                       std::any_of(record->files.begin(), record->files.end(), [&](const File& file) { return Is(file, other.name) && file.Here(); });
            });
            if (all) found = member.name, most = member.updates.size();
        }
        return found;
    }

    // Whether a file is the one the Library calls that: in roms/, or on a USB drive (a name is there once).
    bool Is(const File& file, const std::string& name) const { return file.path == roms_ + "/" + name || (!BehindDrive(file.path).empty() && NameOf(file.path) == name); }

private:
    void Load() {
        std::FILE* in = std::fopen(file_.c_str(), "rb");
        if (!in) return;
        std::string line;
        const auto take = [&] {
            unsigned long long number = 0;
            long long time = 0;
            int started = 0, at = 0;
            if (std::sscanf(line.c_str(), "J\t%llx\t%d\t%n", &number, &started, &at) == 2 && at != 0) {
                records_.push_back({line.substr(static_cast<std::size_t>(at)), number, started == 1, {}});
            } else if (std::sscanf(line.c_str(), "F\t%llu\t%lld\t%n", &number, &time, &at) == 2 && at != 0 && !records_.empty()) {
                const std::string path = line.substr(static_cast<std::size_t>(at));
                records_.back().files.push_back({path[0] == '/' ? path : files_ + path, number, time});
            }
            line.clear();
        };
        for (int c; (c = std::fgetc(in)) != EOF;)
            if (c == '\n') take();
            else line.push_back(static_cast<char>(c));
        std::fclose(in);
    }
    bool Save(std::vector<Record> next) {
        const auto plain = [](const std::string& text) { return !text.empty() && std::none_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 32; }); };
        const std::string staged = file_ + ".new";
        std::FILE* out = std::fopen(staged.c_str(), "wb");
        if (!out) return false;
        bool well = true;
        for (const Record& record : next) {
            well = well && plain(record.file) &&
                   std::fprintf(out, "J\t%016llX\t%d\t%s\n", static_cast<unsigned long long>(record.title), record.started ? 1 : 0, record.file.c_str()) > 0;
            for (const File& file : record.files) {
                const std::string path = file.path.compare(0, files_.size(), files_) == 0 ? file.path.substr(files_.size()) : file.path;
                well = well && plain(path) && std::fprintf(out, "F\t%llu\t%lld\t%s\n", static_cast<unsigned long long>(file.size), file.time, path.c_str()) > 0;
            }
        }
        well = std::fflush(out) == 0 && ::fsync(fileno(out)) == 0 && well;
        well = std::fclose(out) == 0 && well && std::rename(staged.c_str(), file_.c_str()) == 0;
        if (well) records_ = std::move(next);
        else (void)std::remove(staged.c_str());
        return well;
    }

    const std::string file_, files_, roms_;
    mutable std::mutex lock_;
    std::vector<Record> records_;
};

// The app's own. (Read once; the game's process reads it anew.)
inline Book& Mine() {
    static Book book(ConfigFile("joined-games.txt"), AssetsDir());
    return book;
}

} // namespace Eden::JoinedGames
