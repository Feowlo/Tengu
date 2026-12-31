// SPDX-License-Identifier: GPL-3.0-or-later
// See space_saver.h.
#include "space_saver.h"

#include <sched.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <tuple>
#include <utility>

#include "../nup_slim.h"
#include "../space_gate.h"
#include "pe/core/strings.hpp"

namespace Eden {
namespace {

using pe::fill;
using pe::tr;
using pe::ui::space_text;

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

int Switch(const char* name, int otherwise, int most) {
    const char* value = std::getenv(name);
    const int number = value ? std::atoi(value) : 0;
    return number > 0 ? std::min(number, most) : otherwise;
}
// How a job works, for measuring on the console (the author's list of switches): how many write helpers, how many threads, how many
// small files at once.
// (Measured 2026-12-29: many files at once are written by four of them in 16 s instead of 28; one large file by one as fast.)
int Helpers(bool mods) { return Switch("EDEN_SPACE_HELPERS", mods ? 4 : 1, 8); }
unsigned Threads() { return static_cast<unsigned>(Switch("EDEN_SPACE_THREADS", static_cast<int>(ModsPack::kThreads), 16)); }
unsigned Batch() { return static_cast<unsigned>(Switch("EDEN_SPACE_BATCH", static_cast<int>(ModsPack::kBatch), 16)); }

// The speeds of a job's parts (LongJob::Speeds), bytes a second until this console has done it once.
constexpr double kPackRate = 90e6, kUnpackRate = 110e6, kHashRate = 600e6, kWriteRate = 120e6, kCompareRate = 500e6,
                 kJoinRate = 140e6, kSameRate = 450e6;

std::vector<std::string> Parts(const std::string& target) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at <= target.size();) {
        const std::size_t end = std::min(target.find('\t', at), target.size());
        if (end > at) out.push_back(target.substr(at, end - at));
        at = end + 1;
    }
    return out;
}
std::string TargetOf(std::uint64_t title, const std::vector<std::string>& names) {
    char id[24];
    std::snprintf(id, sizeof(id), "%016llX", static_cast<unsigned long long>(title));
    std::string out = id;
    for (const std::string& name : names) out += "\t" + name;
    return out;
}

} // namespace

SpaceSaver::SpaceSaver(Setup setup, LongJob::Runner& jobs) : setup_(std::move(setup)), jobs_(jobs) {
    jobs_.Add("game", [this](const std::string& target, const std::string&) { return GameJob(target); });
    jobs_.Add("join", [this](const std::string& target, const std::string&) { return JoinJob(target); });
    jobs_.Add("take out", [this](const std::string& target, const std::string&) { return TakeOutJob(target); });
    jobs_.Add("pack", [this](const std::string& target, const std::string&) { return ModsJob(target, false); });
    jobs_.Add("unpack", [this](const std::string& target, const std::string&) { return ModsJob(target, true); });
}

SpaceSaver::~SpaceSaver() {
    jobs_.Stop();
    quit_ = true;
    stop_ = true;
    {
        const std::lock_guard lock(lock_);
        works_.clear();
        look_.clear();
    }
    wake_.notify_all();
    if (thread_) pthread_join(*thread_, nullptr);
}

bool SpaceSaver::Start() {
    if (thread_) {
        wake_.notify_all();
        return true;
    }
    pthread_attr_t attributes;
    pthread_t thread{};
    if (pthread_attr_init(&attributes) != 0) return false;
    const bool made = pthread_attr_setstacksize(&attributes, 1u << 20) == 0 &&
                      pthread_create(&thread, &attributes, [](void* self) -> void* {
                          static_cast<SpaceSaver*>(self)->Run();
                          return nullptr;
                      }, this) == 0;
    pthread_attr_destroy(&attributes);
    if (made) thread_ = thread;
    return made;
}

void SpaceSaver::Look(std::vector<std::string> files) {
    const std::lock_guard lock(lock_);
    look_.assign(files.begin(), files.end());
    if (!look_.empty()) (void)Start();
}

pe::ui::GameSpace SpaceSaver::Game(const std::string& file) const {
    const std::lock_guard lock(lock_);
    pe::ui::GameSpace space;
    if (const auto measured = joined_.find(file); measured != joined_.end()) std::tie(space.apart, space.joined) = measured->second;
    if (const auto inside = inside_.find(file); inside != inside_.end())
        for (const NupJoin::Inside& update : inside->second.updates) space.updates.push_back({update.version, update.frees});
    const auto found = games_.find(file);
    if (found == games_.end() || !found->second.worth) return space;
    space.offered = true;
    space.saving = found->second.saving;
    space.needed = static_cast<std::uint64_t>(found->second.size) - found->second.saving + Disk::kSpareSpace;
    return space;
}

bool SpaceSaver::Slim(std::vector<std::string> files, const std::string& shown) {
    std::string target;
    if (files.empty()) {
        const std::lock_guard lock(lock_);
        for (const auto& [file, known] : games_)
            if (known.worth && FolderOf(file) == setup_.roms) files.push_back(file);
    }
    for (const std::string& file : files) target += (target.empty() ? "" : "\t") + file;
    return !State().busy && !target.empty() && jobs_.Ask("game", target, shown);
}

bool SpaceSaver::Join(const std::string& file, const std::string& shown, std::uint64_t title) {
    return setup_.join && title != 0 && !State().busy && jobs_.Ask("join", TargetOf(title, {file}), shown);
}

bool SpaceSaver::TakeOut(const std::string& file, const std::string& shown, std::uint32_t version) {
    return setup_.take_out && version != 0 && !State().busy && jobs_.Ask("take out", TargetOf(version, {file}), shown);
}

std::string SpaceSaver::Joined() {
    if (jobs_.Open()) return {}; // (its end is still on the screen)
    const std::lock_guard lock(lock_);
    return std::exchange(made_, {});
}

bool SpaceSaver::MeasureJoined(const std::string& file, const std::string& shown, std::uint64_t title) {
    const std::lock_guard lock(lock_);
    if (job_.busy || jobs_.Open() || title == 0 || !setup_.one_file || !Start()) return false;
    job_.busy = true;
    job_.file = file;
    job_.percent = 0;
    works_.push_back({file, shown, title});
    return true;
}

pe::ui::ModsSpace SpaceSaver::ModsOf(std::uint64_t title) {
    if (title == 0) return {};
    const std::lock_guard lock(lock_);
    if (const auto found = mods_.find(title); found != mods_.end()) return found->second;
    if (wanted_ != title && !job_.busy) {
        wanted_ = title;
        remeasure_ = true; // another game's is not waited for
        (void)Start();
    }
    return {};
}

void SpaceSaver::Forget() {
    const std::lock_guard lock(lock_);
    mods_.clear();
    wanted_ = 0;
    remeasure_ = true;
}

void SpaceSaver::Sweep() {
    const std::lock_guard lock(lock_);
    sweep_ = true;
    (void)Start();
}

bool SpaceSaver::Pack(std::uint64_t title, const std::vector<std::string>& names, bool unpack, const std::string& shown) {
    return !State().busy && jobs_.Ask(unpack ? "unpack" : "pack", TargetOf(title, names), shown);
}

void SpaceSaver::PackLater(std::uint64_t title, const std::vector<std::string>& names, const std::string& shown) {
    const std::lock_guard lock(lock_);
    later_.push_back({TargetOf(title, names), shown});
}

void SpaceSaver::Next() {
    Asked asked;
    {
        const std::lock_guard lock(lock_);
        if (later_.empty() || job_.busy || jobs_.Open()) return;
        asked = std::move(later_.front());
        later_.pop_front();
    }
    (void)jobs_.Ask("pack", asked.target, asked.shown);
}

bool SpaceSaver::Do(const std::string& words) {
    const std::size_t space = words.find(' ');
    const std::string what = words.substr(0, space), rest = space == std::string::npos ? std::string{} : words.substr(space + 1);
    bool begun = false;
    if (what == "game") {
        begun = !rest.empty() && jobs_.Ask(what, rest, rest, true);
    } else if (what == "pack" || what == "unpack" || what == "join") {
        char* end = nullptr;
        const unsigned long long title = std::strtoull(rest.c_str(), &end, 16);
        while (*end == ' ') ++end;
        begun = end != rest.c_str() && jobs_.Ask(what, TargetOf(title, *end ? std::vector<std::string>{end} : std::vector<std::string>{}), rest, true);
    }
    std::fprintf(stderr, "[Tengu] space: asked for \"%s\": %s\n", words.c_str(), begun ? "begun" : "not begun");
    return begun;
}

pe::ui::SpaceJob SpaceSaver::State() const {
    const std::lock_guard lock(lock_);
    return job_;
}

void SpaceSaver::Stop() {
    stop_ = true;
}

void SpaceSaver::Run() {
    BelowAll();
    if (setup_.before) setup_.before();
    std::unique_lock lock(lock_);
    for (;;) {
        wake_.wait(lock, [this] { return quit_ || !works_.empty() || sweep_ || wanted_ != 0 || !look_.empty(); });
        if (quit_) return;
        if (jobs_.Open()) { // (it has the files, and changes what would be measured)
            wake_.wait_for(lock, std::chrono::milliseconds(300));
            continue;
        }
        try {
            if (!works_.empty()) {
                const Work work = std::move(works_.front());
                works_.pop_front();
                stop_ = false;
                lock.unlock();
                const std::lock_guard files(files_);
                Measure(work);
            } else if (sweep_.exchange(false)) {
                lock.unlock();
                const std::lock_guard files(files_);
                ModsPack::Watcher watch;
                watch.stop = [this] { return quit_.load(); };
                for (const std::string& mods : DriveFolders::All(setup_.mods, "mods"))
                    if (const ModsPack::Swept swept = ModsPack::Sweep(mods, watch); swept.files != 0)
                        std::fprintf(stderr, "[Tengu] space: %llu shared files no mod has any more are gone\n", static_cast<unsigned long long>(swept.files));
            } else if (wanted_ != 0) {
                const std::uint64_t title = wanted_;
                remeasure_ = false;
                lock.unlock();
                const std::lock_guard files(files_);
                MeasureMods(title);
            } else {
                const std::string file = std::move(look_.front());
                look_.pop_front();
                lock.unlock();
                const std::lock_guard files(files_);
                LookAt(file);
            }
            lock.lock();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[Tengu] space: %s\n", error.what());
            if (!lock.owns_lock()) lock.lock();
            wanted_ = 0;
            if (!job_.busy) continue;
            job_.busy = !works_.empty();
            job_.message = tr("It could not be measured.");
            job_.well = false;
            ++job_.finished;
        }
    }
}

// ---- which games hold old copies ----

void SpaceSaver::Load() {
    loaded_ = true;
    std::FILE* in = std::fopen(setup_.kept.c_str(), "rb");
    if (!in) return;
    std::map<std::string, Known> games; // (lines "2": those of before offered files with several updates)
    char line[1400];
    while (std::fgets(line, sizeof(line), in)) {
        Known known;
        unsigned long long saving = 0;
        int worth = 0, at = 0;
        if (std::sscanf(line, "2\t%lld\t%lld\t%llu\t%d\t%n", &known.size, &known.time, &saving, &worth, &at) != 4 || at == 0) continue;
        std::string name = line + at;
        while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
        known.saving = saving;
        known.worth = worth == 1 && saving < static_cast<unsigned long long>(known.size);
        if (!name.empty()) games[name] = known;
    }
    std::fclose(in);
    const std::lock_guard lock(lock_);
    games_.merge(games);
}

void SpaceSaver::Save() {
    std::map<std::string, Known> games;
    {
        const std::lock_guard lock(lock_);
        games = games_;
    }
    const std::string staged = setup_.kept + ".new";
    std::FILE* out = std::fopen(staged.c_str(), "wb");
    if (!out) return;
    bool well = true;
    for (const auto& [name, known] : games) {
        struct stat info {};
        if (::stat(PathOf(name).c_str(), &info) != 0) continue; // (no longer there)
        well = std::fprintf(out, "2\t%lld\t%lld\t%llu\t%d\t%s\n", known.size, known.time,
                            static_cast<unsigned long long>(known.saving), known.worth ? 1 : 0, name.c_str()) > 0 && well;
    }
    if (std::fclose(out) == 0 && well) (void)std::rename(staged.c_str(), setup_.kept.c_str());
}

void SpaceSaver::LookAt(const std::string& file) {
    if (!loaded_) Load();
    const std::string path = PathOf(file);
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return;
    const long long size = static_cast<long long>(info.st_size), time = static_cast<long long>(info.st_mtime);
    const auto measured = [&] {
        const std::lock_guard lock(lock_);
        const auto known = inside_.find(file);
        return known != inside_.end() && known->second.size == size && known->second.time == time;
    };
    if (setup_.updates_in && !measured()) {
        Inside inside{size, time, setup_.updates_in(path)};
        const std::lock_guard lock(lock_);
        inside_[file] = std::move(inside);
    }
    {
        const std::lock_guard lock(lock_);
        const auto found = games_.find(file);
        if (found != games_.end() && found->second.size == size && found->second.time == time) return;
    }
    const NupSlim::Found found = NupSlim::Look(path);
    {
        const std::lock_guard lock(lock_);
        games_[file] = {size, time, found.saving, found.error == NupSlim::Error::none && found.worth};
    }
    Save();
}

// ---- a game's mods ----

void SpaceSaver::MeasureMods(std::uint64_t title) {
    std::vector<std::string> names, folders;
    for (const Mods::Mod& mod : setup_.game_mods(title))
        if (mod.layout != Mods::Layout::cheat_file && !mod.folder.empty() && (mod.kinds & Mods::kFiles)) {
            names.push_back(mod.name);
            folders.push_back(mod.folder);
        }
    ModsPack::Watcher watch;
    watch.stop = [this] {
        if (quit_ || remeasure_ || jobs_.Open()) return true;
        const std::lock_guard lock(lock_);
        return !works_.empty();
    };
    pe::ui::ModsSpace space;
    if (!folders.empty()) {
        const auto shown = [](const std::string& name, const ModsPack::Space& from) {
            return pe::ui::ModSpace{name, from.size, from.possible, from.size - std::min(from.size, from.stored), from.packed != 0};
        };
        space.mods.resize(names.size());
        for (const ModsPart& part : PartsOf(folders)) {
            const ModsPack::Measured found = ModsPack::Measure(part.mods, part.chosen, part.every, watch);
            if (watch.stop()) return; // asked again when the page is still there
            for (std::size_t i = 0; i < part.chosen.size(); ++i) {
                const auto at = static_cast<std::size_t>(std::find(folders.begin(), folders.end(), part.chosen[i]) - folders.begin());
                space.mods[at] = shown(names[at], found.mods[i]);
            }
            const pe::ui::ModSpace all = shown({}, found.all);
            space.all.size += all.size, space.all.possible += all.possible, space.all.saved += all.saved, space.all.packed = space.all.packed || all.packed;
        }
    }
    space.known = true;
    const std::lock_guard lock(lock_);
    if (remeasure_ || wanted_ != title) return;
    mods_[title] = std::move(space);
    wanted_ = 0;
}

// ---- a game as one file ----

void SpaceSaver::Measure(const Work& work) {
    std::uint64_t apart = 0, joined = 0;
    const bool told = setup_.one_file(PathOf(work.file), work.title,
                                      [this](std::uint64_t done, std::uint64_t total) {
                                          const std::lock_guard lock(lock_);
                                          job_.percent = total == 0 ? 0 : static_cast<int>(done * 100 / total);
                                          return quit_ || stop_;
                                      },
                                      &apart, &joined);
    const std::lock_guard lock(lock_);
    job_.well = told && !quit_ && !stop_;
    if (job_.well) joined_[work.file] = {apart, joined};
    job_.message = job_.well ? work.shown + ": " + (joined < apart ? fill(tr("About {0} less"), {space_text(apart - joined)}) : std::string{tr("As small as it gets")}) :
                   stop_     ? std::string{tr("Stopped. Nothing was changed.")} :
                               std::string{tr("It could not be measured.")};
    std::fprintf(stderr, "[Tengu] space: %s\n", job_.message.c_str());
    job_.busy = !works_.empty();
    ++job_.finished;
}

// ---- the jobs ----

std::string SpaceSaver::PathOf(const std::string& file) const {
    const std::string path = setup_.place ? setup_.place(file) : std::string{};
    return path.empty() ? setup_.roms + "/" + file : path;
}
std::string SpaceSaver::FolderOf(const std::string& file) const {
    const std::string path = PathOf(file);
    return path.substr(0, path.find_last_of('/'));
}
std::unique_ptr<Disk::Writers> SpaceSaver::Writer(const std::string& games, const std::function<bool()>& stop, int helpers) const {
    return std::make_unique<Disk::Writers>(Disk::WriterSetup{setup_.write_helper, setup_.loader, setup_.mods.substr(0, setup_.mods.find_last_of('/')),
                                                             games, stop},
                                           helpers);
}
// The console tells the app of 16 GiB at most (disk_files.h): more than that the helper knows.
std::uint64_t SpaceSaver::Room(const std::string& games, Disk::Writers& writer) const {
    const std::uint64_t told = SpaceGate::Free(games.empty() ? setup_.mods : games);
    if (told != SpaceGate::kUnknown) return told;
    const std::optional<std::uint64_t> bytes = writer.Room(!games.empty());
    return bytes ? SpaceGate::Less(*bytes) : SpaceGate::kUnknown;
}
std::uint64_t SpaceSaver::Room(const std::string& games, const std::function<bool()>& stop) const {
    const std::uint64_t room = Room(games, *Writer(games.empty() ? setup_.roms : games, stop, 1));
    std::fprintf(stderr, "[Tengu] space: %.1f GB are free for %s\n", room == SpaceGate::kUnknown ? -1.0 : static_cast<double>(room) / 1e9, games.empty() ? "mods" : "games");
    return room;
}
// The same for the mods in that mods folder.
std::unique_ptr<Disk::Writers> SpaceSaver::ModsWriter(const std::string& mods, const std::function<bool()>& stop, int helpers) const {
    return std::make_unique<Disk::Writers>(Disk::WriterSetup{setup_.write_helper, setup_.loader, mods.substr(0, mods.find_last_of('/')), setup_.roms, stop}, helpers);
}
std::uint64_t SpaceSaver::ModsRoom(const std::string& mods, Disk::Writers& writer) const {
    if (const std::uint64_t told = SpaceGate::Free(mods); told != SpaceGate::kUnknown) return told;
    const std::optional<std::uint64_t> bytes = writer.Room(false);
    return bytes ? SpaceGate::Less(*bytes) : SpaceGate::kUnknown;
}
namespace {
// For comparing one way of working with another (Helpers, Threads, Batch).
void Report(const Disk::Writers& writer, const char* what, std::uint64_t bytes, std::chrono::steady_clock::time_point began) {
    const double seconds = std::max(0.001, std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
    std::fprintf(stderr, "[Tengu] space: %s, helpers %zu, threads %u, batch %u: %.0f MB in %.1f s: %.1f MB/s; written by the helpers %s, by the app %s\n",
                 what, writer.count(), Threads(), Batch(), static_cast<double>(bytes) / 1e6, seconds, static_cast<double>(bytes) / 1e6 / seconds,
                 writer.by_helper.Text().c_str(), writer.by_app.Text().c_str());
}
} // namespace

std::optional<LongJob::Task> SpaceSaver::GameJob(const std::string& target) {
    const std::vector<std::string> files = Parts(target);
    // (Names in the folder of the games, nothing else.)
    if (files.empty() || std::any_of(files.begin(), files.end(), [](const std::string& file) { return file.find("..") != std::string::npos; }))
        return std::nullopt;
    LongJob::Task task;
    task.title = files.size() == 1 ? tr("Make this game smaller") : tr("Make all of these games smaller");
    task.note = files.size() == 1 ? tr("After that, the game can only be played with its newest update.") :
                                    tr("After that, these games can only be played with their newest update.");
    task.plan = [this, files](const std::function<bool()>& stop) { return PlanGames(files, stop); };
    task.run = [this, files](LongJob::Control& control) { return DoGames(files, control); };
    return task;
}

LongJob::Plan SpaceSaver::PlanGames(const std::vector<std::string>& files, const std::function<bool()>& stop) const {
    LongJob::Plan plan;
    std::vector<SpaceGate::Item> items;
    std::uint64_t bytes = 0;
    for (const std::string& file : files) {
        if (FolderOf(file) != FolderOf(files.front())) continue; // (all on one disk)
        const std::string path = PathOf(file);
        struct stat info {};
        const NupSlim::Found found = stop() ? NupSlim::Found{} : NupSlim::Look(path);
        if (found.saving == 0 || found.error != NupSlim::Error::none || ::stat(path.c_str(), &info) != 0) continue;
        const std::uint64_t made = static_cast<std::uint64_t>(info.st_size) - found.saving;
        items.push_back({made, static_cast<std::int64_t>(found.saving)});
        plan.saving += found.saving;
        bytes += made;
    }
    if (items.empty()) {
        plan.nothing = true;
        plan.why = tr("There is nothing left to make smaller.");
        return plan;
    }
    plan.steps = {{"game write", bytes, kWriteRate}, {"game compare", bytes, kCompareRate}};
    LongJob::Fit(plan, items, Room(FolderOf(files.front()), stop), false);
    return plan;
}

LongJob::Outcome SpaceSaver::DoGames(const std::vector<std::string>& files, LongJob::Control& control) {
    const std::lock_guard held(files_);
    const auto began = std::chrono::steady_clock::now();
    std::vector<std::string> names;
    std::vector<std::uint64_t> needs;
    std::uint64_t total = 0, over = 0, saved = 0;
    for (const std::string& file : files) {
        struct stat info {};
        if (FolderOf(file) != FolderOf(files.front())) continue;
        const std::string path = PathOf(file);
        const NupSlim::Found found = NupSlim::Look(path);
        if (found.saving == 0 || found.error != NupSlim::Error::none || ::stat(path.c_str(), &info) != 0) continue;
        names.push_back(file);
        needs.push_back(static_cast<std::uint64_t>(info.st_size) - found.saving);
        total += needs.back();
    }
    // One after the other, as there is room.
    const std::unique_ptr<Disk::Writers> writer = Writer(FolderOf(files.front()), control.stop, Helpers(false));
    SpaceGate::Gate gate(needs, [&] { return Room(FolderOf(files.front()), *writer); });
    NupSlim::Error worst = NupSlim::Error::none;
    std::size_t made = 0;
    while (const auto next = gate.Take(true, control.stop)) {
        const std::string path = PathOf(names[*next]);
        const std::uint64_t size = needs[*next];
        struct stat before {}, after {};
        (void)::stat(path.c_str(), &before);
        control.progress.Item(names[*next]);
        NupSlim::Watcher watch;
        watch.stop = control.stop;
        watch.progress = [&](std::uint64_t done, std::uint64_t) {
            if (done <= size) control.progress.Set(0, over + done, total);
            else control.progress.Set(1, over + done - size, total);
        };
        const NupSlim::Error error = NupSlim::Slim(path, watch, writer.get());
        gate.Done(*next);
        if (error == NupSlim::Error::none && ::stat(path.c_str(), &after) == 0) {
            ++made;
            saved += static_cast<std::uint64_t>(before.st_size - after.st_size);
        } else if (error != NupSlim::Error::none) {
            std::fprintf(stderr, "[Tengu] space: a game could not be made smaller (%d)\n", static_cast<int>(error));
            worst = error;
        }
        over += size;
        const std::lock_guard lock(lock_);
        games_.erase(names[*next]); // (looked at again with the library)
    }
    Report(*writer, "games", over, began);
    if (control.stop()) return {false, made == 0 ? tr("Stopped. Nothing was changed.") : tr("Stopped. What was done stays.")};
    if (gate.left() != 0 || worst == NupSlim::Error::no_space)
        return {false, made == 0 ? tr("Not enough free space. Nothing was changed.") : tr("There was not enough free space for the rest. What was done stays.")};
    if (worst != NupSlim::Error::none)
        return {false, made == 0 ? tr("It could not be made smaller. Nothing was changed.") : tr("Some files could not be changed. They are as they were.")};
    if (made == 0) return {true, tr("There is nothing left to make smaller.")};
    return {true, fill(tr("Done. {0} more is free now."), {space_text(saved)})};
}

// ---- a game and its updates as one file ----

namespace {
// "<title or version>\t<file>": a name in the folder of the games, nothing else.
std::optional<std::pair<std::uint64_t, std::string>> NumberAndFile(const std::string& target) {
    const std::vector<std::string> parts = Parts(target);
    if (parts.size() != 2 || parts[1].find('/') != std::string::npos) return std::nullopt;
    const std::uint64_t number = std::strtoull(parts[0].c_str(), nullptr, 16);
    return number == 0 ? std::nullopt : std::optional(std::pair(number, parts[1]));
}
} // namespace

NupJoin::Hooks SpaceSaver::Hooks(LongJob::Control& control, const std::string& name) const {
    control.progress.Item(name);
    NupJoin::Hooks hooks;
    hooks.stop = control.stop;
    hooks.progress = [&control](bool comparing, std::uint64_t done, std::uint64_t total) { control.progress.Set(comparing ? 1 : 0, done, total); };
    hooks.on_thread = BelowAll;
    hooks.threads = Threads();
    return hooks;
}

std::optional<LongJob::Task> SpaceSaver::JoinJob(const std::string& target) {
    const auto asked = NumberAndFile(target);
    if (!asked || !setup_.join_look || !setup_.join) return std::nullopt;
    LongJob::Task task;
    task.title = tr("As one file with its updates");
    task.note = std::string{tr("The files it is made of stay until you delete them.")} + "\n" + std::string{tr("Only {app} can play the one file. For another emulator, keep the old files.")};
    task.plan = [this, title = asked->first, file = asked->second](const std::function<bool()>& stop) {
        const NupJoin::Sources from = setup_.join_look(PathOf(file), title, stop);
        LongJob::Plan plan;
        plan.nothing = from.why != NupJoin::Why::none;
        plan.why = from.why == NupJoin::Why::more ? tr("A file of this game holds more than the game and its updates. That would be lost.") :
                   from.why == NupJoin::Why::alone ? tr("There is nothing left to make smaller.") :
                                                     tr("It could not be made smaller. Nothing was changed.");
        if (plan.nothing) return plan;
        // As measured, with a little more in case the pieces it was told from were not like the rest; else as large as they are now.
        std::uint64_t made = 0;
        {
            const std::lock_guard lock(lock_);
            if (const auto measured = joined_.find(file); measured != joined_.end()) made = measured->second.second;
        }
        plan.saving = from.apart - std::min(from.apart, made == 0 ? from.most : made);
        const std::uint64_t need = made == 0 ? std::max(from.apart, from.most) : made + made / 25;
        plan.steps = {{"join write", from.bytes, kJoinRate}, {"join compare", from.bytes, kSameRate}};
        LongJob::Fit(plan, {{need, -static_cast<std::int64_t>(need)}}, Room(FolderOf(file), stop), true);
        return plan;
    };
    task.run = [this, title = asked->first, file = asked->second](LongJob::Control& control) { return DoJoin(file, title, control); };
    return task;
}

LongJob::Outcome SpaceSaver::DoJoin(const std::string& file, std::uint64_t title, LongJob::Control& control) {
    const std::lock_guard held(files_);
    const auto began = std::chrono::steady_clock::now();
    // The game's name with the other ending, or that with a number.
    const std::size_t dot = file.find_last_of('.');
    const std::string stem = dot == std::string::npos || dot == 0 ? file : file.substr(0, dot);
    std::string name = stem + ".nup";
    struct stat info {};
    const std::string folder = FolderOf(file);
    const auto taken = [&] { return ::stat((folder + "/" + name).c_str(), &info) == 0 || ::stat((setup_.roms + "/" + name).c_str(), &info) == 0; };
    for (int number = 2; taken(); ++number) name = stem + " (" + std::to_string(number) + ").nup";
    const std::unique_ptr<Disk::Writers> writer = Writer(folder, control.stop, Helpers(false));
    const NupSlim::Error error = setup_.join(PathOf(file), title, folder + "/" + name, Hooks(control, file), writer.get());
    const std::uint64_t size = ::stat((folder + "/" + name).c_str(), &info) == 0 ? static_cast<std::uint64_t>(info.st_size) : 0;
    Report(*writer, "one file", size, began);
    if (error == NupSlim::Error::none) {
        {
            const std::lock_guard lock(lock_);
            made_ = name;
        }
        if (setup_.changed) setup_.changed();
        return {true, fill(tr("The game is one file now. Start it once, then delete its old files in {0} > {1}."), {tr("Game settings"), tr("Storage")})};
    }
    std::fprintf(stderr, "[Tengu] space: the one file could not be made (%d)\n", static_cast<int>(error));
    if (control.stop()) return {false, tr("Stopped. Nothing was changed.")};
    if (error == NupSlim::Error::no_space) return {false, tr("Not enough free space. Nothing was changed.")};
    return {false, tr("It could not be made smaller. Nothing was changed.")};
}

std::optional<LongJob::Task> SpaceSaver::TakeOutJob(const std::string& target) {
    const auto asked = NumberAndFile(target);
    if (!asked || !setup_.updates_in || !setup_.take_out) return std::nullopt;
    LongJob::Task task;
    task.title = tr("Remove an update");
    task.note = tr("It is gone for good then. Save data stays.");
    const std::uint32_t version = static_cast<std::uint32_t>(asked->first);
    task.plan = [this, version, file = asked->second](const std::function<bool()>& stop) {
        LongJob::Plan plan;
        struct stat info {};
        const std::vector<NupJoin::Inside> inside = setup_.updates_in(PathOf(file));
        const auto found = std::find_if(inside.begin(), inside.end(), [&](const NupJoin::Inside& update) { return update.version == version; });
        plan.nothing = inside.size() < 2 || found == inside.end() || ::stat(PathOf(file).c_str(), &info) != 0;
        plan.why = tr("There is nothing left to make smaller.");
        if (plan.nothing) return plan;
        const std::uint64_t size = static_cast<std::uint64_t>(info.st_size), made = size - std::min(size, found->frees);
        plan.saving = found->frees;
        plan.steps = {{"game write", made, kWriteRate}, {"game compare", made, kCompareRate}};
        LongJob::Fit(plan, {{made, static_cast<std::int64_t>(found->frees)}}, Room(FolderOf(file), stop), true);
        return plan;
    };
    task.run = [this, version, file = asked->second](LongJob::Control& control) { return DoTakeOut(file, version, control); };
    return task;
}

LongJob::Outcome SpaceSaver::DoTakeOut(const std::string& file, std::uint32_t version, LongJob::Control& control) {
    const std::lock_guard held(files_);
    const std::string path = PathOf(file);
    struct stat before {}, after {};
    (void)::stat(path.c_str(), &before);
    const std::unique_ptr<Disk::Writers> writer = Writer(FolderOf(file), control.stop, Helpers(false));
    const NupSlim::Error error = setup_.take_out(path, version, Hooks(control, file), writer.get());
    if (error == NupSlim::Error::none && ::stat(path.c_str(), &after) == 0) {
        if (setup_.changed) setup_.changed();
        return {true, fill(tr("Done. {0} more is free now."), {space_text(static_cast<std::uint64_t>(std::max<long long>(0, before.st_size - after.st_size)))})};
    }
    std::fprintf(stderr, "[Tengu] space: an update could not be taken out (%d)\n", static_cast<int>(error));
    if (control.stop()) return {false, tr("Stopped. Nothing was changed.")};
    if (error == NupSlim::Error::no_space) return {false, tr("Not enough free space. Nothing was changed.")};
    return {false, tr("It could not be made smaller. Nothing was changed.")};
}

// Mods by the mods folder they are in, the app's or a drive's: each is worked on by itself (what is shared is shared there).
std::vector<SpaceSaver::ModsPart> SpaceSaver::PartsOf(const std::vector<std::string>& folders) const {
    std::vector<ModsPart> parts;
    const Mods::Index all = setup_.all_mods();
    for (const std::string& folder : folders) {
        const std::string mods = DriveFolders::ModsOf(setup_.mods, folder);
        auto part = std::find_if(parts.begin(), parts.end(), [&](const ModsPart& one) { return one.mods == mods; });
        if (part == parts.end()) part = parts.insert(parts.end(), {mods, {}, ModsPack::Folders(all, mods)});
        part->chosen.push_back(folder);
        if (std::find(part->every.begin(), part->every.end(), folder) == part->every.end()) part->every.push_back(folder);
    }
    return parts;
}
std::vector<SpaceSaver::ModsPart> SpaceSaver::Chosen(const std::string& target) const {
    std::vector<std::string> names = Parts(target), chosen;
    if (names.empty()) return {};
    const std::uint64_t title = std::strtoull(names.front().c_str(), nullptr, 16);
    names.erase(names.begin());
    if (title == 0) return PartsOf(ModsPack::Folders(setup_.all_mods(), setup_.mods)); // (a drive's only when asked for)
    for (const Mods::Mod& mod : setup_.game_mods(title))
        if (mod.layout != Mods::Layout::cheat_file && !mod.folder.empty() && (names.empty() || std::find(names.begin(), names.end(), mod.name) != names.end()))
            chosen.push_back(mod.folder);
    return PartsOf(chosen);
}

std::optional<LongJob::Task> SpaceSaver::ModsJob(const std::string& target, bool unpack) {
    LongJob::Task task;
    task.title = unpack ? tr("Unpack again") : tr("Compress mods");
    if (!unpack) task.note = tr("Other emulators can't read compressed mods. Unpack them here before you copy them.");
    task.plan = [this, target, unpack](const std::function<bool()>& stop) {
        ModsPack::Watcher watch;
        watch.stop = stop;
        const std::vector<ModsPart> parts = Chosen(target);
        ModsPack::Outlook ahead;
        std::vector<std::vector<SpaceGate::Item>> needs;
        for (const ModsPart& part : parts) {
            ModsPack::Outlook one = ModsPack::LookAhead(part.mods, part.chosen, part.every, unpack, watch);
            ahead.saving += one.saving, ahead.bytes += one.bytes, ahead.hashed += one.hashed;
            ahead.files.insert(ahead.files.end(), one.files.begin(), one.files.end());
            needs.push_back(std::move(one.files));
        }
        LongJob::Plan plan;
        plan.saving = ahead.saving;
        plan.grows = unpack;
        if (ahead.files.empty() || (!unpack && ahead.saving < (1u << 20))) {
            plan.nothing = true;
            plan.why = unpack ? tr("Unpacked again.") : tr("There is nothing left to make smaller.");
            return plan;
        }
        if (unpack) plan.steps = {{"mods unpack", ahead.bytes, kUnpackRate}};
        else plan.steps = {{"mods read", ahead.hashed, kHashRate}, {"mods pack", ahead.bytes, kPackRate}};
        // Each where it is: the least that fits, and the most that is needed.
        bool all = true, none = true;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (needs[i].empty()) continue;
            LongJob::Plan one;
            LongJob::Fit(one, needs[i], ModsRoom(parts[i].mods, *ModsWriter(parts[i].mods, stop, 1)), false);
            all = all && one.fits == LongJob::Fits::all, none = none && one.fits == LongJob::Fits::none;
            plan.needed = std::max(plan.needed, one.needed), plan.missing = std::max(plan.missing, one.missing);
        }
        plan.fits = all ? LongJob::Fits::all : none ? LongJob::Fits::none : LongJob::Fits::some;
        if (plan.fits != LongJob::Fits::none) plan.missing = 0;
        return plan;
    };
    task.run = [this, target, unpack](LongJob::Control& control) { return DoMods(target, unpack, control); };
    return task;
}

LongJob::Outcome SpaceSaver::DoMods(const std::string& target, bool unpack, LongJob::Control& control) {
    const std::lock_guard held(files_);
    const auto began = std::chrono::steady_clock::now();
    std::atomic<std::uint64_t> bytes{0};
    ModsPack::Watcher watch;
    watch.stop = control.stop;
    watch.at = [&](const std::string& folder) { control.progress.Item(folder.substr(folder.find_last_of('/') + 1)); };
    std::uint64_t hashed = 0, packed = 0, now_hashed = 0, now_packed = 0; // of the folders before, and of this one
    watch.hashing = [&](std::uint64_t done, std::uint64_t total) { control.progress.Set(0, hashed + done, hashed + (now_hashed = total)); };
    watch.progress = [&](std::uint64_t done, std::uint64_t total) {
        bytes = std::max(bytes.load(), packed + done);
        control.progress.Set(unpack ? 0 : 1, packed + done, packed + (now_packed = total));
    };
    ModsPack::Job::Totals totals;
    ModsPack::Error error = ModsPack::Error::nothing;
    for (ModsPart& part : Chosen(target)) {
        if (setup_.before_place) setup_.before_place(part.mods.substr(0, part.mods.find_last_of('/')));
        const std::unique_ptr<Disk::Writers> writer = ModsWriter(part.mods, control.stop, Helpers(true));
        ModsPack::Job::Options options;
        options.helper = writer.get();
        options.threads = Threads();
        options.batch = Batch();
        options.free = [&] { return ModsRoom(part.mods, *writer); };
        ModsPack::Job job(part.mods, std::move(part.chosen), std::move(part.every), options, watch);
        const ModsPack::Error one = unpack ? job.Unpack() : job.Pack();
        Report(*writer, unpack ? "mods unpacked" : "mods compressed", bytes, began);
        const ModsPack::Job::Totals did = job.totals();
        totals.files += did.files, totals.before += did.before, totals.after += did.after, totals.shared += did.shared;
        totals.failed += did.failed, totals.left += did.left;
        hashed += std::exchange(now_hashed, 0), packed += std::exchange(now_packed, 0);
        if (error == ModsPack::Error::nothing || (one != ModsPack::Error::none && one != ModsPack::Error::nothing)) error = one;
        if (one == ModsPack::Error::cancelled) break;
    }
    std::fprintf(stderr, "[Tengu] space: mods: %llu files changed, %llu shared, %llu left as they were, %llu without room\n",
                 static_cast<unsigned long long>(totals.files), static_cast<unsigned long long>(totals.shared),
                 static_cast<unsigned long long>(totals.failed), static_cast<unsigned long long>(totals.left));
    if (setup_.changed && !control.stop()) setup_.changed();
    Forget();
    switch (error) {
    case ModsPack::Error::none:
        if (unpack) return {true, tr("Unpacked again.")};
        if (totals.before <= totals.after) return {true, tr("There is nothing left to make smaller.")};
        return {true, fill(tr("Done. {0} more is free now."), {space_text(totals.before - totals.after)})};
    case ModsPack::Error::nothing: return {true, tr("There is nothing left to make smaller.")};
    case ModsPack::Error::no_space:
        return {false, totals.files == 0 ? tr("Not enough free space. Nothing was changed.") : tr("There was not enough free space for the rest. What was done stays.")};
    case ModsPack::Error::cancelled:
        return {false, totals.files == 0 ? tr("Stopped. Nothing was changed.") : tr("Stopped. What was done stays.")};
    default: return {false, tr("Some files could not be changed. They are as they were.")};
    }
}

} // namespace Eden
