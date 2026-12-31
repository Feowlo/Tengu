// SPDX-License-Identifier: GPL-3.0-or-later
// See file_checker.h.
#include "file_checker.h"

#include <sched.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <utility>

#include "../mod_temp.h"
#include "../track_objects.h"
#include "pe/core/strings.hpp"

namespace Eden {
namespace {

using pe::fill;
using pe::tr;
using Verdict = WholeFile::State;
using Entries = std::vector<const ModsPack::Entry*>;

constexpr int kVersion = 1;            // of the rules: another one, and everything is looked at again
constexpr std::time_t kFresh = 5 * 60; // a file written this lately may still be on its way
constexpr std::uint64_t kMostTrack = 16u << 20;
constexpr const char* kTableName = "objflow.byaml";

void BelowAll() {
#if defined(PS5_NATIVE)
    int policy = 0;
    sched_param param{};
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
        param.sched_priority = 767;
        pthread_setschedparam(pthread_self(), policy, &param);
    }
#endif
}

std::string SumOf(const void* data, std::size_t size) {
    unsigned char digest[32];
    char text[65];
    self_update_sha256 hash;
    self_update_sha256_start(&hash);
    self_update_sha256_add(&hash, data, size);
    self_update_sha256_finish(&hash, digest);
    self_update_sha256_hex(digest, text);
    return text;
}
std::string NameOf(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }
std::string FolderOf(const std::string& path) { return path.substr(0, std::min(path.find_last_of('/'), path.size())); }
bool Plain(const std::string& text) { return text.find_first_of("\t\r\n") == std::string::npos; } // can be kept in a line

std::vector<std::string> Fields(const std::string& line) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at <= line.size();) {
        const std::size_t end = std::min(line.find('\t', at), line.size());
        out.push_back(line.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

// All of a file of a mod; nothing when it is too large for what is wanted of it, or cannot be read.
std::optional<Byaml::Bytes> All(const ModsPack::Entry& entry) {
    const ModsPack::Content content(entry);
    if (!content || content.size() == 0 || content.size() > kMostTrack) return std::nullopt;
    Byaml::Bytes bytes(static_cast<std::size_t>(content.size()));
    return content.Read(bytes.data(), bytes.size(), 0) ? std::optional(std::move(bytes)) : std::nullopt;
}
std::optional<Byaml::Bytes> All(const std::string& path) {
    ModsPack::Entry entry;
    entry.folder = FolderOf(path);
    entry.file = NameOf(path);
    return All(entry);
}
// A new file, on the disk and read back.
bool Make(const std::string& path, const Byaml::Bytes& bytes) {
    Disk::BlockWriter out(path, nullptr);
    return out && out.Write(bytes.data(), bytes.size()) && out.Close() && All(path) == bytes;
}

// ---- the rules: a file each. A new one goes here, and kVersion up by one. (What takes all of a game's tracks
// together, and can be mended, is Tracks below.) ----

struct Rule {
    bool mods; // for a mod's files; else for games, updates and DLC
    Verdict (*look)(const std::string& path, const ModsPack::Entry* entry, bool sums, const std::function<bool()>& stop,
                  const std::function<void(std::uint64_t)>& passed);
};
Verdict LookAtModFile(const std::string&, const ModsPack::Entry* entry, bool sums, const std::function<bool()>& stop,
                    const std::function<void(std::uint64_t)>& passed) {
    if (!entry->sum.empty() && entry->held == 0) return Verdict::damaged; // (what it shares with other mods is gone)
    const ModsPack::Content content(*entry);
    struct stat info {};
    if (!content) return entry->packed && ::stat((entry->sum.empty() ? entry->Path() : entry->shared).c_str(), &info) == 0 ? Verdict::damaged : Verdict::unread;
    const WholeFile::Source from{content.size(),
                                 [&](void* data, std::size_t size, std::uint64_t offset) { return content.Read(data, size, offset); }, stop, passed};
    const Verdict state = WholeFile::Content(from, Mods::Lower(entry->real));
    if (state != Verdict::good || !sums || !entry->packed) return state == Verdict::unread && entry->packed ? Verdict::damaged : state;
    // (Each piece of a compressed file has its checksum.)
    const Verdict pieces = WholeFile::detail::Each(from, 0, from.size, [](const unsigned char*, std::size_t) { return true; });
    return pieces == Verdict::unread ? Verdict::damaged : pieces;
}
Verdict LookAtPackage(const std::string& path, const ModsPack::Entry*, bool sums, const std::function<bool()>& stop,
                    const std::function<void(std::uint64_t)>& passed) {
    return WholeFile::Container(path, sums, stop, passed);
}
constexpr Rule kRules[] = {{true, LookAtModFile}, {false, LookAtPackage}};

// Games, updates and DLC in a folder, to any depth.
void Packages(const std::string& folder, std::vector<std::string>& out, const std::function<bool()>& stop, int depth = 0) {
    for (const auto& entry : Mods::ListFolder(folder)) {
        if (stop()) return;
        const std::string path = entry.path().string();
        if (Mods::IsFolder(entry)) {
            if (depth < 8) Packages(path, out, stop, depth + 1);
        } else if (Package::ByName(path) != Package::Kind::none && !entry.path().filename().string().starts_with(".")) {
            out.push_back(path);
        }
    }
}

// "a, b, c (+4)"
std::string Several(const std::vector<std::string>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size() && i < 4; ++i) out += (i ? ", " : "") + names[i];
    return names.size() > 4 ? out + " (+" + std::to_string(names.size() - 4) + ")" : out;
}

} // namespace

FileChecker::FileChecker(Setup setup)
    : setup_([&] {
          if (!setup.told) setup.told = std::make_shared<std::set<std::string>>();
          return std::move(setup);
      }()), automatic_(setup_.automatic), crashed_(setup_.crashed) {
    state_.offered = true;
    state_.automatic = automatic_;
}

FileChecker::~FileChecker() {
    quit_ = true;
    {
        const std::lock_guard lock(lock_);
    }
    wake_.notify_all();
    if (thread_) pthread_join(*thread_, nullptr);
}

void FileChecker::Start() {
    if (thread_) return wake_.notify_all();
    pthread_attr_t attributes;
    pthread_t thread{};
    if (pthread_attr_init(&attributes) != 0) return;
    if (pthread_attr_setstacksize(&attributes, 2u << 20) == 0 &&
        pthread_create(&thread, &attributes, [](void* self) -> void* {
            static_cast<FileChecker*>(self)->Run();
            return nullptr;
        }, this) == 0)
        thread_ = thread;
    pthread_attr_destroy(&attributes);
}

void FileChecker::Say() { ++revision_; }

void FileChecker::Look() {
    const std::lock_guard lock(lock_);
    if (!automatic_) return;
    wanted_ = true;
    Start();
}
void FileChecker::CheckNow() {
    const std::lock_guard lock(lock_);
    if (state_.running) return;
    wanted_ = now_ = true;
    state_.running = true;
    state_.percent = 0;
    Start();
    Say();
}
void FileChecker::Automatic(bool on) {
    const std::lock_guard lock(lock_);
    automatic_ = state_.automatic = on;
    if (on) wanted_ = true, Start();
    else if (!now_) wanted_ = false;
    Say();
}
void FileChecker::Fix(const std::vector<std::string>& keys) {
    const std::lock_guard lock(lock_);
    asks_.push_back({keys});
    asked_ = true;
    Start();
}
void FileChecker::Told(const std::vector<std::string>& keys, bool never) {
    const std::lock_guard lock(lock_);
    for (const std::string& key : keys) {
        setup_.told->insert(key);
        if (never) muted_.insert(key), unsaved_ = true;
    }
    if (never) {
        asks_.push_back({}); // (to be kept)
        asked_ = true;
        Start();
    }
    Say();
}

pe::ui::FileCheck FileChecker::State() const {
    const std::lock_guard lock(lock_);
    pe::ui::FileCheck out = state_;
    for (const Fault& fault : faults_) {
        out.faults.push_back(fault.shown);
        // (All of them at once: when the check is over.)
        out.faults.back().tell = state_.checked && !state_.running && !muted_.contains(fault.shown.key) &&
                                 !setup_.told->contains(fault.shown.key);
    }
    return out;
}

void FileChecker::Run() {
    BelowAll();
    {
        std::unique_lock lock(lock_);
        wake_.wait_for(lock, std::chrono::milliseconds(setup_.delay), [this] { return quit_ || now_ || asked_; });
    }
    if (quit_) return;
    if (setup_.before) setup_.before();
    for (;;) {
        {
            std::unique_lock lock(lock_);
            wake_.wait(lock, [this] { return quit_ || asked_ || wanted_; });
        }
        if (!Turn()) return;
        {
            const std::lock_guard lock(lock_);
            if (!std::exchange(wanted_, false)) continue;
            state_.running = true;
            state_.percent = 0;
            Say();
        }
        again_.clear();
        bool over = false;
        try {
            while (!over && Turn()) over = Pass();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[Tengu] check: %s\n", error.what());
            over = !quit_;
        }
        if (loaded_) Save();
        if (!over) return;
        const std::lock_guard lock(lock_);
        state_.running = now_ = wanted_; // (asked for once more meanwhile)
        state_.checked = true;
        state_.percent = 100;
        Say();
    }
}

bool FileChecker::Turn() {
    if (!loaded_ && !quit_) Load(), unsaved_ = crashed_.has_value();
    while (!quit_) {
        if (setup_.busy && setup_.busy()) {
            std::unique_lock lock(lock_);
            wake_.wait_for(lock, std::chrono::milliseconds(300), [this] { return quit_.load(); });
            continue;
        }
        Ask ask;
        {
            const std::lock_guard lock(lock_);
            asked_ = !asks_.empty();
            if (asks_.empty()) return true;
            ask = std::move(asks_.front());
            asks_.pop_front();
            asked_ = !asks_.empty();
        }
        Answer(ask);
        Save();
    }
    return false;
}

// ---- looking ----

bool FileChecker::Pass() {
    const auto stop = [this] { return Stopping(); };
    ModsPack::Watcher watch;
    watch.stop = stop;
    // Every mod, once, with its game.
    std::map<std::string, Owner> owners;
    const Mods::Index index = setup_.all_mods();
    const auto assigned = Mods::Assigned();
    const auto add = [&](const Mods::Mod& mod, std::uint64_t title) {
        if (mod.layout != Mods::Layout::cheat_file && !mod.folder.empty()) owners.try_emplace(mod.folder, Owner{mod.name, title});
    };
    for (const auto& [title, mods] : index.titled)
        for (const Mods::Mod& mod : mods) add(mod, title);
    for (const Mods::Mod& mod : index.loose) {
        const auto game = assigned.find(mod.name);
        add(mod, game == assigned.end() ? 0 : game->second.title_id);
    }
    const std::optional<Crashed> crashed = crashed_;
    std::vector<std::string> packages, first;
    if (crashed) {
        first = setup_.game_files ? setup_.game_files(*crashed) : std::vector<std::string>{};
        for (const Mods::Mod& mod : setup_.used_mods ? setup_.used_mods(crashed->title) : std::vector<Mods::Mod>{})
            if (const auto owner = owners.find(mod.folder); owner != owners.end()) owner->second.crashed = true;
    }
    Packages(setup_.roms, packages, stop);
    Packages(setup_.updates, packages, stop);
    std::vector<std::string> folders;
    for (const auto& [folder, owner] : owners) folders.push_back(folder);
    const std::vector<ModsPack::Entry> entries = ModsPack::List(setup_.mods, folders, watch);
    if (stop()) return false;

    std::vector<Item> items;
    const auto package = [&](const std::string& path, bool sums) {
        struct stat info {};
        if (::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode))
            items.push_back({path, {}, NameOf(path), nullptr, static_cast<std::uint64_t>(info.st_size), static_cast<long long>(info.st_mtime), sums});
    };
    for (const std::string& path : first)
        if (Package::ByName(path) != Package::Kind::none) package(path, true);
    for (const std::string& path : packages)
        if (std::find(first.begin(), first.end(), path) == first.end()) package(path, false);
    std::map<std::string, std::pair<std::uint64_t, long long>> shared;
    for (const ModsPack::Entry& entry : entries) {
        if (entry.stale) continue;
        Item item{entry.Path(), folders[entry.mod], entry.real, &entry, entry.stored, entry.time, owners.at(folders[entry.mod]).crashed};
        if (!entry.sum.empty() && entry.held != 0) {
            const auto [at, fresh] = shared.try_emplace(entry.shared, entry.held, 0);
            if (struct stat info {}; fresh && ::stat(entry.shared.c_str(), &info) == 0) at->second.second = static_cast<long long>(info.st_mtime);
            item.path = entry.shared;
            item.size = at->second.first;
            item.time = at->second.second;
        }
        items.push_back(std::move(item));
    }
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.sums > b.sums; });

    // One after the other; what is known and unchanged is not opened.
    const std::time_t today = std::time(nullptr);
    std::uint64_t total = 1, done = 0;
    const auto fresh = [&](const Item& item) { return item.time > today - kFresh && item.time <= today; };
    const auto known = [&](const Item& item) {
        const auto found = known_.find(item.path);
        return found != known_.end() && found->second.size == static_cast<long long>(item.size) && found->second.time == item.time &&
               (!item.sums || again_.contains(item.path)) && !(item.entry && !item.entry->sum.empty() && item.entry->held == 0);
    };
    for (const Item& item : items) total += known(item) ? 0 : item.size + 1;
    auto saved = std::chrono::steady_clock::now();
    std::vector<const Item*> bad;
    for (const Item& item : items) {
        if (stop()) return false;
        if (!known(item)) {
            if (fresh(item)) continue; // (the next time)
            std::uint64_t read = 0;
            const auto passed = [&](std::uint64_t bytes) {
                read += bytes;
                const int percent = static_cast<int>(std::min(done + std::min(read, item.size), total) * 99 / total);
                const std::lock_guard lock(lock_);
                if (state_.percent != percent) state_.percent = percent, Say();
            };
            Verdict state = Verdict::good;
            for (const Rule& rule : kRules)
                if (rule.mods == (item.entry != nullptr) && state == Verdict::good) state = rule.look(item.path, item.entry, item.sums, stop, passed);
            if (state == Verdict::stopped) return false;
            done += item.size + 1;
            if (state == Verdict::unread) continue;
            again_.insert(item.path);
            unsaved_ = true;
            known_[item.path] = {static_cast<long long>(item.size), item.time, state == Verdict::damaged, item.sums};
            if (state == Verdict::damaged) std::fprintf(stderr, "[Tengu] check: a file of %llu bytes is damaged\n", static_cast<unsigned long long>(item.size));
            if (const auto now = std::chrono::steady_clock::now(); now - saved > std::chrono::seconds(30)) Save(), saved = now;
        }
        if (known_[item.path].damaged) bad.push_back(&item);
    }
    // (Another time those of the crash are like any other.)
    if (crashed) crashed_.reset(), unsaved_ = true;

    std::vector<Fault> faults;
    std::map<std::string, std::vector<std::string>> of_mods;
    for (const Item* const item : bad) {
        if (item->entry) {
            of_mods[item->mod].push_back(item->name);
            continue;
        }
        Fault fault;
        fault.shown.key = "file " + item->path;
        fault.shown.name = item->name;
        fault.shown.what = tr("This file is cut off or damaged.");
        fault.shown.effect = tr("The game may not start, or it may crash. Copy the file to the console again.");
        faults.push_back(std::move(fault));
    }
    const auto of_mod = [&](const std::string& folder, const char* kind, const std::vector<std::string>& names) {
        const Owner& owner = owners.at(folder);
        std::string all;
        for (const std::string& name : names) all += name + "\n";
        Fault fault;
        fault.shown.key = std::string(kind) + " " + folder + " " + SumOf(all.data(), all.size()).substr(0, 16);
        fault.shown.name = owner.name;
        fault.shown.game = GameName(owner.title);
        return fault;
    };
    for (const auto& [folder, names] : of_mods) {
        Fault fault = of_mod(folder, "mod", names);
        fault.shown.what = fill(tr("Files of this mod are cut off or damaged: {0}"), {Several(names)});
        fault.shown.effect = tr("The game may crash with this mod. Copy the mod to the console again.");
        faults.push_back(std::move(fault));
    }

    // The tracks of each game's mods, together.
    std::map<std::uint64_t, Entries> tracks;
    for (const ModsPack::Entry& entry : entries)
        if (const std::uint64_t title = owners.at(folders[entry.mod]).title; title != 0 && !entry.stale)
            if (const std::string name = Mods::Lower(entry.real); Tracks::IsTrack(name) || name == kTableName) tracks[title].push_back(&entry);
    std::map<std::string, std::vector<Part>> to_mend;
    for (const auto& [title, files] : tracks) {
        std::vector<Part> parts;
        if (!LookAtTracks(title, files, folders, parts)) return false;
        for (Part& part : parts) to_mend[part.folder].push_back(std::move(part));
    }
    for (auto& [folder, parts] : to_mend) {
        std::vector<std::string> names, shown;
        for (const Part& part : parts) {
            std::string objects;
            for (const std::string& name : part.names) objects += (objects.empty() ? "" : ", ") + name;
            shown.push_back(NameOf(part.entry.folder)); // (the objects: in the kept results)
            names.push_back(part.entry.folder + "/" + part.entry.real + objects);
        }
        Fault fault = of_mod(folder, "track", names);
        fault.shown.what = fill(tr("Tracks of this mod use objects that they do not load: {0}"), {Several(shown)});
        fault.shown.effect = tr("The game may crash on them.");
        fault.shown.fixable = true;
        fault.parts = std::move(parts);
        faults.push_back(std::move(fault));
    }
    if (stop()) return false;
    // Files that are gone are forgotten.
    std::set<std::string> there;
    for (const Item& item : items) there.insert(item.path);
    if (std::erase_if(known_, [&](const auto& one) { return !there.contains(one.first); }) != 0) unsaved_ = true;
    std::fprintf(stderr, "[Tengu] check: %zu files, %zu of them read, %zu faults\n", items.size(), again_.size(), faults.size());
    const std::lock_guard lock(lock_);
    faults_ = std::move(faults);
    return true;
}

// The tracks that lack an object (track_objects.h). False: stopped.
bool FileChecker::LookAtTracks(std::uint64_t title, const Entries& files, const std::vector<std::string>& folders, std::vector<Part>& parts) {
    std::string from = std::to_string(kVersion);
    Entries those, tables;
    for (const ModsPack::Entry* const entry : files) {
        from += "\n" + entry->Path() + " " + std::to_string(entry->size) + " " + std::to_string(entry->time);
        (Tracks::IsTrack(Mods::Lower(entry->real)) ? those : tables).push_back(entry);
    }
    from = SumOf(from.data(), from.size());
    Found& found = tracks_[title];
    if (found.from != from) {
        std::vector<Eden::Tracks::Track> tracks;
        Entries read;
        for (const ModsPack::Entry* const entry : those) {
            if (Stopping()) return false;
            auto bytes = All(*entry);
            auto track = bytes ? Eden::Tracks::Read(Byaml::File(std::move(*bytes)), Mods::Lower(NameOf(entry->folder))) : std::nullopt;
            if (!track) continue;
            tracks.push_back(std::move(*track));
            read.push_back(entry);
        }
        std::vector<Eden::Tracks::Missing> missing = Eden::Tracks::Suspects(tracks);
        if (!missing.empty() || tracks.size() >= Eden::Tracks::kFewest) {
            const auto table = [](std::optional<Byaml::Bytes> bytes) { return bytes ? Eden::Tracks::ReadTable(Byaml::File(std::move(*bytes))) : std::nullopt; };
            std::map<std::size_t, std::optional<Eden::Tracks::Table>> own; // by mod
            for (const ModsPack::Entry* const entry : tables) own[entry->mod] = table(All(*entry));
            if (Stopping()) return false;
            const auto game = table(setup_.table ? setup_.table(title, [this] { return Stopping(); }) : std::nullopt);
            if (Stopping()) return false;
            const auto of = [&](std::size_t track) -> const Eden::Tracks::Table* {
                if (const auto at = own.find(read[track]->mod); at != own.end() && at->second) return &*at->second;
                return game ? &*game : nullptr;
            };
            missing = Eden::Tracks::Certain(tracks, std::move(missing), of);
            for (Eden::Tracks::Missing& more : Eden::Tracks::ByTable(tracks, of))
                if (std::none_of(missing.begin(), missing.end(), [&](const auto& one) { return one.track == more.track && one.name == more.name; }))
                    missing.push_back(std::move(more));
            std::fprintf(stderr, "[Tengu] check: %zu tracks, %zu objects that are not loaded; the game's table was %s\n", tracks.size(), missing.size(),
                         game ? "read" : "not read");
        }
        found = {from, {}};
        unsaved_ = true;
        for (const Eden::Tracks::Missing& one : missing)
            if (Plain(one.name)) found.lines.push_back(read[one.track]->Path() + "\t" + std::to_string(one.number) + "\t" + one.name);
    }
    for (const std::string& line : found.lines) {
        const std::vector<std::string> fields = Fields(line);
        const auto entry = std::find_if(those.begin(), those.end(), [&](const ModsPack::Entry* one) { return one->Path() == fields.front(); });
        if (fields.size() != 3 || entry == those.end()) continue;
        auto part = std::find_if(parts.begin(), parts.end(), [&](const Part& one) { return one.entry.Path() == fields[0]; });
        if (part == parts.end()) part = parts.insert(parts.end(), Part{**entry, folders[(*entry)->mod], {}, {}});
        part->names.push_back(fields[2]);
        const auto number = static_cast<std::uint32_t>(std::strtoul(fields[1].c_str(), nullptr, 10));
        if (std::find(part->numbers.begin(), part->numbers.end(), number) == part->numbers.end()) part->numbers.push_back(number);
    }
    return true;
}

// ---- mending ----

void FileChecker::Answer(const Ask& ask) {
    if (ask.keys.empty()) return;
    std::vector<Fault> chosen;
    {
        const std::lock_guard lock(lock_);
        for (const Fault& fault : faults_)
            if (std::find(ask.keys.begin(), ask.keys.end(), fault.shown.key) != ask.keys.end()) chosen.push_back(fault);
    }
    std::size_t done = 0, failed = 0;
    {
        std::unique_lock<std::mutex> files;
        while (setup_.files && !quit_ && !(files = setup_.files()).owns_lock()) {
            std::unique_lock lock(lock_);
            wake_.wait_for(lock, std::chrono::milliseconds(100), [this] { return quit_.load(); });
        }
        if (quit_) return;
        for (const Fault& fault : chosen)
            for (const Part& part : fault.parts) ++(Mend(part) ? done : failed);
    }
    if (done != 0 && setup_.changed) setup_.changed();
    std::fprintf(stderr, "[Tengu] check: mended: %zu files, %zu could not be changed\n", done, failed);
    std::vector<std::string> names;
    for (const Fault& fault : chosen)
        if (!fault.parts.empty()) names.push_back(fault.shown.name);
    const std::lock_guard lock(lock_);
    state_.well = failed == 0 && done != 0;
    state_.message = !state_.well ? tr("Some files could not be changed. They are as they were.") :
                                      fill(tr("Fixed: {0}"), {Several(names)});
    ++state_.answered;
    wanted_ = now_ = state_.running = true; // (what is left is looked at again)
    state_.percent = 0;
    Say();
}

bool FileChecker::Replace(const ModsPack::Entry& entry, const Byaml::Bytes& now) {
    const std::string job = ModTemp::NewJob(DriveFolders::ModsOf(setup_.mods, entry.folder));
    if (job.empty()) return false;
    const std::string made = job + "/file-0", target = entry.folder + "/" + entry.real;
    bool well = Disk::RoomFor(job, now.size()) && Make(made, now);
    if (well) {
        const std::lock_guard tree(ModTemp::TreeLock());
        ModsPack::Entry still;
        struct stat info {};
        well = ModsPack::detail::Describe(entry.Path(), still) && still.SameFile(entry) && still.stored == entry.stored && still.time == entry.time &&
               (entry.file == entry.real || ::stat(target.c_str(), &info) != 0) && std::rename(made.c_str(), target.c_str()) == 0;
        if (well) {
            Disk::SyncFolder(entry.folder);
            if (entry.file != entry.real) (void)::unlink(entry.Path().c_str()); // (the compressed one; a shared one stays)
        }
    }
    ModTemp::EndJob(job);
    return well;
}

bool FileChecker::Mend(const Part& part) {
    const auto before = All(part.entry);
    if (!before) return false;
    const Byaml::Bytes after = Eden::Tracks::Mended(Byaml::File(*before), part.names, part.numbers);
    if (after.empty()) return false;
    return Replace(part.entry, after);
}

// ---- what is kept ----
//
//   tengu check <version>
//   file <size> <time> <0 whole, 1 damaged><0, 1 with its checksums> <path>
//   tracks <title> <from>        and its lines:   track <path> <number> <name>
//   muted <key>, crashed <title> <file>

void FileChecker::Load() {
    loaded_ = true;
    std::FILE* in = std::fopen(setup_.kept.c_str(), "rb");
    if (!in) return;
    std::set<std::string> muted;
    bool same = false; // made by these rules
    Found* found = nullptr;
    std::string line;
    const auto take = [&] {
        const std::vector<std::string> field = Fields(line);
        const std::string& kind = field[0];
        if (kind == "tengu check") same = field.size() == 2 && field[1] == std::to_string(kVersion);
        else if (kind == "file" && field.size() == 5 && field[3].size() == 2 && same)
            known_[field[4]] = {std::atoll(field[1].c_str()), std::atoll(field[2].c_str()), field[3][0] == '1', field[3][1] == '1'};
        else if (kind == "tracks" && field.size() == 3 && same)
            *(found = &tracks_[std::strtoull(field[1].c_str(), nullptr, 16)]) = {field[2], {}};
        else if (kind == "track" && field.size() == 4 && found) found->lines.push_back(line.substr(6));
        else if (kind == "muted" && field.size() == 2) muted.insert(field[1]);
        else if (kind == "crashed" && field.size() == 3 && !crashed_) crashed_ = Crashed{field[2], std::strtoull(field[1].c_str(), nullptr, 16)};
    };
    for (int c; (c = std::fgetc(in)) != EOF;) {
        if (c != '\n') {
            if (line.size() < 8192) line.push_back(static_cast<char>(c));
            continue;
        }
        take();
        line.clear();
    }
    std::fclose(in);
    const std::lock_guard lock(lock_);
    muted_.merge(muted);
}

void FileChecker::Save() {
    if (!unsaved_.exchange(false)) return;
    std::set<std::string> muted;
    {
        const std::lock_guard lock(lock_);
        muted = muted_;
    }
    const std::string staged = setup_.kept + ".new";
    std::FILE* out = std::fopen(staged.c_str(), "wb");
    if (!out) return;
    std::fprintf(out, "tengu check\t%d\n", kVersion);
    for (const std::string& key : muted)
        if (Plain(key)) std::fprintf(out, "muted\t%s\n", key.c_str());
    if (crashed_ && Plain(crashed_->file)) std::fprintf(out, "crashed\t%016llx\t%s\n", static_cast<unsigned long long>(crashed_->title), crashed_->file.c_str());
    for (const auto& [title, found] : tracks_) {
        std::fprintf(out, "tracks\t%016llx\t%s\n", static_cast<unsigned long long>(title), found.from.c_str());
        for (const std::string& line : found.lines) std::fprintf(out, "track\t%s\n", line.c_str());
    }
    for (const auto& [path, known] : known_)
        if (Plain(path)) std::fprintf(out, "file\t%lld\t%lld\t%d%d\t%s\n", known.size, known.time, known.damaged ? 1 : 0, known.sums ? 1 : 0, path.c_str());
    const bool well = std::ferror(out) == 0 && std::fflush(out) == 0 && ::fsync(fileno(out)) == 0;
    if (std::fclose(out) == 0 && well) (void)std::rename(staged.c_str(), setup_.kept.c_str());
}

} // namespace Eden
