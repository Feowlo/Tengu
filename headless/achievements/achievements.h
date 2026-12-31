// SPDX-License-Identifier: GPL-3.0-or-later
// Achievements that tick themselves: TrophyNX's lists (fetched by the console, used as they are: list_sources.h), decided from
// the game's own save data, from what the game reports about itself (play reports) and from its play time. Beside them
// the memory rules of HomeNX's packs or, for a game without one, of TrophyNX's drafts: values
// of the running game, at addresses nobody has checked.
//
// A game session (main.cpp) calls Begin before the game's code runs and End once it has stopped. In between, the
// core says when the game committed its save (SaveCommitted) or made a play report (Report); both only leave a note.
// All the work is on one thread of this module, a few seconds after the last commit:
//   - the save's files are read with plain opens of its own, never through the core's file system, so no save lock is
//     taken and nothing waits for it. They are never written.
//   - what was read counts only if the files and the commit count are the same after it as before. Otherwise it is
//     thrown away and read again later.
//   - data it does not know, cut off or half written, unlocks nothing.
//   - memory rules are looked at once a second. One counts only when its value was below the goal in this session and has
//     behaved like a counter since the game is in play (struct Track in achievements.cpp). The game's memory is only read,
//     and what is packed or in the swap store is left there: such memory has not changed since it was last read.
//   - while a cheat is on nothing is unlocked, but for what the save already had when the first session with one began. What
//     a later session unlocks says that cheats were used before, unless its rule says that they do not help it.
//
// What is known is kept per user and save in <data>/achievements/users/<user>/<title>.json (state_file.h says what is in
// it), written whole beside the old file and renamed over it. What is shown is what the save that is there now holds or
// had earned in its time: one that is swapped in is read before the game runs, or by LookAway while the menu is open, and
// says "found" once for all of it. save_lines.h says how a save is known again and what stays with it.
//
// An achievement that is not confirmed yet becomes so for everyone once enough people earned it: sharing_queue.h notes it,
// sharing.h sends it from the launcher and fetches the list of those that are confirmed, the confirming server (not in this repository) counts.
//
// For the launcher: Load() gives a game's list with progress. For a pop-up: TakeEvent() gives what was unlocked,
// one at a time. Neither draws anything. EDEN_ACHIEVEMENTS=0 turns all of it off.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Eden::Achievements {

// What decided it.
enum class Source : std::uint8_t { none, save, report, playtime, memory };

struct Item {
    std::string id, name, description;
    std::string origin; // whose list it is from: "trophynx", "eglantineps5", "homenx", "trophynx-draft", "pack" (id: "pack:<its code>:<id>", market.h)
    // Which of the two sets it is in. True: TrophyNX's save and play-time rules, those of our own lists whose value was
    // seen ("confirmed" and "evidence" in the list), and what confirmed.json has (a pack has its own). False: "not confirmed yet": an address
    // made from a cheat, which may tick by mistake, or a rule of ours that nobody has seen tick.
    bool confirmed = true;
    std::string rule;   // the hash of its rule, as confirmed.json has it
    std::string tier;   // "bronze", "silver", "gold", "platinum"
    int points = 0;
    bool hidden = false; // the description gives something away: show it once earned
    bool earned = false;
    std::int64_t time = 0; // Unix time it was earned (or found already earned)
    Source source = Source::none;
    bool existing = false; // it was already true the first time we looked: an older save or play time
    bool after_cheats = false; // cheats were used in this game before it was earned: show it as such, never send it
    bool has_progress = false;
    double value = 0, target = 1; // for "37 / 100" when has_progress
    double unit_seconds = 0;      // they are time: one of them is so many seconds (0: they are not)
    bool while_playing = false; // only noticed while the game runs: what a save brought along is already past never comes
    bool aside = false;         // the player says so (aside.h): not counted until it is earned after all
    std::string why_not; // not empty: it cannot be decided here, and why (English, for a detail line)
};

struct Group {
    int count = 0, earned = 0, points = 0, max_points = 0;
};

struct List {
    std::uint64_t title = 0;
    std::string name;
    std::vector<Item> items; // in the list's own order
    Group confirmed, unconfirmed; // by Item::confirmed. Those earned after cheats do not count as earned
    int after_cheats = 0;         // these
    int earned = 0, points = 0, max_points = 0; // both groups together
};

// Where things are (places.h makes it, for main.cpp and for the launcher).
struct Places {
    std::string lists;       // TrophyNX's lists, <16 hex digits>.json
    std::string own_lists;   // ours (play reports), the same form
    std::string state;       // users/ and keys/ go here
    std::string screenshots; // the emulated album: <16 hex digits>_<date>.png
    std::string packs;       // HomeNX's packs, <16 hex digits>.txt
    std::string drafts;      // TrophyNX's drafts, for games without a list and without a pack
    // The memory rules that were confirmed, as the app has it; <state>/confirmed.json takes its place when its version is
    // higher: {"version": 1, "confirmed": {"<title>": {"<id>": {"rule": "<its hash>", "builds": ["<build ID>"]}}}}.
    // Without "builds" it is confirmed for all of them.
    std::string confirmed;
};

// A game's achievements for a user (the 32 hex digits of its save folder). No items: the game has no list. Reads the
// list and the state, not the save: a few ms. Any version's title ID finds the game.
// save_suffix: as in Start.
List Load(const Places& places, const std::string& user, std::uint64_t title, const std::string& save_suffix = {});

struct Event {
    enum class Kind : std::uint8_t {
        unlocked, // one achievement, just now
        found,    // `count` were already true the first time we looked: one notice for all of them
    };
    Kind kind = Kind::unlocked;
    std::uint64_t title = 0;
    std::string game;
    int count = 1;
    Item item; // unlocked only
};
// The oldest event not taken yet. From any thread; with nothing there it costs one atomic load.
bool TakeEvent(Event& out);

// A file of the game itself, for the few saves that are encrypted with a text the game carries.
struct GameFile {
    std::uint64_t size = 0;
    std::function<bool(std::uint64_t offset, void* to, std::size_t bytes)> read;
};

// How the running game's memory is read. asleep: reading it would bring it back from where it is packed or swapped out;
// with `wake` it is read all the same.
enum class MemoryRead : std::uint8_t { ok, none, asleep };
struct Memory {
    std::uint64_t main = 0, heap = 0, alias = 0; // where the regions of a cheat's address begin
    std::function<MemoryRead(std::uint64_t address, void* to, std::size_t bytes, bool wake)> read;
};

struct Start {
    Places places;
    std::string user; // as in Load
    std::uint64_t title = 0;
    std::string save_root;   // <user dir>/nand/user/save
    std::string save_suffix; // of a game version with saves of its own (game_versions.h)
    std::string app_version, game_version;
    std::string build_id;  // of the game's main module, upper-case hex
    bool modified = false; // mods are on
    bool share = false;    // what is not confirmed yet and was seen being earned is noted for the server (sharing_queue.h)
    std::function<bool()> cheats_on; // a cheat runs (once true it stays so for the session)
    // What the game was played before this module counted it for this user (used once, when there is no state yet).
    std::uint64_t played_seconds = 0;
    std::uint32_t played_sessions = 0;
    // "Data/..." in the game's RomFS, "exefs:main" its program. Only called inside Begin, before the game runs.
    std::function<bool(const std::string& path, GameFile& out)> game_file;
    Memory memory;
    std::function<void()> on_thread; // first thing on this module's thread: its name and priority
};

bool Enabled(); // EDEN_ACHIEVEMENTS, default on
void Begin(Start start);
void StopMemory(); // the game's memory is about to go: it is not read from here on
void End(); // the last look at the save, and the state is written. Does nothing without a session.

// While no game runs: reads a save that is not as it was left, and writes its state. Of `start` it takes the places, the
// user, the title, the save's root and suffix, and the app's version. True: the state changed. Once *stop is true it
// ends at the next piece of a file, and nothing changes. One at a time, and not beside a session.
bool LookAway(Start start, const std::atomic<bool>* stop);

// From the core, on the game's service threads.
void SaveCommitted(std::string_view save_dir) noexcept;
void Report(std::uint64_t title, std::span<const std::uint8_t> name, std::span<const std::uint8_t> data) noexcept;

// Times of the module's own thread, for the host test (seconds).
struct Pace {
    double settle = 3;   // after the last commit
    double at_most = 15; // after the first commit that was not looked at
    double between = 10; // from one look to the next
    double minute = 60;  // play time rules
    double keep = 600;   // the state is written at least this often
    double memory = 1;   // from one look at the memory to the next
    double play = 120;   // from the launch until the game counts as in play: nothing in its memory proves anything before
    double pack_work = 3; // of a processor, for one look at the save: past it the player's packs rest (pack_lists.h)
    double wake = 10;    // from one read that brings memory back to the next
};
Pace& Times();

} // namespace Eden::Achievements
