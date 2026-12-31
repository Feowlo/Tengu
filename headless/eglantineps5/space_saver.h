// SPDX-License-Identifier: GPL-3.0-or-later
// Games and mods made to take less room (nup_slim.h, nup_join_job.h, mods_pack.h). What is done to files is a long job (long_job.h: its
// question, its screen, its end); this is where those jobs are made. Besides, on a thread of its own below everything
// else, never while a job is there: it looks for .nup files with old copies in them (tables of contents only; what was
// found is kept by name, size and time), and measures a game's mods, or a game as one file, when their page asks.
//
// It ends with the menu, before a game starts. The menu asks for its state every frame: those calls only read what is
// kept here.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <set>
#include <string>
#include <vector>

#include "../long_job.h"
#include "../mods_pack.h"
#include "../nup_join_job.h"
#include "pe/ui/services.hpp"

namespace Eden {

class SpaceSaver {
public:
    struct Setup {
        std::string roms, mods;
        std::string write_helper; // page-helper.elf: writes the large files (disk_writer.h); empty: the app does
        int loader = 9021;
        // Where a game of the Library lies when it is not in roms/ but where files can be made all the same (a USB drive):
        // what is made of it goes beside it. Else empty.
        std::function<std::string(const std::string& file)> place;
        std::string kept; // the file the .nup files' savings are kept in
        std::function<std::vector<Mods::Mod>(std::uint64_t)> game_mods; // a game's mods, read now
        std::function<Mods::Index()> all_mods;
        // How large a game would be as one file with its updates: only reads. False: it cannot be told, or `step` stopped it.
        std::function<bool(const std::string& path, std::uint64_t title, const std::function<bool(std::uint64_t, std::uint64_t)>& step,
                           std::uint64_t* apart, std::uint64_t* joined)> one_file;
        // The same made (nup_join_job.h), with the game's own file and the title ID; and an update taken out of such a file.
        std::function<NupJoin::Sources(const std::string& path, std::uint64_t title, const std::function<bool()>& stop)> join_look;
        std::function<NupSlim::Error(const std::string& path, std::uint64_t title, const std::string& to, const NupJoin::Hooks&, Disk::Writers*)> join;
        std::function<std::vector<NupJoin::Inside>(const std::string& path)> updates_in;
        std::function<NupSlim::Error(const std::string& path, std::uint32_t version, const NupJoin::Hooks&, Disk::Writers*)> take_out;
        std::function<void()> changed; // on this thread, after mods or a game changed
        std::function<void(const std::string& place)> before_place; // before files are made in a folder beside that place's mods/
        std::function<void()> before;  // on this thread, before the first work: what an earlier run left is gone
    };
    // jobs: stopped when this goes, and still there then.
    SpaceSaver(Setup setup, LongJob::Runner& jobs);
    ~SpaceSaver();
    SpaceSaver(const SpaceSaver&) = delete;
    SpaceSaver& operator=(const SpaceSaver&) = delete;

    // The .nup files in roms/, as the library was just read.
    void Look(std::vector<std::string> files);
    pe::ui::GameSpace Game(const std::string& file) const;
    // One, or all that can be (files; empty: whatever is offered). False: a job is there already.
    bool Slim(std::vector<std::string> files, const std::string& shown);
    bool MeasureJoined(const std::string& file, const std::string& shown, std::uint64_t title);
    // One file made of a game and its updates, beside them; and an update taken out of it. shown: what the question calls it.
    bool Join(const std::string& file, const std::string& shown, std::uint64_t title);
    bool TakeOut(const std::string& file, const std::string& shown, std::uint32_t version);
    // The .nup made last, once: its old files are to be asked about.
    std::string Joined();
    // Files of a game are being deleted: nothing here reads them meanwhile.
    std::unique_lock<std::mutex> Files() { return std::unique_lock(files_); }
    std::unique_lock<std::mutex> FilesNow() { return std::unique_lock(files_, std::try_to_lock); } // without waiting
    // A game's mods: measured when first asked and after something changed.
    pe::ui::ModsSpace ModsOf(std::uint64_t title);
    void Forget(); // mods were installed or removed
    void Changed() { // files were moved, on a job's thread
        if (setup_.changed) setup_.changed();
        Forget();
    }
    void Sweep();  // a mod was removed: what only it had of the shared files goes too
    // names: which of them; empty: all. title 0: every game's. shown: what the question calls them.
    bool Pack(std::uint64_t title, const std::vector<std::string>& names, bool unpack, const std::string& shown);
    // New ones: asked for when nothing else is.
    void PackLater(std::uint64_t title, const std::vector<std::string>& names, const std::string& shown);
    void Next(); // often: what waits is asked for
    // A test's, without the menu: "game <file>", "pack <title id, hexadecimal> [mod]", "unpack ..". It begins by itself.
    bool Do(const std::string& words);
    pe::ui::SpaceJob State() const; // the measuring of a game
    void Stop();

private:
    struct Known {
        long long size = 0, time = 0;
        std::uint64_t saving = 0;
        bool worth = false;
    };
    struct Work {
        std::string file, shown; // a game to be measured as one file
        std::uint64_t title = 0;
    };
    struct Asked {
        std::string target, shown;
    };
    bool Start(); // with lock_ held
    void Run();
    void LookAt(const std::string& file);
    void MeasureMods(std::uint64_t title);
    void Measure(const Work& work);
    // The jobs: "<file>\t<file>..", "<title>\t<mod>\t..".
    std::optional<LongJob::Task> GameJob(const std::string& target);
    std::optional<LongJob::Task> JoinJob(const std::string& target);
    LongJob::Outcome DoJoin(const std::string& file, std::uint64_t title, LongJob::Control& control);
    std::optional<LongJob::Task> TakeOutJob(const std::string& target);
    LongJob::Outcome DoTakeOut(const std::string& file, std::uint32_t version, LongJob::Control& control);
    NupJoin::Hooks Hooks(LongJob::Control& control, const std::string& name) const;
    std::optional<LongJob::Task> ModsJob(const std::string& target, bool unpack);
    LongJob::Plan PlanGames(const std::vector<std::string>& files, const std::function<bool()>& stop) const;
    LongJob::Outcome DoGames(const std::vector<std::string>& files, LongJob::Control& control);
    LongJob::Outcome DoMods(const std::string& target, bool unpack, LongJob::Control& control);
    // Mods in one mods folder: the chosen ones, and all there.
    struct ModsPart {
        std::string mods;
        std::vector<std::string> chosen, every;
    };
    std::vector<ModsPart> PartsOf(const std::vector<std::string>& folders) const;
    std::vector<ModsPart> Chosen(const std::string& target) const;
    std::unique_ptr<Disk::Writers> ModsWriter(const std::string& mods, const std::function<bool()>& stop, int helpers) const;
    std::uint64_t ModsRoom(const std::string& mods, Disk::Writers& writer) const;
    std::string PathOf(const std::string& file) const;
    std::string FolderOf(const std::string& file) const;
    // games: the folder in which it may write games.
    std::unique_ptr<Disk::Writers> Writer(const std::string& games, const std::function<bool()>& stop, int helpers) const;
    // What is free in that folder (empty: where the mods are), less the spare; SpaceGate::kUnknown when nobody can tell.
    std::uint64_t Room(const std::string& games, Disk::Writers& writer) const;
    std::uint64_t Room(const std::string& games, const std::function<bool()>& stop) const;
    void Load();
    void Save();

    const Setup setup_;
    LongJob::Runner& jobs_;
    std::mutex files_; // held by a job, and by what this thread does to files or reads of them
    mutable std::mutex lock_;
    std::condition_variable wake_;
    std::optional<pthread_t> thread_;
    std::atomic<bool> quit_{false}, stop_{false}, remeasure_{false}, sweep_{false};
    std::deque<Work> works_;
    std::deque<std::string> look_;
    std::deque<Asked> later_;
    bool loaded_ = false;
    std::map<std::string, Known> games_;
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> joined_; // measured in this session: apart, joined
    std::string made_; // Joined()
    struct Inside {
        long long size = 0, time = 0;
        std::vector<NupJoin::Inside> updates;
    };
    std::map<std::string, Inside> inside_; // the updates in a joined .nup
    std::uint64_t wanted_ = 0; // the game whose mods are to be measured
    std::map<std::uint64_t, pe::ui::ModsSpace> mods_;
    pe::ui::SpaceJob job_;
};

} // namespace Eden
