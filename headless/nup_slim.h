// SPDX-License-Identifier: GPL-3.0-or-later
// A .nup file without what its newest update replaces. A .nup with a base game and an update holds the files both
// have twice; the update's are the ones the game sees. Slim writes the file anew without the old copies: a base RomFS
// file the newest update holds too points at the update's data, and equal files share one copy. Only places in the
// table of contents change, the data that stays is copied as it is. The base game alone (and an older update) can no
// longer be played after it. So a file with several updates is left alone: each of them can be the one that is played.
//
// Look reads the table of contents only. Slim never writes to the original: the new file grows beside it under a name
// of ours (kPart), is read back and compared, and only then takes the original's place with a rename. Whatever ends it
// before that leaves the original as it was; the part file is deleted at the next start (leftovers.h).
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "disk_files.h"
#include "disk_writer.h"
#include "update_check/self_update_sha256.h"

namespace Eden::NupSlim {

inline constexpr std::string_view kPart = ".slim.part"; // <name>.nup.slim.part
inline constexpr std::uint64_t kWorthBytes = 256ull << 20; // less than this, or than 2 % of the file: not offered
inline constexpr std::uint32_t kNone = 0xFFFFFFFF;
inline constexpr std::uint64_t kMaxToc = 512ull << 20;
inline constexpr std::size_t kStep = 4u << 20;

// The records as they are in the file (Eglantine/src/core/file_sys/nup_container.cpp).
#pragma pack(push, 1)
struct Superblock {
    char magic[4];
    std::uint16_t header_size, header_version;
    std::uint64_t toc_offset, toc_size;
    std::uint8_t toc_sha256[32];
    std::uint64_t blob_offset, file_size;
    std::uint32_t package_count, flags;
    std::uint8_t uuid[16], reserved[32];
};
struct TocHeader {
    std::uint32_t magic, package_count;
    std::uint64_t dir_count, file_count, pool_offset, pool_size, reserved;
};
struct Package {
    std::uint64_t title_id;
    std::uint32_t root_dir, exefs_dir, romfs_dir, version;
    std::uint8_t kind, flags; // kind: 0 base, 1 update, 2 add-on
    std::uint16_t reserved;
    std::uint32_t reserved2;
    std::uint64_t meta_offset;
    std::uint32_t meta_size;
    std::uint8_t reserved3[20];
};
struct Dir {
    std::uint32_t name_offset, name_length, first_child, child_count;
    std::uint64_t reserved;
};
struct File {
    std::uint32_t name_offset, name_length;
    std::uint64_t size, extent_offset, extent_size;
    std::array<std::uint8_t, 32> sha256;
    std::uint8_t codec, codec_flags;
    std::uint16_t reserved;
    std::uint8_t reserved2[12];
};
#pragma pack(pop)
static_assert(sizeof(Superblock) == 0x80 && sizeof(TocHeader) == 0x30 && sizeof(Package) == 0x40 && sizeof(Dir) == 0x18 &&
              sizeof(File) == 0x50);

enum class Error {
    none,
    nothing,   // nothing to take out
    damaged,   // no whole .nup file
    no_space,
    cancelled,
    changed,   // the original was changed meanwhile
    read,
    write,
    different, // the new file is not the same game: thrown away
};

struct Extent {
    std::uint64_t offset = 0, size = 0;
    auto operator<=>(const Extent&) const = default;
};

using Disk::Handle;
using Disk::ReadAt;

// A file's table of contents, checked as the reader checks it (NupContainer::Toc::Parse).
struct Toc {
    Superblock super{};
    std::vector<std::uint8_t> bytes;
    TocHeader header{};
    std::vector<Package> packages;
    std::vector<Dir> dirs;
    std::vector<File> files;
    std::vector<std::uint32_t> children;

    std::size_t PackageAt(std::size_t i) const { return sizeof(TocHeader) + i * sizeof(Package); }
    std::size_t FileAt(std::size_t i) const {
        return PackageAt(packages.size()) + dirs.size() * sizeof(Dir) + i * sizeof(File);
    }
    std::string Name(std::uint32_t offset, std::uint32_t length) const {
        return {reinterpret_cast<const char*>(bytes.data()) + header.pool_offset + offset, length};
    }

    bool Load(int fd, std::uint64_t file_size) {
        if (file_size < sizeof(super) || !ReadAt(fd, &super, sizeof(super), 0)) return false;
        if (std::memcmp(super.magic, "NUP\1", 4) != 0 || super.header_size < sizeof(super) || super.flags != 0 ||
            super.file_size != file_size || super.toc_offset < sizeof(super) || super.blob_offset > file_size ||
            super.toc_offset > super.blob_offset || super.toc_size > super.blob_offset - super.toc_offset ||
            super.blob_offset % 16 != 0 || super.toc_size < sizeof(TocHeader) || super.toc_size > kMaxToc)
            return false;
        bytes.resize(super.toc_size);
        if (!ReadAt(fd, bytes.data(), bytes.size(), super.toc_offset)) return false;
        std::uint8_t digest[32];
        Digest(bytes, digest);
        if (std::memcmp(digest, super.toc_sha256, sizeof(digest)) != 0) return false;
        return Parse(file_size);
    }
    static void Digest(const std::vector<std::uint8_t>& data, std::uint8_t digest[32]) {
        self_update_sha256 hash;
        self_update_sha256_start(&hash);
        self_update_sha256_add(&hash, data.data(), data.size());
        self_update_sha256_finish(&hash, digest);
    }

private:
    template <class T> void Take(std::vector<T>& out, std::uint64_t count, std::size_t& at) {
        out.resize(count);
        if (count != 0) std::memcpy(out.data(), bytes.data() + at, count * sizeof(T));
        at += count * sizeof(T);
    }
    bool Parse(std::uint64_t file_size) {
        std::memcpy(&header, bytes.data(), sizeof(header));
        if (header.magic != 0x01434F54 || header.package_count == 0 || header.package_count != super.package_count ||
            header.dir_count > bytes.size() / sizeof(Dir) || header.file_count > bytes.size() / sizeof(File))
            return false;
        const std::uint64_t fixed = sizeof(TocHeader) + std::uint64_t{header.package_count} * sizeof(Package) +
                                    header.dir_count * sizeof(Dir) + header.file_count * sizeof(File);
        if (fixed > bytes.size() || header.pool_offset < fixed || header.pool_offset > bytes.size() ||
            header.pool_size > bytes.size() - header.pool_offset || (header.pool_offset - fixed) % 4 != 0)
            return false;
        std::size_t at = sizeof(TocHeader);
        Take(packages, header.package_count, at);
        Take(dirs, header.dir_count, at);
        Take(files, header.file_count, at);
        Take(children, (header.pool_offset - fixed) / 4, at);
        const auto folder = [&](std::uint32_t dir) { return dir == kNone || dir < dirs.size(); };
        const auto named = [&](const auto& record) {
            return std::uint64_t{record.name_offset} + record.name_length <= header.pool_size;
        };
        for (const Package& p : packages)
            if (p.kind > 2 || (p.flags & ~1) != 0 || p.root_dir >= dirs.size() || !folder(p.exefs_dir) || !folder(p.romfs_dir))
                return false;
        for (const Dir& dir : dirs)
            if (std::uint64_t{dir.first_child} + dir.child_count > children.size() || !named(dir)) return false;
        for (const File& file : files) {
            if (file.codec > 1 || file.codec_flags != 0 || !named(file)) return false;
            if (file.size == 0 ? file.extent_offset != 0 || file.extent_size != 0
                               : file.extent_size == 0 || file.extent_offset < super.blob_offset ||
                                     file.extent_offset % 16 != 0 || file.extent_offset > file_size ||
                                     file.extent_size > file_size - file.extent_offset)
                return false;
        }
        for (const std::uint32_t child : children)
            if (child >= dirs.size() + files.size()) return false;
        return NoCycles();
    }
    // No folder is inside itself, and none lies deeper than the reader takes.
    bool NoCycles() const {
        std::vector<std::uint8_t> state(dirs.size(), 0); // 1: being walked, 2: done
        for (std::uint32_t top = 0; top < dirs.size(); ++top) {
            if (state[top] != 0) continue;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> stack{{top, 0}};
            state[top] = 1;
            while (!stack.empty()) {
                auto& [dir, next] = stack.back();
                if (next == dirs[dir].child_count) {
                    state[dir] = 2;
                    stack.pop_back();
                    continue;
                }
                const std::uint32_t child = children[dirs[dir].first_child + next++];
                if (child >= dirs.size() || state[child] == 2) continue;
                if (state[child] == 1 || stack.size() >= 128) return false;
                state[child] = 1;
                stack.emplace_back(child, 0);
            }
        }
        return true;
    }
};

// The files under a folder: path -> index. `without`: a folder not entered.
inline std::map<std::string, std::uint32_t> Tree(const Toc& toc, std::uint32_t dir, std::uint32_t without = kNone) {
    std::map<std::string, std::uint32_t> out;
    if (dir == kNone) return out;
    std::vector<std::pair<std::uint32_t, std::string>> todo{{dir, {}}};
    while (!todo.empty()) {
        const auto [at, path] = std::move(todo.back());
        todo.pop_back();
        const Dir& record = toc.dirs[at];
        for (std::uint32_t i = 0; i < record.child_count; ++i) {
            const std::uint32_t child = toc.children[record.first_child + i];
            if (child < toc.dirs.size()) {
                if (child != without)
                    todo.emplace_back(child, path + toc.Name(toc.dirs[child].name_offset, toc.dirs[child].name_length) + "/");
            } else {
                const File& file = toc.files[child - toc.dirs.size()];
                out[path + toc.Name(file.name_offset, file.name_length)] = static_cast<std::uint32_t>(child - toc.dirs.size());
            }
        }
    }
    return out;
}
// The base and the update the reader puts together (FindBasePackage, FindBestUpdatePackage): the first base, and the
// newest update of all, the first of equal ones.
inline const Package* TheBase(const Toc& toc) {
    for (const Package& p : toc.packages)
        if (p.kind == 0) return &p;
    return nullptr;
}
inline const Package* TheUpdate(const Toc& toc) {
    const Package* best = nullptr;
    for (const Package& p : toc.packages)
        if (p.kind == 1 && (!best || p.version > best->version)) best = &p;
    return best;
}

// Its updates are chosen one by one (nup_container.h HoldsVersions): each of them and the base alone have to stay whole.
inline bool SeveralUpdates(const Toc& toc) {
    static constexpr char kJoined[8] = "joined1"; // nup_container.h JoinedMark
    return std::memcmp(toc.super.reserved, kJoined, sizeof(kJoined)) == 0 ||
           std::count_if(toc.packages.begin(), toc.packages.end(), [](const Package& p) { return p.kind == 1; }) > 1;
}

struct Plan {
    std::vector<std::uint32_t> source; // per file: the file whose data it takes (itself: its own)
    std::set<Extent> kept;             // the data that stays, the packages' metadata too
    std::uint64_t old_size = 0, new_size = 0;
    std::uint64_t Saving() const { return old_size > new_size ? old_size - new_size : 0; }
    bool Worth() const { return Saving() >= kWorthBytes && Saving() >= old_size / 50; }
};

inline Plan MakePlan(const Toc& toc) {
    Plan plan;
    plan.old_size = toc.super.file_size;
    plan.source.resize(toc.files.size());
    for (std::uint32_t i = 0; i < plan.source.size(); ++i) plan.source[i] = i;

    // Files of the base (and of older updates) the newest update holds too. A record that is also seen from elsewhere (the update itself, an add-on,
    // code, a second path the update does not replace) keeps its data.
    std::set<std::uint32_t> fixed;
    std::map<std::uint32_t, std::uint32_t> replaced;
    const Package *const base = TheBase(toc), *const update = TheUpdate(toc);
    for (const Package& p : toc.packages) {
        const bool old = update && update != &p && p.title_id == update->title_id && (&p == base || p.kind == 1);
        for (const auto& [path, file] : Tree(toc, p.root_dir, old ? p.romfs_dir : kNone)) fixed.insert(file);
        for (const auto& [path, file] : Tree(toc, p.exefs_dir)) fixed.insert(file);
        const auto files = Tree(toc, p.romfs_dir);
        const auto newer = old ? Tree(toc, update->romfs_dir) : std::map<std::string, std::uint32_t>{};
        for (const auto& [path, file] : files) {
            const auto found = newer.find(path);
            if (found == newer.end() || toc.files[found->second].size == 0) {
                fixed.insert(file);
            } else if (const auto [at, fresh] = replaced.try_emplace(file, found->second); !fresh && at->second != found->second) {
                fixed.insert(file);
            }
        }
    }
    for (const auto& [file, by] : replaced)
        if (!fixed.contains(file) && fixed.contains(by) && toc.files[file].size != 0) plan.source[file] = by;

    // Equal files, by the SHA-256 the file names for each (all zero: none given).
    std::map<std::tuple<std::array<std::uint8_t, 32>, std::uint64_t>, std::uint32_t> seen;
    for (std::uint32_t i = 0; i < toc.files.size(); ++i) {
        const File& file = toc.files[i];
        if (plan.source[i] != i || file.size == 0 || file.sha256 == std::array<std::uint8_t, 32>{}) continue;
        const auto [at, fresh] = seen.try_emplace({file.sha256, file.size}, i);
        if (!fresh) plan.source[i] = at->second;
    }
    for (std::uint32_t& source : plan.source)
        if (plan.source[source] != source) source = plan.source[source];

    for (std::uint32_t i = 0; i < toc.files.size(); ++i)
        if (const File& file = toc.files[plan.source[i]]; toc.files[i].size != 0)
            plan.kept.insert({file.extent_offset, file.extent_size});
    for (const Package& p : toc.packages)
        if (p.meta_size != 0 && p.meta_offset >= toc.super.blob_offset && p.meta_offset <= plan.old_size &&
            p.meta_size <= plan.old_size - p.meta_offset)
            plan.kept.insert({p.meta_offset, p.meta_size});
    plan.new_size = toc.super.blob_offset;
    for (const Extent& extent : plan.kept) plan.new_size = ((plan.new_size + 15) & ~15ull) + extent.size;
    return plan;
}

struct Found {
    Error error = Error::none;
    std::uint64_t size = 0, saving = 0;
    bool worth = false; // to be offered
};
// What could go from a file. Reads its table of contents only.
inline Found Look(const std::string& path) {
    Found found;
    const Handle in(::open(path.c_str(), O_RDONLY));
    struct stat info {};
    if (!in || ::fstat(in.get(), &info) != 0) return {Error::read};
    found.size = static_cast<std::uint64_t>(info.st_size);
    Toc toc;
    if (!toc.Load(in.get(), found.size)) return {Error::damaged, found.size};
    if (SeveralUpdates(toc)) return {Error::nothing, found.size};
    const Plan plan = MakePlan(toc);
    found.saving = plan.Saving();
    found.worth = plan.Worth();
    return found;
}

struct Watcher {
    std::function<bool()> stop;                              // true: end it
    std::function<void(std::uint64_t, std::uint64_t)> progress; // bytes done, of
    std::function<void(const char*)> step;                   // for the tests: what has just been done
    bool Stop() const { return stop && stop(); }
    void Step(const char* name) const { if (step) step(name); }
};

// What a game can see: the base with the newest update over it, and by itself every other package but the older
// updates; the code of each, and what else lies in it.
inline std::map<std::string, std::uint32_t> View(const Toc& toc) {
    std::map<std::string, std::uint32_t> view;
    const Package *const base = TheBase(toc), *const update = TheUpdate(toc);
    for (std::size_t i = 0; i < toc.packages.size(); ++i) {
        const Package& p = toc.packages[i];
        const std::string under = std::to_string(i);
        for (const auto& [path, file] : Tree(toc, p.exefs_dir)) view[under + "/exefs/" + path] = file;
        for (const auto& [path, file] : Tree(toc, p.root_dir, p.romfs_dir)) view[under + "/all/" + path] = file;
        if (p.kind == 1 && &p != update) continue;
        for (const auto& [path, file] : Tree(toc, p.romfs_dir)) view[under + "/romfs/" + path] = file;
        if (&p == base && update)
            for (const auto& [path, file] : Tree(toc, update->romfs_dir)) view[under + "/romfs/" + path] = file;
    }
    return view;
}

// The new file against the original: its table of contents, the game as it is seen, and the data byte for byte.
inline Error Compare(int from, const Toc& before, const std::string& part, const Plan& plan,
                     const std::map<Extent, std::uint64_t>& places, const Watcher& watch, std::uint64_t done,
                     std::uint64_t total) {
    const Handle in(::open(part.c_str(), O_RDONLY));
    struct stat info {};
    Toc after;
    if (!in || ::fstat(in.get(), &info) != 0 || static_cast<std::uint64_t>(info.st_size) != plan.new_size ||
        !after.Load(in.get(), plan.new_size) || after.files.size() != before.files.size() ||
        after.packages.size() != before.packages.size())
        return Error::different;
    // (old place, its new one, size)
    std::set<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>> pairs;
    for (const auto& [extent, place] : places) pairs.insert({extent.offset, place, extent.size});
    for (std::size_t i = 0; i < before.packages.size(); ++i)
        if (before.packages[i].meta_size != 0 && before.packages[i].meta_offset != 0)
            pairs.insert({before.packages[i].meta_offset, after.packages[i].meta_offset, before.packages[i].meta_size});
    const auto was = View(before), is = View(after);
    if (was.size() != is.size()) return Error::different;
    for (auto a = was.begin(), b = is.begin(); a != was.end(); ++a, ++b) {
        const File &x = before.files[a->second], &y = after.files[b->second];
        if (a->first != b->first || x.size != y.size || x.extent_size != y.extent_size || x.sha256 != y.sha256 || x.codec != y.codec)
            return Error::different;
        if (x.size != 0) pairs.insert({x.extent_offset, y.extent_offset, x.extent_size});
    }
    std::vector<char> one(kStep), two(kStep);
    for (const auto& [old_place, new_place, size] : pairs)
        for (std::uint64_t at = 0; at < size;) {
            if (watch.Stop()) return Error::cancelled;
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(kStep, size - at));
            if (!ReadAt(from, one.data(), now, old_place + at) || !ReadAt(in.get(), two.data(), now, new_place + at))
                return Error::read;
            if (std::memcmp(one.data(), two.data(), now) != 0) return Error::different;
            at += now;
            done += now;
            if (watch.progress) watch.progress(std::min(done, total), total);
        }
    return Error::none;
}

// The new file, on the disk when this returns. lost: it failed because of the helper, and may be tried without.
inline Error WritePart(int from, const Toc& toc, const Plan& plan, const std::string& part,
                       std::map<Extent, std::uint64_t>& places, const Watcher& watch, std::uint64_t total, Disk::Writers* helper,
                       bool* lost) {
    Disk::BlockWriter out(part, helper, true);
    if (!out) return Error::write;
    const auto failed = [&] { return *lost = out.lost(), Error::write; };
    std::vector<char> buffer(kStep);
    std::uint64_t done = 0, written = 0, synced = 0;
    const auto copy = [&](std::uint64_t offset, std::uint64_t size) {
        for (std::uint64_t at = 0; at < size;) {
            if (watch.Stop()) return Error::cancelled;
            const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(kStep, size - at));
            if (!ReadAt(from, buffer.data(), now, offset + at)) return Error::read;
            if (!out.Write(buffer.data(), now)) return failed();
            at += now;
            written += now;
            done += now;
            // (A little at a time: the last wait for the disk is short then, and so is a stop.)
            if (written - synced >= (256u << 20)) {
                if (!out.Sync()) return failed();
                synced = written;
            }
            if (watch.progress) watch.progress(std::min(done, total), total);
        }
        return Error::none;
    };
    if (const Error error = copy(0, toc.super.blob_offset); error != Error::none) return error;
    watch.Step("begun");
    for (const Extent& extent : plan.kept) {
        static constexpr char kZeros[16]{};
        const std::size_t gap = static_cast<std::size_t>((16 - written % 16) % 16);
        if (!out.Write(kZeros, gap)) return failed();
        written += gap;
        places[extent] = written;
        if (const Error error = copy(extent.offset, extent.size); error != Error::none) return error;
        watch.Step("copied");
    }
    if (written != plan.new_size) return Error::write;

    std::vector<std::uint8_t> table = toc.bytes;
    for (std::size_t i = 0; i < toc.files.size(); ++i) {
        if (toc.files[i].size == 0) continue;
        const File& source = toc.files[plan.source[i]];
        File record = source;
        record.name_offset = toc.files[i].name_offset;
        record.name_length = toc.files[i].name_length;
        record.extent_offset = places.at({source.extent_offset, source.extent_size});
        std::memcpy(table.data() + toc.FileAt(i), &record, sizeof(record));
    }
    for (std::size_t i = 0; i < toc.packages.size(); ++i) {
        Package record = toc.packages[i];
        const auto place = places.find({record.meta_offset, record.meta_size});
        if (record.meta_size == 0 || place == places.end()) continue;
        record.meta_offset = place->second;
        std::memcpy(table.data() + toc.PackageAt(i), &record, sizeof(record));
    }
    Superblock super = toc.super;
    super.file_size = plan.new_size;
    Toc::Digest(table, super.toc_sha256);
    if (!out.WriteAt(0, &super, sizeof(super)) || !out.WriteAt(super.toc_offset, table.data(), table.size()) || !out.Close())
        return failed();
    return Error::none;
}

// Makes the file smaller. Anything but Error::none: the original is as it was.
inline Error Slim(const std::string& path, const Watcher& watch = {}, Disk::Writers* helper = nullptr) {
    const Handle in(::open(path.c_str(), O_RDONLY));
    struct stat info {};
    if (!in || ::fstat(in.get(), &info) != 0) return Error::read;
    Toc toc;
    if (!toc.Load(in.get(), static_cast<std::uint64_t>(info.st_size))) return Error::damaged;
    if (SeveralUpdates(toc)) return Error::nothing;
    const Plan plan = MakePlan(toc);
    if (plan.Saving() == 0) return Error::nothing;
    const std::string folder = path.substr(0, path.find_last_of('/')), part = path + std::string(kPart);
    (void)::unlink(part.c_str());
    if (!Disk::RoomFor(folder, plan.new_size)) return Error::no_space;
    const std::uint64_t total = plan.new_size * 2;
    std::map<Extent, std::uint64_t> places;
    bool lost = false;
    Error error = WritePart(in.get(), toc, plan, part, places, watch, total, helper, &lost);
    if (error == Error::write && lost && !watch.Stop()) error = WritePart(in.get(), toc, plan, part, places, watch, total, helper, &lost);
    if (error == Error::none) {
        watch.Step("written");
        error = Compare(in.get(), toc, part, plan, places, watch, plan.new_size, total);
    }
    if (error == Error::none) {
        watch.Step("compared");
        // Still the file that was read (a copy over the network may have replaced it meanwhile).
        struct stat now {};
        if (watch.Stop()) error = Error::cancelled;
        else if (::stat(path.c_str(), &now) != 0 || now.st_ino != info.st_ino || now.st_size != info.st_size ||
                 now.st_mtime != info.st_mtime)
            error = Error::changed;
        else if (!Disk::Replace(part, path)) error = Error::write;
    }
    if (error != Error::none) {
        (void)::unlink(part.c_str());
        return error;
    }
    watch.Step("replaced");
    return Error::none;
}

} // namespace Eden::NupSlim
