// EglantinePS5 - Trophy packs that players made, as the launcher's services give them to its pages (packs.cpp).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pe::ui
{

struct PackTrophy
{
    std::string name, description, tier; // tier: "bronze", "silver", "gold", "platinum"
    bool hidden = false;
};
struct PackGame
{
    std::uint64_t title_id = 0;
    std::string name;                 // as the pack has it; may be empty
    std::vector<PackTrophy> trophies; // empty in a list of packs: only a pack that is looked at has them
};
struct Pack
{
    std::string code;             // "K7Q2", shown as #K7Q2: what tells two packs with much the same name apart
    std::string name, about, licence, credits;
    std::string likes;            // an older pack that has most of its rules
    std::vector<PackGame> games;
    int trophies = 0;
    int takes = -1;               // how often it was taken; -1: not known
    int here = 0;                 // the version that is on the console; 0: none
    int newest = 0;               // the marketplace's; higher than `here`: an update
    bool ours = false;            // published by this project
    bool mine = false;            // published from this console: its edit code is here
    bool hidden = false;          // in the marketplace, until it has been looked at
    bool gone = false;            // not in the marketplace any more
    bool copied = false;          // missing in the marketplace, but not as removed: only its copy at the other host has it
    bool update() const { return here > 0 && newest > here; }
};
// What an update changes: names of trophies.
struct PackChanges
{
    std::vector<std::string> added, removed, changed;
};
// A file of the player's that can be published.
struct PackDraft
{
    std::string file, name;       // name: empty when the file has none
    std::string why;              // it cannot be published as it is (English, with the place in the file)
    int trophies = 0, games = 0;
    int left = 0;                 // trophies that stay out of it: their rules are of a kind no pack may have
};
enum class PackShelf : std::uint8_t
{
    popular,
    fresh,
    game,      // of one game
    search,
    installed, // on this console
    mine,      // published from this console
};
enum class PackWork : std::uint8_t
{
    none,
    notice,
    list,
    look,
    take,
    remove,
    report,
    drafts,
    publish,
    erase, // from the marketplace
};
// How things are now. `why`: empty when the last piece of work went well, else a word for it ("offline", "closed", "name"...), and `text`
// the same in English.
struct PackState
{
    unsigned revision = 0;        // another number when something changed
    PackWork work = PackWork::none; // under way (busy), or the last one done
    bool busy = false;
    std::string why, text;
    std::vector<Pack> list;       // of the shelf asked for last
    int page = 1;
    bool more = false;            // there is another page
    Pack pack;                    // the one looked at
    PackChanges changes;          // when it is an update
    std::vector<PackDraft> drafts;
    // What was published last: its code, and the edit code to be shown once.
    std::string published, edit_code;
    int published_version = 0;
    bool edit_code_kept = true;   // false: it could not be written down on the console
};
struct PackNotice
{
    int version = 0, statement_version = 0;
    std::string text, statement, anonymous; // English
};

// Everything here returns at once. The work is done one piece at a time beside the menu; state() says how it goes. A new
// question takes the place of an older one that was not answered yet.
class PackServices
{
  public:
    virtual ~PackServices() = default;
    virtual const PackState &state() = 0; // each frame while a page of it shows
    virtual bool agreed() = 0;            // the player has said yes to the notice
    virtual PackNotice notice() = 0;      // the app's own, or a newer one once refresh_notice() has brought it
    virtual void refresh_notice() = 0;
    virtual bool agree(int version) = 0;
    virtual void list(PackShelf shelf, const std::string &what, int page) = 0; // what: the words searched
    virtual void list_game(std::uint64_t title_id) = 0;
    virtual void look(const Pack &pack) = 0;
    virtual void take() = 0; // the one looked at, or its update
    virtual void remove(const std::string &code) = 0;
    virtual void report(const std::string &code, int reason) = 0; // 0 a copied name, 1 offensive, 2 its trophies are wrong, 3 not theirs to share
    virtual void read_drafts() = 0;
    // code: empty for a new pack, else one of the player's own, which gets a new version. name: empty for the file's own.
    virtual void publish(const std::string &file, const std::string &name, const std::string &code, int statement) = 0;
    virtual void erase(const std::string &code) = 0;
    virtual void cancel() = 0;            // the pages were left; what is being sent goes on
    virtual std::string folder() = 0;     // where the player's files go
    virtual std::string address() = 0;    // the page for a computer or a phone
    // Typed on the system keyboard: words to search, or a pack's name. nullopt: cancelled.
    virtual std::optional<std::string> ask(bool name, const std::string &now, const std::atomic<bool> &stop) = 0;
};

} // namespace pe::ui
