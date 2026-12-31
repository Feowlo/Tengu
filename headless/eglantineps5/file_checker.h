// SPDX-License-Identifier: GPL-3.0-or-later
// Looks for damaged games and mods, and for one fault of mods it can mend, on a thread of its own below everything else.
// The rules (file_checker.cpp kRules, and what they look with: whole_file.h, track_objects.h) say only what is certain.
//
// It begins some seconds after the menu, gives way to a long job (long_job.h), and ends with the menu, before a game
// starts. What was looked at is kept by path, size and time, so the next menu goes on where this one stopped. After a
// crash the game that ran and its mods come first, whatever is kept, with everything inside them.
//
// A mended file is made beside the mods, read back, and only then takes the old one's place. The old one is not kept
// (user's decision). A file several mods share is never changed: the mod gets one of its own.
//
// The menu asks for the state every frame: that only reads what is kept here.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <set>
#include <string>
#include <vector>

#include "../mods_pack.h"
#include "../whole_file.h"
#include "pe/ui/check_data.hpp"

namespace Eden {

class FileChecker {
public:
    // The game that was running when the app crashed.
    struct Crashed {
        std::string file; // its name in the folder of the games
        std::uint64_t title = 0;
    };
    struct Setup {
        std::string roms, updates, mods;
        std::string kept; // the file what was found is kept in
        std::function<Mods::Index()> all_mods;
        std::function<std::vector<Mods::Mod>(std::uint64_t)> used_mods; // a game's that are on
        std::function<std::string(std::uint64_t)> game_name;
        std::function<std::vector<std::string>(const Crashed&)> game_files; // its file and its updates (paths)
        // The game's own table of objects (track_objects.h). Nothing: it cannot be read.
        std::function<std::optional<Byaml::Bytes>(std::uint64_t, const std::function<bool()>& stop)> table;
        std::function<bool()> busy;                         // a long job is there
        std::function<std::unique_lock<std::mutex>()> files; // held while a mod's file is replaced; without it: not now
        std::function<void()> changed, before;              // on this thread: after a mod changed; before the first work
        std::shared_ptr<std::set<std::string>> told;        // what the player has been asked since the app was opened
        std::optional<Crashed> crashed;
        bool automatic = true;
        unsigned delay = 4000; // milliseconds from the first Look
    };
    explicit FileChecker(Setup setup);
    ~FileChecker();
    FileChecker(const FileChecker&) = delete;
    FileChecker& operator=(const FileChecker&) = delete;

    void Look();     // the library was read: what is new is looked at, when that is automatic
    void CheckNow(); // the player asks
    void Automatic(bool on);
    void Fix(const std::vector<std::string>& keys);
    void Told(const std::vector<std::string>& keys, bool never);
    unsigned Revision() const { return revision_; }
    pe::ui::FileCheck State() const;

private:
    struct Known { // a file as it was looked at
        long long size = 0, time = 0;
        bool damaged = false, sums = false; // sums: found by its checksums
    };
    struct Part { // a track of a mod that can be mended
        ModsPack::Entry entry;
        std::string folder; // the mod's
        std::vector<std::string> names;
        std::vector<std::uint32_t> numbers;
    };
    struct Fault {
        pe::ui::FileFault shown;
        std::vector<Part> parts; // to be mended
        bool muted = false;
    };
    struct Item { // to be looked at
        std::string path;
        std::string mod, name; // the mod's folder (a package: none), and what the game calls the file
        const ModsPack::Entry* entry = nullptr;
        std::uint64_t size = 0;
        long long time = 0;
        bool sums = false;
    };
    struct Owner {
        std::string name;
        std::uint64_t title = 0;
        bool crashed = false;
    };
    struct Ask {
        std::vector<std::string> keys;
    };

    void Start(); // with lock_ held
    void Run();
    bool Pass(); // false: it has to be gone on with
    void Say();  // the state has changed
    // Until nothing else has the files; does what was asked for meanwhile. False: it is over.
    bool Turn();
    bool Stopping() const { return quit_ || asked_ || (setup_.busy && setup_.busy()); }
    void Answer(const Ask& ask);
    bool Mend(const Part& part);
    bool Replace(const ModsPack::Entry& entry, const Byaml::Bytes& now);
    bool LookAtTracks(std::uint64_t title, const std::vector<const ModsPack::Entry*>& files, const std::vector<std::string>& folders,
                      std::vector<Part>& parts);
    std::string GameName(std::uint64_t title) const { return title && setup_.game_name ? setup_.game_name(title) : std::string{}; }
    void Load();
    void Save();

    const Setup setup_;
    mutable std::mutex lock_;
    std::condition_variable wake_;
    std::optional<pthread_t> thread_;
    std::atomic<bool> quit_{false}, asked_{false};
    std::atomic<unsigned> revision_{1};
    bool automatic_ = true, wanted_ = false, now_ = false;
    std::deque<Ask> asks_;
    pe::ui::FileCheck state_; // (its faults are in faults_)
    std::vector<Fault> faults_;
    std::set<std::string> muted_;
    // This thread's alone:
    bool loaded_ = false;
    std::optional<Crashed> crashed_;
    std::map<std::string, Known> known_;
    std::set<std::string> again_; // looked at in this round, whatever is kept
    std::atomic<bool> unsaved_{false};
    struct Found { // of a game's tracks, by what they were found from
        std::string from;
        std::vector<std::string> lines; // "<path>\t<number>\t<name>"
    };
    std::map<std::uint64_t, Found> tracks_;
};

} // namespace Eden
