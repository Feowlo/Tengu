// Tengu - What the launcher knows about making games and mods take less room (space_saver.h, space.cpp).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "pe/core/strings.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace pe::ui
{

struct GameSpace
{
    bool offered = false;     // its file holds enough old copies of what its update replaced
    std::uint64_t saving = 0; // bytes
    std::uint64_t needed = 0; // free space while it is done
    // A game with updates in files of their own, once measured (else 0): its files now, and about what one file with
    // all of them would be.
    std::uint64_t apart = 0, joined = 0;
    // Of one file with updates in it that can go: each, the newest first, and what is free without it.
    struct Update
    {
        std::uint32_t version = 0;
        std::uint64_t frees = 0;
    };
    std::vector<Update> updates;
    bool drive = false;   // it lies on a USB drive, and what is made of it goes there too
    bool outside = false; // it lies on another disk than the app's own games: left as it is
};
// A game and what belongs to it, moved between the console and USB drives.
struct MovePlace
{
    int id = -1; // the drive's number; -1: the console
    std::uint64_t free = 0; // 0: cannot be told
};
struct MoveItem
{
    enum class Kind : std::uint8_t
    {
        game,
        update, // or DLC
        mod,
    };
    enum class Same : std::uint8_t // when that name is taken there
    {
        replace,
        both,
    };
    Kind kind = Kind::game;
    std::string name;        // as shown
    std::string from;        // what it is known by
    std::uint64_t bytes = 0; // 0: not known yet
    bool taken = false;
    std::string other; // its name when both stay
    Same same = Same::both;
};
// The files a game's one file was made of, as far as they are still there.
struct OldFiles
{
    std::vector<std::string> names;
    std::uint64_t bytes = 0;
    std::uint64_t one = 0; // the one file's size
    bool started = false;  // the game has been started from the one file
    bool any() const
    {
        return !names.empty();
    }
};
// The player's that need one of a game's updates, as they are named; empty: none.
struct UpdateUses
{
    std::string versions, mods;
};
struct ModSpace
{
    std::string name;
    std::uint64_t size = 0;     // its game files, as the game reads them
    std::uint64_t possible = 0; // about what compressing would still save
    std::uint64_t saved = 0;    // what it has saved
    bool packed = false;        // some of them are compressed
};
struct ModsSpace
{
    bool known = false; // measured; until then it is on its way
    std::vector<ModSpace> mods; // those with game files
    ModSpace all;
};
// A game being measured as one file with its updates.
struct SpaceJob
{
    bool busy = false;
    std::string file;
    int percent = 0;
    unsigned finished = 0;   // counts what has ended; what the last one came to:
    std::string message;
    bool well = true;
};
// "5.6 GB", "120.0 MB".
inline std::string space_text(std::uint64_t bytes)
{
    char number[32];
    const bool large = bytes >= (1ull << 30);
    std::snprintf(number, sizeof(number), "%.1f", static_cast<double>(bytes) / (large ? 1073741824.0 : 1048576.0));
    return fill(large ? tr("{0} GB") : tr("{0} MB"), {number});
}

// The launcher's side of it (part of Services). A job each (job_data.hpp); measuring besides. All cheap enough for
// every frame.
class SpaceServices
{
  public:
    virtual ~SpaceServices() = default;
    virtual GameSpace game_space(const std::string & /*file*/)
    {
        return {};
    }
    // Where it could go: each place that lacks something of it. What would go there. Begun (a job) with the ones that are to.
    virtual std::vector<MovePlace> move_places(const std::string & /*file*/)
    {
        return {};
    }
    virtual std::vector<MoveItem> move_items(const std::string & /*file*/, int /*place*/)
    {
        return {};
    }
    virtual bool move_game(const std::string & /*file*/, const std::string & /*shown*/, int /*place*/, const std::vector<MoveItem> &)
    {
        return false;
    }
    virtual ModsSpace mods_space(std::uint64_t) // the first question has them measured
    {
        return {};
    }
    virtual SpaceJob space_job()
    {
        return {};
    }
    // Each false when something is being done already. The job's question comes first. No files: all that can be; mods of
    // game 0: every game's. shown: what the question calls it.
    virtual bool shrink_games(const std::vector<std::string> & /*files*/, const std::string & /*shown*/)
    {
        return false;
    }
    virtual bool pack_mods(std::uint64_t, const std::vector<std::string> & /*names, empty: all*/, bool /*unpack*/,
                           const std::string & /*shown*/)
    {
        return false;
    }
    virtual void stop_space_job() {}
    // Only reads: how large the game would be as one file with its updates (GameSpace::joined).
    virtual bool measure_game(const std::string & /*file*/, const std::string & /*name*/, std::uint64_t)
    {
        return false;
    }
    // One file made of a game and its updates (a job); the old files stay. joined_game: the one made last, told once,
    // when the job's end was seen.
    virtual bool join_game(const std::string & /*file*/, const std::string & /*name*/, std::uint64_t)
    {
        return false;
    }
    virtual std::string joined_game()
    {
        return {};
    }
    virtual OldFiles old_files(const std::string & /*file*/)
    {
        return {};
    }
    // Deletes them, or the one file instead of them. `message`: what came of it.
    virtual bool delete_old_files(const std::string & /*file*/, bool /*the_one*/, std::string * /*message*/)
    {
        return false;
    }
    // One of the updates in a game's one file taken out for good (a job).
    virtual bool take_out_update(const std::string & /*file*/, const std::string & /*shown*/, std::uint32_t /*version*/)
    {
        return false;
    }
    virtual UpdateUses update_uses(const std::string & /*file*/, std::uint32_t /*version*/)
    {
        return {};
    }
    // Whether downloaded mods are compressed as they are installed. Off until the player turns it on.
    virtual bool compress_new_mods()
    {
        return false;
    }
    virtual bool set_compress_new_mods(bool)
    {
        return false;
    }
};

} // namespace pe::ui
