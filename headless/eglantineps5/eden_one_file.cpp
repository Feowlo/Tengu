// SPDX-License-Identifier: GPL-3.0-or-later
// A game and its updates as one file, as the launcher sees it: measured, made (nup_join_job.h, a job of space_saver.h),
// started instead of the files it was made of (joined_games.h), and those deleted when the player says so.
#include "eden_services.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>

#include "../disk_files.h"
#include "../joined_games.h"
#include "../metadata_bridge.h"
#include "../nup_join_job.h"
#include "assets_dir.h"
#include "pe/core/strings.hpp"

using pe::fill;
using pe::tr;

namespace {
// The game's file and those in the updates folder that hold something for it.
std::vector<std::string> FilesOfGame(const std::string& path, std::uint64_t title_id) {
    std::vector<std::string> files{path};
    (void)eden_game_addon_files(title_id, Eden::AssetsPath("updates").c_str(), Eden::AssetsPath("keys").c_str(),
                                [](void* user, const char* found) { static_cast<std::vector<std::string>*>(user)->emplace_back(found); },
                                &files);
    return files;
}
// They and what one file of them would be (metadata_bridge.h), read with the keys that are installed.
bool MeasureOneFile(const std::string& path, std::uint64_t title_id, const std::function<bool(std::uint64_t, std::uint64_t)>& step,
                    std::uint64_t* apart, std::uint64_t* joined) {
    const std::string keys = Eden::AssetsPath("keys");
    const std::vector<std::string> files = FilesOfGame(path, title_id);
    std::vector<const char*> names;
    for (const std::string& file : files) names.push_back(file.c_str());
    eden_one_file size{};
    const int done = eden_measure_one_file(names.data(), names.size(), title_id, keys.c_str(),
                                           [](void* user, uint64_t now, uint64_t total) {
                                               return (*static_cast<const std::function<bool(std::uint64_t, std::uint64_t)>*>(user))(now, total) ? 1 : 0;
                                           },
                                           const_cast<void*>(static_cast<const void*>(&step)), &size);
    *apart = size.now;
    *joined = size.packed;
    return done == 1;
}
// Made, and noted before it has its name: from then on it stands for the files it is made of (joined_games.h).
Eden::NupSlim::Error MakeOneFile(const std::string& path, std::uint64_t title_id, const std::string& to, const Eden::NupJoin::Hooks& hooks,
                                 Eden::Disk::Writers* writers) {
    return Eden::NupJoin::Make(FilesOfGame(path, title_id), title_id, Eden::AssetsPath("keys"), to, hooks, writers, [&](const Eden::NupJoin::Sources& from) {
        Eden::JoinedGames::Record record{to.substr(to.find_last_of('/') + 1), title_id, false, {}};
        for (const Eden::NupJoin::Original& file : from.files) record.files.push_back({file.path, file.size, file.time});
        return Eden::JoinedGames::Mine().Put(record);
    });
}
// What files hold (metadata_bridge.h eden_list_contents).
struct Held {
    int kind = 0;
    std::uint64_t title_id = 0;
    std::uint32_t version = 0;
};
// Nothing: one of them could not be read, so what would go with it is not known.
std::vector<Held> HeldBy(const std::vector<Eden::JoinedGames::File>& files) {
    std::vector<Held> found;
    for (const Eden::JoinedGames::File& file : files) {
        const std::size_t before = found.size();
        eden_list_contents(file.path.c_str(), Eden::AssetsPath("keys").c_str(),
                           [](void* user, const char*, int kind, uint64_t title_id, uint32_t version, const char*, const char*, uint32_t) {
                               static_cast<std::vector<Held>*>(user)->push_back({kind, title_id, version});
                           },
                           &found);
        if (found.size() == before) return {};
    }
    return found;
}
} // namespace

void EdenServices::OneFileSetup(Eden::SpaceSaver::Setup& setup) {
    setup.one_file = MeasureOneFile;
    setup.join_look = [](const std::string& path, std::uint64_t title_id, const std::function<bool()>& stop) {
        return Eden::NupJoin::Look(FilesOfGame(path, title_id), title_id, Eden::AssetsPath("keys"), stop);
    };
    setup.join = MakeOneFile;
    setup.updates_in = Eden::NupJoin::UpdatesIn;
    setup.take_out = Eden::NupJoin::TakeOut;
}

// The .nup that has all that a game's other files have (JoinedGames::Book::Whole); empty: none.
std::string EdenServices::WholeFile(std::uint64_t title_id, const std::vector<std::size_t>& members, const std::vector<pe::ui::Game>& games,
                                    const std::map<std::uint64_t, TitleContents>& contents) {
    const auto title = contents.find(title_id);
    if (title == contents.end()) return {};
    std::vector<Eden::JoinedGames::Book::Member> files;
    std::vector<std::uint32_t> folder;
    for (const std::size_t member : members) files.push_back({games[member].file, {}});
    for (const Eden::GameVersions::Installed& update : title->second.updates) {
        if (update.file.empty()) folder.push_back(update.version);
        for (auto& file : files)
            if (file.name == update.file) file.updates.push_back(update.version);
    }
    return Eden::JoinedGames::Mine().Whole(files, folder);
}

bool EdenServices::join_game(const std::string& file, const std::string& name, std::uint64_t title_id) {
    const std::string path = game_path(file);
    return space_ && (path == Eden::AssetsPath("roms/" + file) || !Eden::JoinedGames::BehindDrive(path).empty()) && space_->Join(file, name, title_id);
}
bool EdenServices::take_out_update(const std::string& file, const std::string& shown, std::uint32_t version) {
    return space_ && !old_files(file).any() && space_->TakeOut(file, shown, version);
}
std::string EdenServices::joined_game() { return space_ ? space_->Joined() : std::string{}; }

// The files a game's one file was made of, and earlier ones of its kind, that are still there as they were: only while
// the Library has that one for all of them.
std::vector<Eden::JoinedGames::File> EdenServices::OldFiles(const std::string& file, bool* started) {
    const Eden::JoinedGames::Record record = Eden::JoinedGames::Mine().Find(file);
    std::vector<Eden::JoinedGames::File> old;
    if (record.files.empty()) return old;
    {
        const std::lock_guard state(state_lock_);
        const auto title = contents_.find(record.title);
        if (title == contents_.end() || title->second.primary != file || title->second.files.size() != 1) return old;
    }
    *started = record.started;
    for (const Eden::JoinedGames::File& one : record.files)
        if (Eden::JoinedGames::Mine().Here(record, one)) old.push_back({Eden::JoinedGames::Mine().PathNow(record, one), one.size, one.time});
    for (const Eden::JoinedGames::Record& other : Eden::JoinedGames::Mine().All()) {
        struct stat info {};
        const std::string path = Eden::JoinedGames::Mine().Place(other);
        if (other.title == record.title && other.file != file && ::stat(path.c_str(), &info) == 0)
            old.push_back({path, static_cast<std::uint64_t>(info.st_size), static_cast<long long>(info.st_mtime)});
    }
    return old;
}
pe::ui::OldFiles EdenServices::old_files(const std::string& file) {
    pe::ui::OldFiles shown;
    for (const Eden::JoinedGames::File& one : OldFiles(file, &shown.started)) {
        shown.names.push_back(one.path.substr(one.path.find_last_of('/') + 1));
        shown.bytes += one.size;
    }
    struct stat info {};
    if (::stat(game_path(file).c_str(), &info) == 0) shown.one = static_cast<std::uint64_t>(info.st_size);
    return shown;
}
// The one file is looked at once more before what it was made of goes; and never the other way round without them.
bool EdenServices::delete_old_files(const std::string& file, bool the_one, std::string* message) {
    if (!space_ || !jobs_ || jobs_->Open()) return false;
    const std::lock_guard lock(bridge_);
    const auto reading = space_->Files();
    bool started = false;
    const Eden::JoinedGames::Record record = Eden::JoinedGames::Mine().Find(file);
    std::vector<Eden::JoinedGames::File> gone = OldFiles(file, &started);
    const std::string path = Eden::JoinedGames::Mine().Place(record);
    // Files on the console go only once the one that has their content is on its USB drive for good, name and all. A drive that
    // does not say so: not before the game was played from it.
    if (!the_one && !Eden::JoinedGames::BehindDrive(path).empty()) {
        const Eden::Disk::Handle one(::open(path.c_str(), O_RDONLY));
        const bool settled = one && ::fsync(one.get()) == 0 && Eden::Disk::SyncFolder(path.substr(0, path.find_last_of('/')));
        std::fprintf(stderr, "[Tengu] one file: on a drive, %s\n", settled ? "on the disk for good" : "the drive does not say whether it is on the disk");
        if (!settled && !started) {
            *message = fill(tr("The game is one file now. Start it once, then delete its old files in {0} > {1}."), {tr("Game settings"), tr("Storage")});
            return false;
        }
    }
    bool well = !gone.empty();
    if (the_one) {
        well = well && std::all_of(record.files.begin(), record.files.end(), [&](const Eden::JoinedGames::File& one) { return Eden::JoinedGames::Mine().Here(record, one); });
        gone = {{path, 0, 0}};
    } else {
        std::vector<std::uint32_t> inside;
        for (const Eden::NupJoin::Inside& update : Eden::NupJoin::UpdatesIn(path)) inside.push_back(update.version);
        const auto found = HeldBy(gone);
        well = well && !inside.empty() && !found.empty() && std::all_of(found.begin(), found.end(), [&](const Held& item) {
            return item.kind == EDEN_CONTENT_BASE ? item.title_id == record.title :
                   item.kind == EDEN_CONTENT_UPDATE && std::find(inside.begin(), inside.end(), item.version) != inside.end();
        });
    }
    std::uint64_t bytes = 0;
    int deleted = 0;
    for (const Eden::JoinedGames::File& one : gone) {
        struct stat info {};
        const std::string name = one.path.substr(one.path.find_last_of('/') + 1);
        if (!well || ::stat(one.path.c_str(), &info) != 0 || std::remove(one.path.c_str()) != 0) {
            *message = fill(tr("Could not delete {0}."), {name});
            well = false;
            break;
        }
        ++deleted;
        bytes += static_cast<std::uint64_t>(info.st_size);
        // The last games follow it.
        if (Eden::JoinedGames::Mine().Is(one, name))
            Eden::RenameRecentGame(name, the_one ? Eden::JoinedGames::Mine().TileKey(file) : file);
    }
    if (the_one && well) (void)Eden::JoinedGames::Mine().Forget(file);
    Eden::Remote::Changed(); // the Library reads its list again
    if (well)
        *message = fill(deleted == 1 ? tr("Deleted 1 file ({0}). Save data and settings are kept.") : tr("Deleted {1} files ({0}). Save data and settings are kept."),
                        {pe::ui::space_text(bytes), std::to_string(deleted)});
    return well;
}
// What the player has for one of a game's updates: versions that start it, mods that fit no other.
pe::ui::UpdateUses EdenServices::update_uses(const std::string& file, std::uint32_t version) {
    pe::ui::UpdateUses uses;
    const auto add = [](std::string& to, const std::string& name) { to += (to.empty() ? "" : ", ") + name; };
    for (const pe::ui::GameVersion& one : game_versions(file).list)
        if (one.update == version) add(uses.versions, one.name);
    std::uint64_t title_id = 0;
    TitleContents contents;
    if (!Lookup(file, title_id, contents)) return uses;
    const Eden::Compat::Facts facts = FactsOf(title_id, contents);
    for (const Eden::Compat::ModFacts& mod : facts.mods)
        if (const Eden::Compat::ModFit fit = Eden::Compat::FitOf(facts, mod, version); fit.fits.size() == 1 && fit.fits.front() == version) add(uses.mods, mod.name);
    return uses;
}
