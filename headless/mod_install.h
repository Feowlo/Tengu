// SPDX-License-Identifier: GPL-3.0-or-later
// A downloaded mod's archive (mod_archive.h) made into mods of the game (mods.h): looked at, unpacked beside mods/,
// then moved into mods/<title ID>/<name>/, updated or removed there.
//
// The archive is untrusted. Its names are checked before a byte is written (no absolute paths,
// no "..", no links, bounded count and size), and only the parts of a mod are unpacked: romfs/,
// romfslite/, romfs_ext/, exefs/ and cheats/ with what stands beside them, and exefs_patches/
// (moved into exefs/). The layouts are those mods.h reads: Atmosphere's contents/<title ID>/ with
// or without atmosphere/, a title ID folder, or the parts right in a folder. Several of them (an
// archive of options) become a mod each.
//
// A source file (kSource) in a mod's folder says it was installed from here, from which file and
// version. Only such a folder is ever replaced or removed: what the player copied in stays.
#pragma once
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "content_compat.h"
#include "disk_files.h"
#include "mod_archive.h"
#include "mod_links.h"
#include "mod_source.h"
#include "mod_temp.h"
#include "mods.h"

namespace Eden::ModInstall {
namespace fs = std::filesystem;

inline constexpr std::size_t kMaxEntries = 20000;
inline constexpr std::uint64_t kMaxUnpacked = 4ull << 30;
inline constexpr std::size_t kMaxVariants = 16;
inline constexpr std::size_t kMaxDepth = 24;
using Disk::RoomFor;

enum class Error {
    none,
    bad_archive,    // not an archive, or damaged
    encrypted,      // it asks for a password
    multi_part,     // one part of an archive in several
    unsupported,    // packed in a way that cannot be read here
    unsafe,         // a name that would leave the folder, or a link
    too_large,      // more files or bytes than a mod has
    not_recognised, // no layout of a mod for this console
    not_console,    // a program for a computer
    other_game,     // every part of it is for another game
    no_space,
    cancelled,
    write, // could not be written
};

struct File {
    unsigned index = 0; // in the archive
    std::string path;   // in the mod's folder
    std::uint64_t size = 0;
};
struct Variant {
    std::string key; // the folder in the archive it comes from; "": the whole archive
    std::vector<File> files;
};
struct Plan {
    Error error = Error::none;
    std::vector<Variant> variants;
    std::uint64_t unpacked = 0;
    std::vector<std::string> patch_ids; // build IDs its code patches name (content_compat.h)
    std::vector<std::string> cheat_ids; // cheat files: 16 hex digits
};

// A name of an archive's entry as a relative path with '/', or "" when it may not be written.
inline std::string SafePath(std::string_view name) {
    if (name.empty() || name.size() > 511 || name.front() == '/' || name.front() == '\\') return {};
    std::string out, part;
    std::size_t depth = 0;
    const auto close = [&] {
        if (part.empty() || part == ".") {
            part.clear();
            return true;
        }
        if (part == ".." || part.size() > 200 || part.back() == '.' || part.back() == ' ' || ++depth > kMaxDepth)
            return false;
        out += (out.empty() ? "" : "/") + part;
        part.clear();
        return true;
    };
    for (const char c : name) {
        if (c == '/' || c == '\\') {
            if (!close()) return {};
        } else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F || c == ':') {
            return {};
        } else {
            part += c;
        }
    }
    if (!close()) return {};
    return out;
}

inline std::vector<std::string> Split(std::string_view path) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        parts.emplace_back(path.substr(start, end - start));
        start = end + 1;
    }
    return parts;
}

inline Error Told(ModArchive::Problem problem) {
    switch (problem) {
    case ModArchive::Problem::none: return Error::none;
    case ModArchive::Problem::encrypted: return Error::encrypted;
    case ModArchive::Problem::multi_part: return Error::multi_part;
    case ModArchive::Problem::unsupported: return Error::unsupported;
    default: return Error::bad_archive;
    }
}

// Where an entry goes: which variant, and its path in that mod's folder. title: the title ID its
// folders name (0: none).
struct Place {
    std::string variant, path;
    std::uint64_t title = 0;
};
inline bool PlaceOf(const std::vector<std::string>& parts, Place* place) {
    const auto lower = [&](std::size_t i) { return Mods::Lower(parts[i]); };
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        const std::string name = lower(i);
        const bool part = name == "romfs" || name == "romfslite" || name == "romfs_ext" || name == "exefs" || name == "cheats";
        const bool patches = name == "exefs_patches";
        if (!part && !patches) continue;
        // What stands above it names the loader's layout, and perhaps the title.
        std::size_t above = i;
        if (above > 0) {
            if (const std::uint64_t title = Mods::TitleOfName(parts[above - 1]); title != 0) {
                place->title = title;
                --above;
                if (above > 0 && lower(above - 1) == "contents") --above;
            }
        }
        if (above > 0 && lower(above - 1) == "atmosphere") --above;
        for (std::size_t k = 0; k < above; ++k) place->variant += (place->variant.empty() ? "" : "/") + parts[k];
        if (patches) {
            // exefs_patches/<any>/<build ID>.ips, or right in exefs_patches/.
            const std::string extension = Mods::Lower(fs::path(parts.back()).extension().string());
            if (extension != ".ips" && extension != ".pchtxt") return false;
            place->path = "exefs/" + parts.back();
            return true;
        }
        place->path = name;
        for (std::size_t k = i + 1; k < parts.size(); ++k) place->path += "/" + parts[k];
        return true;
    }
    return false;
}

// What the archive holds, for the game. Nothing is written.
inline Plan Inspect(const std::string& archive_path, std::uint64_t title_id) {
    Plan plan;
    const auto fail = [&](Error error) {
        plan.variants.clear();
        plan.error = error;
        return plan;
    };
    ModArchive::Reader reader(archive_path);
    if (reader.problem() != ModArchive::Problem::none) return fail(Told(reader.problem()));
    std::map<std::string, std::size_t> variants;
    std::map<std::string, std::vector<std::pair<File, std::string>>> extras; // beside the parts
    std::set<std::string> taken;
    bool programs = false, other_title = false;
    ModArchive::Entry entry;
    for (unsigned index = 0; reader.Next(&entry); ++index) {
        if (index >= kMaxEntries) return fail(Error::too_large);
        if (entry.folder && (entry.name == "." || entry.name == "./")) continue; // the folder packed from
        if (entry.name.size() > 511) return fail(Error::unsafe);
        const std::string path = SafePath(entry.name);
        if (path.empty() || entry.link) return fail(Error::unsafe);
        if (entry.folder) continue;
        const std::vector<std::string> parts = Split(path);
        if (parts.front() == "__MACOSX" || parts.back() == ".DS_Store" || parts.back() == "Thumbs.db") continue;
        const std::string extension = Mods::Lower(fs::path(parts.back()).extension().string());
        programs |= extension == ".exe" || extension == ".dll" || extension == ".msi" || extension == ".bat";
        Place place;
        if (!PlaceOf(parts, &place)) {
            const std::string last = Mods::Lower(parts.back());
            if (last == "memory-size.txt" || last == "works-with.txt") {
                std::string folder;
                for (std::size_t k = 0; k + 1 < parts.size(); ++k) folder += (folder.empty() ? "" : "/") + parts[k];
                extras[folder].emplace_back(File{index, last, entry.size}, last);
            }
            continue;
        }
        if (place.title != 0 && place.title != title_id) {
            other_title = true;
            continue;
        }
        auto found = variants.find(place.variant);
        if (found == variants.end()) {
            if (plan.variants.size() == kMaxVariants) return fail(Error::too_large);
            found = variants.emplace(place.variant, plan.variants.size()).first;
            plan.variants.push_back({place.variant, {}});
        }
        // One file for one place, whatever the case of its letters (the console's drives).
        if (!taken.insert(std::to_string(found->second) + "/" + Mods::Lower(place.path)).second) continue;
        plan.variants[found->second].files.push_back({index, place.path, entry.size});
        if (entry.size > kMaxUnpacked - plan.unpacked) return fail(Error::too_large);
        plan.unpacked += entry.size;
        const std::string stem = parts.back().substr(0, parts.back().find('.'));
        if (place.path.starts_with("exefs/") && (extension == ".ips" || extension == ".pchtxt")) {
            std::string id;
            if (extension == ".ips") {
                id = Compat::BuildId(stem);
            } else if (entry.size <= (1u << 20)) {
                std::string text;
                if (!reader.Read([&](const void* data, std::size_t size) {
                        text.append(static_cast<const char*>(data), size);
                        return true;
                    }))
                    return fail(Told(reader.problem()));
                id = Compat::PchtxtBuildId(text);
            }
            if (!id.empty()) plan.patch_ids.push_back(id);
        }
        if (place.path.starts_with("cheats/") && extension == ".txt" && stem.size() >= 16)
            if (const std::string id = Compat::BuildId(std::string_view(stem).substr(0, 16)); !id.empty())
                plan.cheat_ids.push_back(id.substr(0, 16));
    }
    if (reader.problem() != ModArchive::Problem::none) return fail(Told(reader.problem()));
    if (plan.variants.empty())
        return fail(other_title ? Error::other_game : programs ? Error::not_console : Error::not_recognised);
    // The files beside a variant's parts go with it.
    for (const auto& [folder, files] : extras)
        for (Variant& variant : plan.variants)
            if (folder == variant.key)
                for (const auto& [file, name] : files)
                    if (file.size <= (1u << 16)) {
                        variant.files.push_back(file);
                        plan.unpacked += file.size;
                    }
    std::sort(plan.variants.begin(), plan.variants.end(),
              [](const Variant& a, const Variant& b) { return a.key < b.key; });
    return plan;
}

// Whether its code patches and cheats name builds, and none of them is one of the game's
// (build_ids: the installed version's, as content_compat.h keeps them; empty: not known).
inline bool OtherVersion(const Plan& plan, const std::vector<std::string>& build_ids) {
    // (a collection's build_ids are all its programs': any of them will do)
    if (build_ids.empty() || (plan.patch_ids.empty() && plan.cheat_ids.empty())) return false;
    for (const std::string& id : build_ids) {
        if (std::find(plan.patch_ids.begin(), plan.patch_ids.end(), id) != plan.patch_ids.end()) return false;
        if (std::find(plan.cheat_ids.begin(), plan.cheat_ids.end(), id.substr(0, 16)) != plan.cheat_ids.end())
            return false;
    }
    return true;
}

inline bool MakeFolders(const std::string& path) {
    for (std::size_t slash = path.find('/', 1); slash != std::string::npos; slash = path.find('/', slash + 1))
        (void)::mkdir(path.substr(0, slash).c_str(), 0777);
    (void)::mkdir(path.c_str(), 0777);
    std::error_code error;
    return fs::is_directory(path, error);
}

// Unpacks the plan's files to staging/<variant number>/. progress: bytes written so far; stop
// ends it. The archive's checksum of each file is checked as it is read.
inline Error Unpack(const std::string& archive_path, const Plan& plan, const std::string& staging,
                    const std::function<bool()>& stop, const std::function<void(std::uint64_t)>& progress = {}) {
    if (!MakeFolders(staging)) return Error::write;
    if (!RoomFor(staging, plan.unpacked)) return Error::no_space;
    std::map<unsigned, std::pair<std::size_t, const File*>> wanted;
    for (std::size_t n = 0; n < plan.variants.size(); ++n)
        for (const File& file : plan.variants[n].files) wanted.emplace(file.index, std::pair{n, &file});
    ModArchive::Reader reader(archive_path);
    ModArchive::Entry entry;
    std::uint64_t done = 0;
    std::size_t written = 0;
    for (unsigned index = 0; written < wanted.size() && reader.Next(&entry); ++index) {
        if (stop()) return Error::cancelled;
        const auto found = wanted.find(index);
        if (found == wanted.end()) continue;
        const File& file = *found->second.second;
        if (entry.folder || entry.link || entry.size != file.size) return Error::bad_archive; // not what was looked at
        const std::string target = staging + "/" + std::to_string(found->second.first) + "/" + file.path;
        if (!MakeFolders(target.substr(0, target.find_last_of('/')))) return Error::write;
        std::FILE* out = std::fopen(target.c_str(), "wb");
        if (!out) return Error::write;
        bool stopped = false, failed = false;
        const bool read = reader.Read([&](const void* data, std::size_t size) {
            if (stop()) return !(stopped = true);
            if (std::fwrite(data, 1, size, out) != size) return !(failed = true);
            done += size;
            if (progress) progress(done);
            return true;
        });
        const bool closed = std::fclose(out) == 0;
        if (stopped) return Error::cancelled;
        if (failed || !closed) return Error::write;
        if (!read) return Told(reader.problem());
        ++written;
    }
    if (reader.problem() != ModArchive::Problem::none) return Told(reader.problem());
    return written == wanted.size() ? Error::none : Error::bad_archive;
}

// A mod's name as a folder of every drive can have it.
inline std::string FolderName(std::string_view name) {
    std::string out;
    for (const char c : name) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) continue;
        out += std::string_view("/\\:*?\"<>|#").find(c) != std::string_view::npos ? ' ' : c;
    }
    const auto trim = [&] {
        while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
        while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
    };
    trim();
    if (out.size() > 60) {
        std::size_t size = 60;
        while (size > 0 && (static_cast<unsigned char>(out[size]) & 0xC0) == 0x80) --size;
        out.resize(size);
        trim();
    }
    // Names that mean something else in a game's folder.
    if (out.empty()) return "Mod";
    if (Mods::TitleOfName(out) != 0 || out.starts_with("cheat_") || Mods::Lower(out) == Eden::Cheats::kDatabaseMod)
        out += " mod";
    return out;
}

struct Done {
    Error error = Error::none;
    std::vector<std::string> names; // the mods' folders, as the launcher lists them
    std::vector<std::string> added; // of those, the ones that were not there before
};
// Moves what was unpacked into the game's mods, a rename for each mod. A variant the same mod had
// installed is replaced under its name (so its switch stays); variants it no longer has are
// removed; no other folder is touched. The old ones are kept in staging until all the new ones are
// in place: a failure, or an app that ends in between (mod_temp.h Undo), leaves the mods as they
// were. staging: on the same drive as root, and outside it.
inline Done Commit(const std::string& root, std::uint64_t title_id, const std::string& staging, const Plan& plan,
                   const Source& source, std::string_view name) {
    const std::lock_guard tree(ModTemp::TreeLock());
    Done done;
    std::string title = Mods::TitleFolder(root, title_id);
    if (title.empty()) title = Mods::TitleFolderToCreate(root, title_id);
    if (!MakeFolders(title)) {
        done.error = Error::write;
        return done;
    }
    // Releases of this mod for other game versions stay beside it.
    std::map<std::string, Source> old;
    if (source.mod != 0) old = InstalledIn(root, title_id, source.mod); // (0 asks for every mod's)
    const bool others = std::any_of(old.begin(), old.end(), [&](const auto& has) { return has.second.game != source.game; });
    std::erase_if(old, [&](const auto& has) { return has.second.game != source.game; });
    const auto failed = [&] {
        done.error = Error::write;
        ModTemp::Undo(staging);
        done.names.clear();
        done.added.clear();
        return done;
    };
    for (std::size_t n = 0; n < plan.variants.size(); ++n) {
        const std::string from = staging + "/" + std::to_string(n);
        Source own = source;
        own.variant = plan.variants[n].key;
        std::string folder;
        for (const auto& [existing, was] : old)
            if (was.variant == own.variant) folder = existing;
        const bool replaces = !folder.empty();
        if (!replaces) {
            std::string label = FolderName(name);
            if (others && !source.game.empty()) label = FolderName(label.substr(0, 40) + " (for " + source.game + ")");
            if (plan.variants.size() > 1) {
                const std::string& key = own.variant;
                label = FolderName(label.substr(0, 36) + " - " +
                                   (key.empty() ? std::string{"base"} : key.substr(key.find_last_of('/') + 1)));
            }
            folder = label;
            std::error_code error;
            for (int number = 2; fs::exists(title + "/" + folder, error); ++number)
                folder = label + " (" + std::to_string(number) + ")";
        }
        if (source.mod != 0 && !WriteSource(from, own)) return failed();
        const std::string target = title + "/" + folder, aside = "old-" + std::to_string(n);
        if (!ModTemp::Note(staging, replaces ? aside : std::string{}, target, std::to_string(n))) return failed();
        ModTemp::Step("noted");
        if (replaces && std::rename(target.c_str(), (staging + "/" + aside).c_str()) != 0) return failed();
        ModTemp::Step("replacing");
        if (std::rename(from.c_str(), target.c_str()) != 0) return failed();
        ModTemp::Step("moved");
        if (replaces) old.erase(folder);
        else done.added.push_back(folder);
        done.names.push_back(folder);
    }
    // Variants the mod no longer has: out of mods/ whole, deleted with the job.
    int gone = 0;
    for (const auto& [existing, was] : old) {
        const std::string target = title + "/" + existing, aside = "gone-" + std::to_string(gone++);
        if (!ModTemp::Note(staging, aside, target) || std::rename(target.c_str(), (staging + "/" + aside).c_str()) != 0)
            return failed();
        ModTemp::Step("gone");
    }
    if (!ModTemp::Commit(staging)) return failed();
    ModTemp::Step("committed");
    return done;
}

// The one archive an archive holds and nothing else (but notes beside it): its index, or -1.
// Looked into one level, when the outer one has no mod of its own.
inline int ArchiveInside(const std::string& archive_path) {
    ModArchive::Reader reader(archive_path);
    ModArchive::Entry entry;
    int found = -1;
    for (unsigned index = 0; index < kMaxEntries && reader.Next(&entry); ++index) {
        if (entry.folder) continue;
        const std::string extension = Mods::Lower(fs::path(entry.name).extension().string());
        if (extension == ".txt" || extension == ".md" || extension == ".url" || extension == ".png" ||
            extension == ".jpg" || entry.name.starts_with("__MACOSX/"))
            continue;
        if ((extension != ".zip" && extension != ".7z" && extension != ".rar") || found >= 0 || entry.link ||
            entry.size > kMaxUnpacked)
            return -1;
        found = static_cast<int>(index);
    }
    return reader.problem() == ModArchive::Problem::none ? found : -1;
}
// The links in the link files a download holds (mod_links.h): read, never opened.
inline std::vector<ModLinks::Link> LinksInside(const std::string& archive_path) {
    std::vector<ModLinks::Link> links;
    ModArchive::Reader reader(archive_path);
    ModArchive::Entry entry;
    int files = 0;
    for (std::size_t index = 0; files < 20 && index < kMaxEntries && reader.Next(&entry); ++index) {
        if (entry.folder || entry.link || entry.size > (1u << 16) || !ModLinks::IsLinkFile(entry.name)) continue;
        ++files;
        std::string bytes;
        if (!reader.Read([&](const void* data, std::size_t size) {
                bytes.append(static_cast<const char*>(data), size);
                return true;
            }))
            break;
        ModLinks::FromFile(entry.name, bytes, links);
    }
    ModLinks::Order(links);
    return links;
}
// Writes that archive to `target`.
inline Error TakeOut(const std::string& archive_path, int wanted, const std::string& target,
                     const std::function<bool()>& stop) {
    ModArchive::Reader reader(archive_path);
    ModArchive::Entry entry;
    for (int index = 0; reader.Next(&entry); ++index) {
        if (index != wanted) continue;
        if (entry.folder || entry.link || entry.size > kMaxUnpacked) return Error::bad_archive;
        if (!RoomFor(target.substr(0, target.find_last_of('/')), entry.size)) return Error::no_space;
        std::FILE* out = std::fopen(target.c_str(), "wb");
        if (!out) return Error::write;
        bool stopped = false, failed = false;
        const bool read = reader.Read([&](const void* data, std::size_t size) {
            if (stop()) return !(stopped = true);
            if (std::fwrite(data, 1, size, out) != size) return !(failed = true);
            return true;
        });
        const bool closed = std::fclose(out) == 0;
        if (stopped) return Error::cancelled;
        if (failed || !closed) return Error::write;
        return read ? Error::none : Told(reader.problem());
    }
    return reader.problem() == ModArchive::Problem::none ? Error::bad_archive : Told(reader.problem());
}

// Removes a mod installed from here; a folder without the source file is the player's and stays.
// It leaves mods/ whole (a rename into a job), then is deleted.
inline bool RemoveIn(const std::string& root, std::uint64_t title_id, const std::string& name) {
    for (const auto& [folder, source] : InstalledIn(root, title_id))
        if (folder == name) {
            const std::string target = Mods::TitleFolder(root, title_id) + "/" + folder, job = ModTemp::NewJob(root);
            const std::lock_guard tree(ModTemp::TreeLock());
            if (job.empty() || std::rename(target.c_str(), (job + "/gone").c_str()) != 0) {
                ModTemp::EndJob(job);
                return RemoveTree(target);
            }
            ModTemp::EndJob(job);
            return true;
        }
    return false;
}
// Where it is: the app's folder or a USB drive.
inline bool Remove(const std::string& root, std::uint64_t title_id, const std::string& name) {
    for (const std::string& folder : DriveFolders::All(root, "mods"))
        if (InstalledIn(folder, title_id).contains(name)) return RemoveIn(folder, title_id, name);
    return false;
}
} // namespace Eden::ModInstall
