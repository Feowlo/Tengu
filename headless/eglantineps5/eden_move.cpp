// SPDX-License-Identifier: GPL-3.0-or-later
// A game with its updates, DLC and mods moved to a USB drive or back (drive_move.h), as a long job (long_job.h). On a
// drive they are in games/, updates/, mods/ and mods-shared/ at its root, where the app finds them (drive_folders.h).
#include "eden_services.h"

#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>

#include "../disk_files.h"
#include "../drive_folders.h"
#include "../drive_move.h"
#include "../joined_games.h"
#include "../leftovers.h"
#include "../mods_pack.h"
#include "assets_dir.h"
#include "pe/core/strings.hpp"

using pe::fill;
using pe::tr;
using pe::ui::MoveItem;

namespace {
namespace Drives = Eden::DriveFolders;
constexpr double kCopyRate = 120e6, kCompareRate = 300e6; // bytes a second, until this console's are known

std::string Parent(const std::string& path) { return path.substr(0, path.find_last_of('/')); }
std::string DriveRoot(int place) { return Drives::Drives() + std::to_string(place); }
std::string GamesAt(int place) { return place < 0 ? Eden::AssetsPath("roms") : DriveRoot(place) + "/games"; }
std::string UpdatesAt(int place) { return place < 0 ? Eden::AssetsPath("updates") : DriveRoot(place) + "/updates"; }
std::string ModsAt(int place) { return place < 0 ? Eden::AssetsPath("mods") : DriveRoot(place) + "/mods"; }
bool HasName(const std::string& name) { return !name.empty() && name.find_first_of("\t\n") == std::string::npos; }

// A mod as it lies in its mods folder: "<title>/<mod>", or the folder at the root that holds it.
std::string UnitOf(const std::string& mods, const Eden::Mods::Mod& mod) {
    const std::string path = !mod.folder.empty() ? mod.folder : mod.patches.empty() ? std::string{} : mod.patches.front();
    if (!Drives::Under(mods, path)) return {};
    const std::string inside = path.substr(mods.size() + 1);
    if (mod.layout == Eden::Mods::Layout::title_folder || mod.layout == Eden::Mods::Layout::cheat_file) return inside;
    return inside.substr(0, inside.find('/'));
}
bool IsFolder(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

// One thing that goes, as the job's target keeps it: "<kind><same>\t<from>\t<to>".
struct Planned {
    MoveItem::Kind kind = MoveItem::Kind::game;
    Eden::DriveMove::Item item;
};
std::string Written(const std::vector<Planned>& all) {
    std::string out;
    for (const Planned& one : all)
        out += (out.empty() ? "" : "\t") + std::string(1, static_cast<char>('0' + static_cast<int>(one.kind))) + (one.item.overwrite ? "o" : "n") + "\t" + one.item.from + "\t" + one.item.to;
    return out;
}
std::vector<Planned> Read(const std::string& target) {
    std::vector<std::string> parts(1);
    for (const char c : target)
        if (c == '\t') parts.emplace_back();
        else parts.back().push_back(c);
    std::vector<Planned> all;
    for (std::size_t i = 0; i + 2 < parts.size(); i += 3) {
        if (parts[i].size() != 2 || parts[i][0] < '0' || parts[i][0] > '2' || parts[i + 1].find("/..") != std::string::npos || parts[i + 2].find("/..") != std::string::npos) return {};
        Planned one;
        one.kind = static_cast<MoveItem::Kind>(parts[i][0] - '0');
        // (Gone on with after a restart: the drive may have another number.)
        one.item.from = Eden::JoinedGames::OnDrive(parts[i + 1]);
        one.item.to = parts[i + 2];
        one.item.overwrite = parts[i][1] == 'o';
        one.item.tree = IsFolder(one.item.from);
        if (one.kind == MoveItem::Kind::mod) {
            one.item.from_mods = Drives::ModsOf(Eden::AssetsPath("mods"), one.item.from);
            one.item.to_mods = Drives::ModsOf(Eden::AssetsPath("mods"), one.item.to);
        }
        all.push_back(std::move(one));
    }
    return all;
}
} // namespace

std::vector<pe::ui::MovePlace> EdenServices::move_places(const std::string& file) {
    std::vector<pe::ui::MovePlace> places;
    const std::string path = game_path(file);
    // (Not from a share or an NTFS disk: those are only read.)
    if (!Drives::Under(Eden::AssetsPath("roms"), path) && Drives::RootOf(path).empty()) return places;
    for (int drive = 0; drive < 8; ++drive) {
        struct stat info {}, above {};
        const std::string root = DriveRoot(drive);
        // (A folder that is only the place for a drive is on the same disk as what is around it.)
        if (::stat(root.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || ::stat(Parent(root).c_str(), &above) != 0 || info.st_dev == above.st_dev) continue;
        if (Drives::Under(root, Eden::AssetsPath("roms"))) continue; // (the app's own folder is on it)
        places.push_back({drive, Eden::Disk::FreeBytes(root).value_or(0)});
    }
    if (!places.empty()) places.push_back({-1, Eden::Disk::FreeBytes(Eden::AssetsDir()).value_or(0)});
    return places;
}

std::vector<MoveItem> EdenServices::move_items(const std::string& file, int place) {
    std::vector<MoveItem> items;
    std::uint64_t title_id = 0;
    TitleContents contents;
    (void)Lookup(file, title_id, contents);
    std::set<std::string> given; // names this job gives
    const auto add = [&](MoveItem::Kind kind, const std::string& from, const std::string& to, const std::string& name) {
        if (from == to || !HasName(from) || !HasName(to)) return;
        MoveItem item;
        item.kind = kind;
        item.name = name;
        item.from = from;
        struct stat info {};
        const bool tree = IsFolder(from);
        if (!tree && ::stat(from.c_str(), &info) == 0) item.bytes = static_cast<std::uint64_t>(info.st_size);
        const auto taken = [&](const std::string& path) { return given.contains(path); };
        item.taken = Eden::DriveMove::Taken(to) || taken(to);
        const std::string other = item.taken ? Eden::DriveMove::FreeName(to, tree, taken) : to;
        given.insert(other);
        item.other = other.substr(other.find_last_of('/') + 1);
        items.push_back(std::move(item));
    };
    const auto leaf = [](const std::string& path) { return path.substr(path.find_last_of('/') + 1); };
    std::string game = game_path(file);
    if (file.ends_with(".dir")) game = Parent(Parent(game)); // (its exefs/main)
    const std::string to_games = GamesAt(place);
    // (One in a folder of its own on a drive stays there when that drive is asked for.)
    if (!Drives::Under(to_games, game)) add(MoveItem::Kind::game, game, to_games + "/" + leaf(game), leaf(game));
    for (const std::string& update : UpdateFiles(title_id))
        if (!Drives::Under(UpdatesAt(place), update)) add(MoveItem::Kind::update, update, UpdatesAt(place) + "/" + leaf(update), leaf(update));
    std::set<std::string> units;
    for (const Eden::Mods::Mod& mod : ModsNow(title_id)) {
        const std::string mods = Drives::ModsOf(Eden::AssetsPath("mods"), !mod.folder.empty() ? mod.folder : mod.patches.empty() ? std::string{} : mod.patches.front());
        const std::string unit = UnitOf(mods, mod);
        if (unit.empty() || mods == ModsAt(place) || !units.insert(mods + "/" + unit).second) continue;
        add(MoveItem::Kind::mod, mods + "/" + unit, ModsAt(place) + "/" + unit, leaf(unit));
    }
    return items;
}

bool EdenServices::move_game(const std::string& file, const std::string& shown, int place, const std::vector<MoveItem>& items) {
    if (!space_ || !jobs_ || jobs_->Open() || space_->State().busy || old_files(file).any()) return false;
    std::vector<Planned> all;
    for (const MoveItem& item : items) {
        Planned one;
        one.kind = item.kind;
        one.item.from = item.from;
        const std::string leaf = item.taken && item.same == MoveItem::Same::both ? item.other : item.from.substr(item.from.find_last_of('/') + 1);
        std::string to = item.kind == MoveItem::Kind::game ? GamesAt(place) : UpdatesAt(place);
        if (item.kind == MoveItem::Kind::mod) {
            const std::string inside = item.from.substr(Drives::ModsOf(Eden::AssetsPath("mods"), item.from).size() + 1);
            to = ModsAt(place) + (inside.find('/') == std::string::npos ? std::string{} : "/" + Parent(inside));
        }
        one.item.to = to + "/" + leaf;
        one.item.overwrite = item.taken && item.same == MoveItem::Same::replace;
        all.push_back(std::move(one));
    }
    // The game last: until then it is where it was, with what it has.
    std::stable_sort(all.begin(), all.end(), [](const Planned& a, const Planned& b) { return a.kind > b.kind; });
    return !all.empty() && jobs_->Ask("move", Written(all), shown);
}

std::optional<Eden::LongJob::Task> EdenServices::MoveJob(const std::string& target) {
    const std::vector<Planned> all = Read(target);
    if (all.empty()) return std::nullopt;
    const std::string drive = Drives::RootOf(all.front().item.to);
    Eden::LongJob::Task task;
    task.title = tr("Move the game");
    task.note = tr("Don't unplug the drive until this is finished.");
    task.plan = [all, drive](const std::function<bool()>& stop) {
        Eden::LongJob::Plan plan;
        std::uint64_t bytes = 0;
        std::vector<Eden::SpaceGate::Item> needs;
        bool here = false;
        for (const Planned& one : all) {
            if (stop && stop()) break;
            if (Eden::Disk::NotThere(one.item.from)) continue; // (moved before it was interrupted)
            here = true;
            const auto measured = Eden::DriveMove::Measure(one.item);
            bytes += measured.bytes;
        }
        needs.push_back({bytes, 0});
        plan.nothing = !here || (!drive.empty() && !IsFolder(drive));
        plan.why = !drive.empty() && !IsFolder(drive) ? tr("The USB drive is not plugged in.") : tr("There is nothing left to move.");
        plan.saving = bytes;
        plan.grows = drive.empty();
        plan.steps = {{drive.empty() ? "from drive" : "to drive", bytes, kCopyRate}, {drive.empty() ? "moved read" : "drive read", bytes, kCompareRate}};
        Eden::LongJob::Fit(plan, needs, Eden::SpaceGate::Free(drive.empty() ? Eden::AssetsDir() : drive), true);
        return plan;
    };
    task.run = [this, target](Eden::LongJob::Control& control) { return DoMove(target, control); };
    return task;
}

Eden::LongJob::Outcome EdenServices::DoMove(const std::string& target, Eden::LongJob::Control& control) {
    using Eden::DriveMove::Error;
    const auto files = space_->Files();
    std::vector<Planned> all = Read(target);
    std::vector<std::uint64_t> bytes(all.size());
    std::uint64_t total = 0, over = 0;
    for (std::size_t i = 0; i < all.size(); ++i)
        if (!Eden::Disk::NotThere(all[i].item.from)) total += bytes[i] = Eden::DriveMove::Measure(all[i].item).bytes;
    std::size_t moved = 0, left = 0;
    Error worst = Error::none;
    // Files are written by a helper process: the console slows down what the app itself writes, to 2 MB/s after some GB.
    const std::string to_drive = all.empty() ? std::string{} : Drives::RootOf(all.front().item.to), there = to_drive.empty() ? Eden::AssetsDir() : to_drive;
    const auto writers = std::make_unique<Eden::Disk::Writers>(Eden::Disk::WriterSetup{Eden::AppFile("page-helper.elf"), 9021, there, there, control.stop}, 1);
    std::set<std::string> emptied; // mods folders something went out of
    for (std::size_t i = 0; i < all.size() && !control.stop(); ++i) {
        const Eden::DriveMove::Item& item = all[i].item;
        if (Eden::Disk::NotThere(item.from)) continue; // (moved before it was interrupted)
        control.progress.Item(Eden::JoinedGames::NameOf(item.from));
        if (item.Mod()) Eden::Leftovers::Before(Parent(item.to_mods)); // (what a stop leaves there goes at the next start)
        Eden::DriveMove::Hooks hooks;
        hooks.stop = control.stop;
        hooks.writers = writers.get();
        hooks.progress = [&](bool comparing, std::uint64_t done, std::uint64_t) { control.progress.Set(comparing ? 1 : 0, over + std::min(done, bytes[i]), total); };
        const Error error = Eden::DriveMove::Move(item, hooks);
        over += bytes[i];
        std::fprintf(stderr, "[Tengu] move: %s\n", error == Error::none ? "done" : ("error " + std::to_string(static_cast<int>(error))).c_str());
        if (error != Error::none && error != Error::left) {
            worst = error;
            if (error == Error::no_space || error == Error::cancelled) break;
            continue;
        }
        ++moved;
        if (error == Error::left) ++left;
        const std::string was = Eden::JoinedGames::NameOf(item.from), now = Eden::JoinedGames::NameOf(item.to);
        if (all[i].kind == MoveItem::Kind::game) {
            Eden::JoinedGames::Mine().Moved(was, item.to);
            if (was != now && !item.tree) Eden::RenameRecentGame(was, now);
        } else if (item.Mod()) {
            emptied.insert(item.from_mods);
            if (was != now) RenamedMod(item.to, item.to_mods, was, now);
        }
    }
    for (const std::string& mods : emptied) (void)Eden::ModsPack::Sweep(mods);
    space_->Changed();
    std::fprintf(stderr, "[Tengu] move: %zu of %zu; written by the helper %s, by the app %s\n", moved, all.size(), writers->by_helper.Text().c_str(), writers->by_app.Text().c_str());
    if (control.stop() || worst == Error::cancelled) return {false, moved == 0 ? tr("Stopped. Nothing was changed.") : tr("Stopped. What was done stays.")};
    if (worst == Error::no_space) return {false, moved == 0 ? tr("Not enough free space. Nothing was changed.") : tr("There was not enough free space for the rest. What was done stays.")};
    if (worst == Error::name) return {false, tr("A name has a character that a USB drive can't store. That one is where it was.")};
    if (worst != Error::none) return {false, tr("Some could not be moved. They are where they were.")};
    if (left != 0) return {false, tr("It was copied, but the old one could not be deleted. Both are there now.")};
    return {true, moved == 0 ? tr("There is nothing left to move.") : tr("Moved.")};
}

// What the settings know a mod by is its name: its switch, and the game of one that names none.
void EdenServices::RenamedMod(const std::string& path, const std::string& mods, const std::string& was, const std::string& now) {
    const std::string inside = path.substr(mods.size() + 1), title = inside.substr(0, inside.find('/'));
    if (inside.find('/') != std::string::npos) {
        const std::uint64_t title_id = std::strtoull(title.c_str(), nullptr, 16);
        const std::vector<std::string> off = Eden::LoadDisabledMods(title_id);
        if (std::find(off.begin(), off.end(), was) != off.end()) (void)Eden::SaveModEnabled(title_id, now, false);
        return;
    }
    std::map<std::string, Eden::ModGame> games = Eden::LoadModGames();
    if (const auto found = games.find(was); found != games.end()) {
        games[now] = found->second;
        (void)Eden::SaveModGames(games);
        const std::vector<std::string> off = Eden::LoadDisabledMods(found->second.title_id);
        if (std::find(off.begin(), off.end(), was) != off.end()) (void)Eden::SaveModEnabled(found->second.title_id, now, false);
    }
}
