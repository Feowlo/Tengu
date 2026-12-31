// EglantinePS5 - Sample data for the launcher preview on a PC (no console, no game files).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "fake_packs.hpp"
#include "fake_reports.hpp"
#include "pe/core/strings.hpp"
#include "pe/ui/look_style.hpp"
#include "pe/ui/services.hpp"

#include <fstream>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pe::host
{

// A made-up library: invented titles with drawn covers, settings kept in memory.
class FakeServices final : public ui::Services
{
  public:
    // covers_directory receives one drawn cover per sample game.
    explicit FakeServices(const std::string &covers_directory);

    // What the preview varies between pictures.
    bool setup_ready = true;
    bool no_games = false;
    bool keys_ready = true; // without keys and firmware only unencrypted games start
    std::string launch_error;
    std::string crash_report; // the previous run's crash report, when it left one
    bool has_history = true;
    bool import_available = true;
    ui::SaveSource import_source = ui::SaveSource::ryujinx;
    unsigned connected_controllers = 0b0011;
    Eden::Multiplayer::Snapshot room;
    Eden::Multiplayer::Connection last_room_connection;
    Eden::Multiplayer::Connection saved_room{"127.0.0.1", 24872, "PlayerPS5", "private-secret"};
    Eden::Multiplayer::RoomDirectory directory{{
        {"Community racing", "Kart Carnival 8 Deluxe", "192.0.2.1", 24872, 3, 8, false, true},
        {"Friends' island", "Harbor Village: New Shores", "192.0.2.2", 24872, 2, 8, true, true},
        {"Another protocol", "Other game", "192.0.2.3", 24872, 0, 8, false, false}}, {}, 0};
    Eden::Multiplayer::RoomDirectory public_rooms(const std::atomic<bool>&) override { return directory; }
    Eden::Multiplayer::Snapshot room_status() override { return room; }
    Eden::Multiplayer::Connection room_connection() override { return saved_room; }
    void remember_room(const Eden::Multiplayer::Connection& connection, bool private_room) override {
        if (private_room) saved_room = connection;
        else saved_room.nickname = connection.nickname;
    }
    bool connect_public_room(const Eden::Multiplayer::Connection& connection) override {
        remember_room(connection, false);
        last_room_connection = connection;
        room = {Eden::Multiplayer::Phase::Connecting, {}, {}, {}};
        return true;
    }
    bool connect_room(const Eden::Multiplayer::Connection& connection) override {
        saved_room = connection;
        last_room_connection = connection;
        room = {Eden::Multiplayer::Phase::Connecting, {}, {}, {}};
        return true;
    }
    void leave_room() override { room = {}; }
    bool can_launch_game() override {
        return room.phase == Eden::Multiplayer::Phase::Idle || room.phase == Eden::Multiplayer::Phase::Connected;
    }

    ui::Home home() override;
    std::string clock() override
    {
        return "21:47";
    }
    // 2026-12-18 21:47 UTC: the clock above, so "Played 2 hours ago" is the same in every picture.
    static constexpr std::int64_t kNow = 1797630420;
    std::int64_t now() override
    {
        return kNow;
    }
    // Made-up achievements: most samples have a list, Tiny Harbor (3) has none.
    ui::Achievements achievements(std::uint64_t title_id) override;
    bool set_achievement_aside(std::uint64_t, const std::string &, const std::string &id, bool aside) override
    {
        aside ? static_cast<void>(aside_.insert(id)) : static_cast<void>(aside_.erase(id));
        return true;
    }
    std::set<std::string> aside_;
    std::vector<ui::AchievementSave> achievement_games() override;
    bool version_saves = false; // PE_SHOTS=achievement-saves: the first game has a second save, the third two more
    unsigned achievements_read = 0;
    unsigned achievements_changed() override
    {
        return achievements_read;
    }
    ui::Achievements made_achievements(std::uint64_t title_id);
    FakeReports game_reports; // (PE_SHOTS=reports)
    ui::ReportServices *reports() override
    {
        return &game_reports;
    }
    FakePacks market; // (PE_SHOTS=packs)
    ui::PackServices *packs() override
    {
        return &market;
    }
    // Set (PE_SHOTS=trophies): the games with a list, each with so many won and so many there are, by tier; none unconfirmed.
    struct Won
    {
        std::array<int, 4> won, all;
    };
    std::vector<Won> won;
    // A history of play for the samples (by their name): the last played two hours ago and twelve
    // hours in all, the others longer ago; four were never played. Empty without a history.
    ui::PlayRecord play_time(std::uint64_t title_id) override
    {
        if (!has_history)
            return {};
        struct Played
        {
            const char *name;
            std::int64_t ago;
            std::uint64_t seconds;
            unsigned sessions;
        };
        static constexpr Played kPlayed[] = {
            {"Echoes of the Valley", 2 * 3600, 12 * 3600 + 20 * 60, 14},
            {"Kart Carnival Deluxe", 26 * 3600, 41 * 3600, 60},
            {"Starfall Odyssey", 3 * 86400, 7 * 3600 + 5 * 60, 9},
            {"Caf\xC3\xA9 Nocturne", 9 * 86400, 25 * 60, 1},
            {"Cloudline", 16 * 86400, 3 * 3600, 4},
            {"Ember Knights II", 40 * 86400, 96 * 3600, 70},
            {"Neon Drifters", 120 * 86400, 50 * 60, 2},
            {"Sky Shepherds", 400 * 86400, 30 * 3600, 22},
        };
        for (const ui::Game &game : games_)
            if (game.title_id == title_id)
                for (const Played &played : kPlayed)
                    if (game.name == played.name)
                        return {played.seconds, kNow - played.ago, played.sessions};
        return {};
    }
    unsigned controllers() override
    {
        return connected_controllers;
    }
    std::string version() override
    {
        return "v1.000.040";
    }
    // Whose look it is, that a preview of it has its character; else the first.
    std::string look_character(const std::string &look) const
    {
        if (!won.empty())
            return "street"; // (the achievements pages with the one who carries)
        for (const ui::LookStyle &each : ui::look_styles())
            if (look == each.id)
                return each.character;
        return "vesper";
    }
    // The people who play on the preview's console.
    std::vector<ui::Profile> people{{"Eden", true, {}, {}, 0, false, false}};
    std::vector<ui::Profile> profiles() override
    {
        if (const char *folder = std::getenv("PE_CHARACTERS"))
            for (ui::Profile &person : people)
            {
                person.pictures = {std::string(folder) + "/" + look_character(preferences_.surfaces) + "/profile.jpg"};
                for (const char *who : {"vesper", "coat", "emo", "hoodie", "jacket", "punk", "street"})
                    person.pictures.push_back(std::string(folder) + "/" + who + "/profile.jpg");
            }
        return people;
    }
    bool choose_profile(int index) override
    {
        if (index < 0 || index >= static_cast<int>(people.size()))
            return false;
        for (std::size_t i = 0; i < people.size(); ++i)
            people[i].playing = static_cast<int>(i) == index;
        return true;
    }
    int add_profile() override
    {
        if (people.size() >= 8)
            return -1;
        static constexpr const char *kNames[] = {"Marina", "Player 2", "Player 3", "Player 4",
                                                 "Player 5", "Player 6", "Player 7", "Player 8"};
        people.emplace_back().name = kNames[people.size() - 1];
        return static_cast<int>(people.size()) - 1;
    }
    bool rename_profile(int index, int step) override
    {
        if (index < 0 || index >= static_cast<int>(people.size()))
            return false;
        static constexpr const char *kNames[] = {"Eden", "Marina", "Player 1", "Player 2"};
        int at = 0;
        for (int i = 0; i < 4; ++i)
            if (people[static_cast<std::size_t>(index)].name == kNames[i])
                at = i;
        people[static_cast<std::size_t>(index)].name = kNames[((at + step) % 4 + 4) % 4];
        return true;
    }
    bool hide_profile(int index, bool hidden) override
    {
        people[static_cast<std::size_t>(index)].hidden = hidden;
        return true;
    }
    bool leave_out_profile(int index, int other, bool out) override
    {
        auto &list = people[static_cast<std::size_t>(index)].left_out;
        std::erase(list, other);
        if (out)
            list.push_back(other);
        return true;
    }
    bool remove_profile(int index) override
    {
        if (people.size() < 2 || index < 0 || index >= static_cast<int>(people.size()) ||
            people[static_cast<std::size_t>(index)].playing)
            return false;
        people.erase(people.begin() + index);
        return true;
    }
    // The pictures: the default one, the characters' (PE_CHARACTERS: art/characters), no own one.
    std::string typed_profile = "Alexandra";
    std::string figure_file(const std::string &character) override
    {
        const char *folder = std::getenv("PE_CHARACTERS");
        const std::string file = folder == nullptr || character.empty() ? std::string{} : std::string{folder} + "/" + character + "/figure.glb";
        return !file.empty() && std::ifstream{file}.good() ? file : std::string{};
    }
    std::string heaps_folder() override // PE_HEAPS: a folder
    {
        const char *folder = std::getenv("PE_HEAPS");
        return folder == nullptr ? std::string{} : std::string{folder};
    }
    std::string character_picture(const std::string &character, const std::string &name) override
    {
        const char *folder = std::getenv("PE_CHARACTERS");
        const std::string file = folder == nullptr || character.empty() ? std::string{} : std::string{folder} + "/" + character + "/" + name + ".png";
        return !file.empty() && std::ifstream{file}.good() ? file : std::string{};
    }
    std::optional<std::string> ask_profile_name(const std::string &, bool character, const std::atomic<bool> &) override
    {
        return character ? std::string{"Nox"} : typed_profile;
    }
    ui::NameResult name_profile(int index, const std::string &name) override
    {
        people[static_cast<std::size_t>(index)].name = name;
        return ui::NameResult::saved;
    }
    ui::NameResult name_character(int index, const std::string &name) override
    {
        people[static_cast<std::size_t>(index)].character = name;
        return ui::NameResult::saved;
    }
    bool choose_profile_picture(int index, int picture) override
    {
        people[static_cast<std::size_t>(index)].picture = picture;
        return true;
    }
    // A newer release for the preview to offer: handed over once. Installing it goes through its
    // phases a step per look (the launcher looks once a frame); update_fails ends it in a failure.
    std::string update_version;
    bool update_installable = true;
    // The sample release's notes, as the update check gives them; empty: a release without notes.
    std::string update_notes =
        "Warning: This is a pre-release. Your jailbreak environment must provide a local ELF loader on TCP port "
        "9021.\n\nThis version makes the menu faster to open and adds a few things players asked for.\n\n"
        "New features\n- Release notes in the update dialog, so you can see what changes before you update.\n"
        "- A clock in the game menu.\n- Faster scrolling in long game lists, with a letter jump on L2 and R2.\n\n"
        "Bug fixes and improvements\n- The menu opens about a second sooner on a cold start.\n"
        "- Covers no longer flicker when a list scrolls quickly.\n- A crash when a controller was disconnected "
        "during the loading screen is fixed.\n- Saves are written to a temporary file first, so a power loss "
        "while saving no longer damages them.\n- Better text fitting in Greek, Hungarian and Finnish.\n\n"
        "Note: Your settings, saves and profiles stay where they are; nothing needs to be moved.\n\n"
        "Upgrading\nCopy the PPSA73648 folder from the ZIP over the one you have, or install it from the "
        "update dialog. See the README for every step: "
        "https://example.org/README.md#updating\n\n"
        "Thanks\nThank you to everyone who tested this release and reported what they found.";
    bool update_notes_truncated = false;
    bool update_asked = false; // the offer comes from a check the player asked for
    bool update_fails = false;
    int update_steps = -1; // looks since start_update; -1: not begun
    bool update_cancelled = false;
    ui::UpdateCheck update_checked; // what Settings > Updates shows
    int update_checks_asked = 0;
    ui::UpdateCheck update_check() override
    {
        return update_checked;
    }
    void check_for_update() override
    {
        ++update_checks_asked;
        update_checked.state = ui::UpdateCheck::State::checking;
    }
    bool stable_note = false; // handed over once
    bool take_stable_note() override
    {
        return std::exchange(stable_note, false);
    }
    bool take_update(ui::UpdateOffer *offer) override
    {
        if (update_version.empty())
            return false;
        offer->version = update_version;
        offer->size = 38215192;
        offer->installable = update_installable;
        offer->notes = update_notes;
        offer->notes_truncated = update_notes_truncated;
        offer->asked = update_asked;
        update_version.clear();
        return true;
    }
    bool start_update() override
    {
        update_steps = 0;
        update_cancelled = false;
        return true;
    }
    ui::UpdateStatus update_status() override
    {
        ui::UpdateStatus status;
        if (update_steps < 0)
            return status;
        const int step = update_steps++;
        constexpr std::uint64_t kSize = 38215192;
        if (update_cancelled)
            status.phase = step < 20 ? ui::UpdatePhase::starting : ui::UpdatePhase::cancelled;
        else if (step < 40)
            status.phase = ui::UpdatePhase::starting;
        else if (step < 400)
        {
            status.phase = ui::UpdatePhase::downloading;
            status.total = kSize;
            status.done = kSize * static_cast<std::uint64_t>(step - 40) / 360;
        }
        else if (update_fails)
        {
            status.phase = ui::UpdatePhase::failed;
            status.error = "Download failed: the connection was lost";
        }
        else if (step < 520)
            status.phase = ui::UpdatePhase::unpacking;
        else
            status.phase = ui::UpdatePhase::ready;
        return status;
    }
    void cancel_update() override
    {
        update_cancelled = true;
        update_steps = 0;
    }
    bool apply_update() override
    {
        return update_steps >= 0;
    }
    void finish_update() override
    {
        update_steps = -1;
    }
    // Game files the preview takes away from the folder, as a player would by deleting them.
    std::vector<std::string> removed;
    bool game_exists(const std::string &file) override
    {
        return std::find(removed.begin(), removed.end(), file) == removed.end();
    }
    std::string launch_blocked(const std::string &file) override
    {
        if (keys_ready || file.ends_with(".nup") || file.ends_with(".dir"))
            return {};
        return fill(tr("This game is encrypted and needs keys and firmware: {0}"),
                        {fill(tr("Missing or empty keys/prod.keys in {0}."), {"/data/Tengu"})});
    }
    // Game versions (headless/game_versions.h): Sky Shepherds has two files, three updates (one of
    // them inside its second file), its DLC and the sample mods, and versions once has_versions is set.
    bool has_versions = false;
    // PS5 home screen tiles (Settings > PS5 home screen): available once has_home_tiles is set.
    bool has_home_tiles = false;
    bool home_tiles_all = false;
    ui::HomeTiles home_tiles() override
    {
        ui::HomeTiles tiles;
        tiles.available = has_home_tiles;
        tiles.all = has_home_tiles && home_tiles_all;
        tiles.tiles = tiles.all ? 8 : 0;
        return tiles;
    }
    bool set_home_tiles(bool all, std::string *message) override
    {
        if (!has_home_tiles)
            return false;
        home_tiles_all = all;
        if (message != nullptr)
            *message = all ? "Every game has a tile on the PS5 home screen." : "Tiles for every game turned off.";
        return true;
    }
    // The setup guide's key typed on the keyboard (nothing: cancelled).
    std::optional<std::string> typed_art_key;
    std::optional<std::string> ask_art_key(const std::string &, const std::atomic<bool> &) override
    {
        return typed_art_key;
    }
    std::optional<std::string> typed_name; // what the keyboard answers for a version's name
    ui::GameVersions game_versions(const std::string &file) override;
    bool set_game_versions(const std::string &file, const std::vector<ui::GameVersion> &list) override;
    bool choose_version(const std::string &file, const std::string &id) override;
    std::optional<std::string> ask_version_name(const std::string &, const std::atomic<bool> &) override
    {
        return typed_name;
    }
    ui::VersionCheck check_version(const std::string &file, const ui::GameVersion &version) override;
    bool set_mod_works_with(std::uint64_t, const std::string &name, const ui::WorksWith &works) override
    {
        works_with_[name] = works;
        return true;
    }
    static std::string shown_name(const std::string &name); // (PE_SAMPLE_BACKGROUNDS)
    std::vector<ui::Game> games() override
    {
        if (no_games)
            return {};
        std::vector<ui::Game> present;
        for (ui::Game game : games_)
            if (game_exists(game.file))
            {
                if (has_versions && game.name == "Sky Shepherds")
                {
                    game.versions = static_cast<int>(game_versions(game.file).list.size());
                    game.files = 2;
                }
                game.name = shown_name(game.name);
                present.push_back(game);
            }
        if (has_server)
            for (ui::Game game : remote_)
            {
                // With Office away, only Home's games are there.
                if (server_fails)
                    game.sources.erase(std::remove(game.sources.begin(), game.sources.end(), "Office"),
                                       game.sources.end());
                if (!game.sources.empty())
                    present.push_back(game);
            }
        std::sort(present.begin(), present.end(),
                  [](const ui::Game &a, const ui::Game &b) { return a.name < b.name; });
        return present;
    }
    std::string game_path(const std::string &file) override
    {
        return "/games/roms/" + file;
    }
    bool docked(std::uint64_t title_id) override;
    bool set_docked(std::uint64_t title_id, bool docked) override;
    ui::GameSettings game_settings(std::uint64_t) override
    {
        return game_settings_;
    }
    bool set_game_settings(std::uint64_t, const ui::GameSettings &settings) override
    {
        game_settings_ = settings;
        return true;
    }
    // What the keyboard gives the next time a game's RNG seed is asked for: a seed, -1 for a
    // text that is no seed, nothing for a cancelled keyboard.
    std::optional<std::int64_t> typed_seed;
    std::optional<std::int64_t> ask_seed(std::int64_t, const std::atomic<bool> &) override
    {
        return typed_seed;
    }
    ui::Preferences preferences() override
    {
        return preferences_;
    }
    bool set_preferences(const ui::Preferences &preferences) override
    {
        preferences_ = preferences;
        return true;
    }
    const std::vector<std::string> &resolution_labels() override;
    const std::vector<std::string> &resolution_keys() override;
    const std::vector<ui::VideoPreset> &video_presets() override;
    ui::VideoRecommendation video_recommendation(std::uint64_t title_id) override;
    int frame_gen_state() override
    {
        return 2; // (as on the console: its tab makes the row of tabs the longest there is)
    }
    const std::vector<std::string> &filter_labels() override;
    const std::vector<std::string> &language_labels() override;
    std::string language_region(int language) override;
    std::string setup_details() override;
    Report make_report(const std::vector<std::string> &, std::string *file) override
    {
        *file = "/data/Tengu/logs/report-to-share.txt";
        return Report::made;
    }
    bool folders(const std::string &directory, std::vector<std::string> *names) override;
    ui::FolderInfo folder_info(const std::string &directory) override;
    bool folders_to_ask = false; // PE_SHOTS=folders: two data folders, other emulators, games elsewhere
    std::vector<ui::DataFolder> data_folders() override
    {
        if (!folders_to_ask)
            return {};
        return {{"/data/Tengu", 12, 9, true}, {"/data/tengu", 3, 0, false}};
    }
    bool choose_data_folder(const std::string &) override { return true; }
    std::vector<ui::DataFolder> game_places() override
    {
        if (!folders_to_ask)
            return {};
        return {{files_folder(), 0, 0, true}, {"/data/eglantineps5", 12, 0, false}, {"/mnt/usb0/switch", 31, 0, false}};
    }
    std::vector<ui::OtherEmulator> other_emulators() override
    {
        if (!folders_to_ask)
            return {};
        return {{"EglantinePS5", "/data/eglantineps5", 12, 9, ui::OtherEmulator::Files::missing}, {"ProsperoEden", "/data/prosperoeden", 0, 3}};
    }
    bool can_copy_saves() override { return true; }
    std::string files_copy_folder() override { return files_from_; }
    bool set_files_copy_folder(const std::string &folder) override
    {
        files_from_ = folder;
        return true;
    }
    std::string save_copy_folder() override { return copy_from_; }
    bool set_save_copy_folder(const std::string &folder) override
    {
        copy_from_ = folder;
        return true;
    }
    bool move_games(const std::string &, std::string *message) override
    {
        *message = "Games moved: 12.";
        return true;
    }
    std::string copy_from_, files_from_;
    std::string files_folder() override
    {
        return "/mnt/ext1/eden";
    }
    std::string saved_files_folder() override
    {
        return saved_folder_;
    }
    std::string default_files_folder() override
    {
        return "/data/Tengu";
    }
    bool set_files_folder(const std::string &directory) override
    {
        saved_folder_ = directory;
        return true;
    }
    int filesystem_access() override
    {
        return 0;
    }
    bool save_transfer_available() override
    {
        return import_available;
    }
    ui::SaveSource save_import_source(std::uint64_t) override
    {
        return import_source;
    }
    bool save_import(std::uint64_t, std::string *message) override
    {
        *message = tr("Imported. The save it replaced was backed up.");
        return true;
    }
    bool save_export(std::uint64_t, std::string *message) override
    {
        *message = fill(tr("Exported to {0}."), {"save-export/0100A00B00003000-20261001-213000"});
        return true;
    }
    // Sample mods, for two of the games: three, the second switched off, the third with cheats
    // chosen one by one (its two frame rates replace each other); none when has_mods is cleared.
    bool has_mods = true;
    bool mods_everywhere = false;     // every game has the sample mods
    bool has_paused_download = false; // one download was paused
    std::vector<ui::PausedDownload> paused_downloads() override
    {
        if (!has_paused_download)
            return {};
        return {{"job-1", "bright-meadows-hd.zip", "github.com", 800ull << 20, 120ull << 20}};
    }
    bool delete_paused_download(const std::string &) override
    {
        has_paused_download = false;
        return true;
    }
    bool install_mod_source(const std::string &url) override
    {
        install_ = {};
        install_.stage = ui::ModInstall::Stage::confirm;
        install_.mod = browse_mod_;
        install_.source = url;
        install_.warning = std::string(tr("GameBanana has not scanned this file. It is checked here before it is installed.")) +
                           "\n" +
                           tr("The PS5's browser opens the page. Do what the page asks for, such as a wait or a check that you "
                              "are human, then press its download button. The browser may say that it cannot save the file. "
                              "That is fine: " EDEN_APP_NAME " takes over and comes back by itself. To come back yourself, press the "
                              "PS button and choose " EDEN_APP_NAME ". While this runs, " EDEN_APP_NAME " looks in the browser for the "
                              "file's address, and for nothing else.");
        install_.yes = tr("Download");
        install_.no = tr("Don't download");
        ++browse_revision_;
        return true;
    }
    void confirm_mod_install(bool go) override
    {
        if (go && !install_.source.empty())
        {
            install_.stage = ui::ModInstall::Stage::choose;
            install_.choices = {"bright-meadows.zip  \xC2\xB7  96 MB  \xC2\xB7  github.com",
                                "bright-meadows-4k.7z  \xC2\xB7  410 MB  \xC2\xB7  github.com",
                                "soft-water-only.rar  \xC2\xB7  12 MB  \xC2\xB7  github.com"};
        }
        else
            install_ = {};
        ++browse_revision_;
    }
    void choose_mod_file(int) override
    {
        install_ = {};
        ++browse_revision_;
    }
    unsigned browse_revision_ = 1;
    std::uint64_t browse_mod_ = 0;
    ui::ModInstall install_;
    std::string picture(int which) const; // a sample game's cover
    std::vector<ui::Mod> mods(std::uint64_t) override;
    bool set_mod_enabled(std::uint64_t, const std::string &name, bool enabled) override;
    // Made-up clashes among the sample items, for the pictures.
    bool sample_clashes = false;
    ui::ClashState clashes(std::uint64_t) override
    {
        if (!sample_clashes)
            return {};
        return {true,
                false,
                {{"Starter pack", "Moon jump", true, "Infinite health",
                  tr("Both write to the same place in the game's memory."), {{"Starter pack", "Infinite health"}}},
                 {"Starter pack", "All items", false, "60 FPS", tr("One's cheat changes code that the other one changes too."), {}},
                 {"Sharper textures", "", true, "60 FPS", tr("Both change the same part of the game's code."),
                  {{"60 FPS", ""}}}}};
    }
    unsigned clash_revision() override
    {
        return sample_clashes ? 1u : 0u;
    }
    bool set_cheat_enabled(std::uint64_t, const std::string &mod, const std::string &cheat,
                           bool enabled) override;
    // One Mods switch for every sample game.
    bool mods_enabled(std::uint64_t) override
    {
        return mods_enabled_;
    }
    bool set_mods_enabled(std::uint64_t, bool enabled) override
    {
        mods_enabled_ = enabled;
        return true;
    }
    // The mods browser and its switches, with made-up mods and the sample covers as pictures.
    bool cheats_shown = true, sensitive_shown = false;
    bool show_sensitive_mods() override
    {
        return sensitive_shown;
    }
    bool set_show_sensitive_mods(bool on) override
    {
        sensitive_shown = on;
        return true;
    }
    // Games and mods that can take less room (pe/ui/space.cpp): two games, and every game's mods.
    ui::SpaceJob space;
    bool compress_new = false;
    ui::GameSpace game_space(const std::string &file) override
    {
        if (one_file && has_versions)
            return {false, 0, 0, 0, 0, {{(3u << 26) | (1u << 20), 1900000000ull}, {(2u << 26) | (2u << 20), 740000000ull}}};
        if (measured && has_versions)
            return {false, 0, 0, 16930000000ull, 9630000000ull, {}};
        if (games_.size() < 2 || (file != games_[0].file && file != games_[1].file))
            return {};
        return {true, file == games_[0].file ? 5617000000ull : 734003200ull, 9200000000ull, 0, 0, {}};
    }
    // A game measured as one file, that one file with the old ones beside it, and without them.
    bool measured = false, one_file = false, old_there = false;
    ui::OldFiles old_files(const std::string &) override
    {
        if (!old_there)
            return {};
        return {{"Sky Shepherds.nsp", "Sky Shepherds 3.0.3.nsp", "Sky Shepherds 4.0.1.nsp"}, 16930000000ull, 9630000000ull, false};
    }
    bool join_game(const std::string &, const std::string &name, std::uint64_t) override
    {
        ask(tr("As one file with its updates"), name, 7300000000ull, 340.0);
        job.note = tr("The files it is made of stay until you delete them.");
        return true;
    }
    bool take_out_update(const std::string &, const std::string &shown, std::uint32_t) override
    {
        ask(tr("Remove an update"), shown, 740000000ull, 95.0);
        job.note = tr("It is gone for good then. Save data stays.");
        return true;
    }
    // A drive is plugged in; the game's file is there already.
    bool drive_there = false;
    std::vector<ui::MovePlace> move_places(const std::string &) override
    {
        return drive_there ? std::vector<ui::MovePlace>{{0, 151900000000ull}, {1, 0}} : std::vector<ui::MovePlace>{};
    }
    std::vector<ui::MoveItem> move_items(const std::string &, int) override
    {
        using Kind = ui::MoveItem::Kind;
        return {{Kind::game, "Sky Shepherds.nsp", "a", 9630000000ull, true, "Sky Shepherds (2).nsp"},
                {Kind::update, "Sky Shepherds 4.0.1.nsp", "b", 1900000000ull, false, {}},
                {Kind::mod, "Sharper textures", "c", 0, true, "Sharper textures (2)"}};
    }
    std::vector<ui::MoveItem> moved;
    bool move_game(const std::string &, const std::string &name, int, const std::vector<ui::MoveItem> &items) override
    {
        moved = items;
        ask(tr("Move the game"), name, 11530000000ull, 210.0);
        job.note = tr("Don't unplug the drive until this is finished.");
        return true;
    }
    ui::UpdateUses update_uses(const std::string &, std::uint32_t) override { return {"Challenge run", "Sharper textures"}; }
    ui::ModsSpace mods_space(std::uint64_t) override
    {
        return {true,
                {{"Sharper textures", 3400000000ull, 541000000ull, 0, false}, {"Starter pack", 120000000ull, 0, 31000000ull, true}},
                {{}, 3520000000ull, 541000000ull, 31000000ull, true}};
    }
    ui::SpaceJob space_job() override { return space; }
    // A long job (pe/ui/job.cpp): asked for here, moved on by the preview.
    ui::LongJob job;
    bool ask(const char *title, const std::string &shown, std::uint64_t saving, double seconds)
    {
        job = {};
        job.stage = ui::JobStage::asking;
        ++job.number;
        job.title = title;
        job.name = shown;
        job.possible = true;
        job.saving = saving;
        job.needed = 9200000000ull;
        job.left = seconds;
        return true;
    }
    ui::LongJob long_job() override { return job; }
    bool long_job_running() override { return job.stage == ui::JobStage::running; }
    void start_long_job() override
    {
        job.stage = ui::JobStage::running;
        job.item = "Sharper textures";
        job.done = 3100000000ull;
        job.total = 8900000000ull;
        job.part = 0.348;
        job.speed = 118e6;
        job.left = 410.0;
    }
    void cancel_long_job() override
    {
        job.stage = ui::JobStage::ended;
        job.well = false;
        job.message = tr("Stopped. What was done stays.");
    }
    void close_long_job() override { job.stage = ui::JobStage::none; }
    void continue_long_job() override { ask(tr("Compress mods"), "Sky Shepherds", 541000000ull, 65.0); }
    void forget_long_job() override { job = {}; }
    bool shrink_games(const std::vector<std::string> &, const std::string &shown) override
    {
        ask(tr("Make this game smaller"), shown, 5617000000ull, 190.0);
        job.note = tr("After that, the game can only be played with its newest update.");
        return true;
    }
    bool pack_mods(std::uint64_t, const std::vector<std::string> &, bool, const std::string &shown) override
    {
        return ask(tr("Compress mods"), shown, 541000000ull, 4100.0);
    }
    bool measure_game(const std::string &file, const std::string &, std::uint64_t) override
    {
        space.busy = true;
        space.file = file;
        space.percent = 12;
        return true;
    }
    void stop_space_job() override
    {
        space.busy = false;
        ++space.finished;
        space.well = false;
        space.message = tr("Stopped. Nothing was changed.");
    }
    bool compress_new_mods() override { return compress_new; }
    bool set_compress_new_mods(bool on) override
    {
        compress_new = on;
        return true;
    }
    bool browse_offered(std::uint64_t) override
    {
        return true;
    }
    unsigned browse_revision() override
    {
        return browse_revision_;
    }
    ui::BrowseList browse_list() override;
    void browse_mod(std::uint64_t mod) override
    {
        browse_mod_ = mod;
        ++browse_revision_;
    }
    ui::BrowsePage browse_page() override;
    std::string browse_thumbnail(std::uint64_t mod, bool *) override
    {
        return picture(static_cast<int>(mod));
    }
    std::string browse_shot(int index) override
    {
        return picture(static_cast<int>(browse_mod_) + index);
    }
    bool install_mod(std::uint64_t) override
    {
        install_ = {ui::ModInstall::Stage::downloading, browse_mod_, 39ull << 20, 96ull << 20, {}, {}};
        if (browse_mod_ == 2) // (the other site: from the phone)
        {
            install_.received = 0;
            install_.phone = "http://192.168.1.20:47815/0123456789abcdef0123456789abcdef#0123456789abcdef0123456789abcdef";
        }
        ++browse_revision_;
        return true;
    }
    ui::ModInstall mod_install() override
    {
        return install_;
    }
    void cancel_mod_install() override
    {
        install_ = {};
        ++browse_revision_;
    }
    bool remove_mod(std::uint64_t, const std::string &) override
    {
        return true;
    }
    std::string mods_folder(std::uint64_t) override
    {
        return "mods/0100A00B00003000/";
    }
    bool make_mods_folder(std::uint64_t) override
    {
        return true;
    }
    bool load_image(const std::string &path, gfx::Image *image) override
    {
        return path.ends_with(".jpg") ? gfx::load_jpeg(path, image) : gfx::load_tga(path, image);
    }
    // The samples' wide art, made with them; the blurred cover for the game without (as the
    // console makes it: pe::gfx::blurred_backdrop).
    std::string background(std::uint64_t title_id, const std::string &cover) override
    { if (const char *art = std::getenv("PE_ART")) return art; 
        for (const ui::Game &game : games_)
            if (game.title_id == title_id && !game.background.empty())
                return game.background;
        (void)cover;
        return {};
    }
    std::string card(std::uint64_t title_id) override
    {
        if (const auto art = art_.find(title_id); art != art_.end())
            return art->second.sides[1].path;
        for (const ui::Game &game : games_)
            if (game.title_id == title_id)
                return game.card;
        return {};
    }

    // Game settings > Art, as the samples have it: most games matched clearly with SteamGridDB's
    // best shown; Kart Carnival Deluxe's cards scored too close to call; Echoes of the Valley has
    // no clear game (three to choose from) and no art yet. Try another shows another sample's
    // card; the upload page waits (upload_done: a picture arrived).
    ui::GameArt game_art(std::uint64_t title_id) override
    {
        return art_of(title_id);
    }
    bool art_needs_choice(std::uint64_t title_id) override
    {
        return art_of(title_id).needs_choice();
    }
    bool art_choose_game(std::uint64_t title_id, std::uint64_t game) override
    {
        ui::GameArt &art = art_of(title_id);
        for (const ui::ArtGameChoice &choice : art.choices)
            if (choice.id == game)
            {
                art.game = game;
                art.game_name = choice.name;
                art.game_chosen = true;
            }
        art.choices.clear();
        const std::string names[2] = {art.sides[0].folder_names, art.sides[1].folder_names};
        art.sides[1] = side(ui::ArtSide::Source::automatic, other_card(title_id, 0), 0, 4);
        art.sides[0] = side(ui::ArtSide::Source::automatic, {}, 0, 0);
        art.sides[0].folder_names = names[0];
        art.sides[1].folder_names = names[1];
        return said(art, "Art from " + art.game_name + " on SteamGridDB.");
    }
    bool art_try_another(std::uint64_t title_id, int kind) override
    {
        ui::GameArt &art = art_of(title_id);
        ui::ArtSide &shown = art.sides[kind];
        shown.pick = (shown.pick + 1) % std::max(2, shown.picks);
        shown.source = ui::ArtSide::Source::chosen;
        shown.unsure = false;
        if (kind == 1)
            shown.path = other_card(title_id, shown.pick);
        return said(art, std::string(kind == 0 ? "Another background is shown (" : "Another card is shown (") +
                             std::to_string(shown.pick + 1) + " of " + std::to_string(shown.picks) + "). It stays.");
    }
    bool art_keep(std::uint64_t title_id, int kind) override
    {
        ui::GameArt &art = art_of(title_id);
        art.sides[kind].source = ui::ArtSide::Source::chosen;
        art.sides[kind].unsure = false;
        return said(art, "Kept. The app won't replace it.");
    }
    // Which picture? asked about one game (asks_about) until it is answered.
    std::uint64_t asks_about = 0;
    int answered = -1;
    ui::ArtQuestion art_question(std::uint64_t title_id) override
    {
        if (asks_about == 0 || title_id != asks_about)
            return {};
        return {1, {other_card(title_id, 0), other_card(title_id, 1), other_card(title_id, 2), other_card(title_id, 3)}};
    }
    bool art_answer(std::uint64_t, int, int picture) override
    {
        asks_about = 0;
        answered = picture;
        return true;
    }
    bool art_reset(std::uint64_t title_id) override
    {
        art_.erase(title_id);
        return said(art_of(title_id), "Automatic again.");
    }
    ui::ArtUpload start_art_upload(std::uint64_t title_id, int kind, const std::string &) override
    {
        upload_title_ = title_id;
        upload_kind_ = kind;
        upload_ = {};
        upload_.state = ui::ArtUpload::State::waiting;
        upload_.url = "http://192.168.1.20:47815/4c1f9e0b7a2d36e8b5f1c0a9d4e7b263";
        return upload_;
    }
    ui::ArtUpload art_upload() override
    {
        if (upload_done && upload_.state == ui::ArtUpload::State::waiting)
        {
            upload_.state = ui::ArtUpload::State::done;
            ui::GameArt &art = art_of(upload_title_);
            art.sides[upload_kind_].source = ui::ArtSide::Source::uploaded;
            art.sides[upload_kind_].unsure = false;
            if (upload_kind_ == 1)
                art.sides[1].path = other_card(upload_title_, 3);
            said(art, upload_kind_ == 0 ? "Your background is shown." : "Your card is shown.");
        }
        return upload_;
    }
    void stop_art_upload() override
    {
        upload_ = {};
    }
    bool upload_done = false;
    // The API key's page: `sent_key` is what a phone sends next; `browser_opens` whether the console's opens.
    ui::ArtUpload start_key_page() override
    {
        return start_art_upload(0, 0, {});
    }
    std::optional<std::string> take_art_key() override
    {
        return std::exchange(sent_key, std::nullopt);
    }
    bool open_page_here() override
    {
        return browser_opens;
    }
    std::optional<std::string> sent_key;
    bool browser_opens = false;

    // Two download sources, "Home" with three games and "Office" with two (one of them Home's
    // too); a download moves a step each time the queue is looked at (the launcher looks four
    // times a second) and the game then joins the library. server_fails: Office cannot be
    // reached; download_fails: a download stops part way.
    bool has_server = false;
    bool server_fails = false;
    bool download_fails = false;
    ui::Sources sources() override;
    void refresh_sources() override
    {
        ++generation_;
    }
    bool download(const ui::Game &game, int source, bool first) override;
    bool cancel_download(const std::string &key) override;
    std::vector<ui::Download> downloads() override;
    // The queue as it is, without moving it on (for the preview to look at).
    const std::vector<ui::Download> &downloads_now() const
    {
        return queue_;
    }
    bool delete_game(const ui::Game &game, std::string *message) override;

    // The profile syncs its save data (save_sync_on); a sync takes a few looks of the launcher.
    // save_sync_conflict: both sides changed; save_sync_fails: the server cannot be reached.
    // played(): a game just ended, its save data goes up once the menu is back.
    bool save_sync_on = false;
    bool save_sync_conflict = false;
    bool save_sync_fails = false;
    bool save_sync_too_old = false; // the server runs RomM 4.9.2
    bool save_sync_wanted(const std::string &) override
    {
        return save_sync_on;
    }
    void start_save_sync(const std::string &file, bool before) override;
    ui::SaveSync save_sync() override;
    void choose_save_data(ui::SaveChoice choice) override;
    void end_save_sync() override
    {
        if (sync_.stage == ui::SaveSyncStage::done || sync_.stage == ui::SaveSyncStage::failed)
            sync_ = {};
    }
    void stop_save_sync() override
    {
        sync_ = {};
    }
    void played(const std::string &name);

    // Settings > Save sync: two profiles (the second paired with Home), two servers to pair with;
    // a pairing is approved after a few looks.
    ui::SaveSyncSetup save_sync_setup() override;
    std::vector<ui::PairServer> pair_servers() override
    {
        return {{"Home", "http://192.168.1.20:3000"}, {"Office", "https://games.example.org"}};
    }
    bool start_pairing(int profile, int server) override;
    ui::PairingStatus pairing() override;
    void cancel_pairing() override
    {
        pair_ = {};
    }
    bool unlink_profile(int profile) override;

  private:
    static ui::ArtSide side(ui::ArtSide::Source source, std::string path, int pick, int picks)
    {
        ui::ArtSide shown;
        shown.source = path.empty() && source != ui::ArtSide::Source::none ? ui::ArtSide::Source::none : source;
        shown.path = std::move(path);
        shown.pick = pick;
        shown.picks = picks;
        return shown;
    }
    // Another sample's card, for Try another and the upload.
    std::string other_card(std::uint64_t title_id, int step) const
    {
        std::vector<std::string> cards;
        for (const ui::Game &game : games_)
            if (!game.card.empty() && game.title_id != title_id)
                cards.push_back(game.card);
        return cards.empty() ? std::string{} : cards[static_cast<std::size_t>(step + 1) % cards.size()];
    }
    bool said(ui::GameArt &art, const std::string &message)
    {
        art.message = message;
        art.message_warning = false;
        art.serial = ++art_serial_;
        return true;
    }
    ui::GameArt &art_of(std::uint64_t title_id)
    {
        if (const auto found = art_.find(title_id); found != art_.end())
            return found->second;
        ui::GameArt art;
        art.downloads = true;
        art.folder = "/data/Tengu/covers";
        for (const ui::Game &game : games_)
            if (game.title_id == title_id)
            {
                if (game.name == "Echoes of the Valley")
                {
                    art.choices = {{11, "Echoes of the Valley", 2019, false},
                                   {12, "Echoes of the Valley: Remastered", 2023, true},
                                   {13, "Echoes of the Valley (2008)", 2008, false}};
                    art.why = "3 games of this name, 1 verified: not sure which";
                    break;
                }
                art.game = 5000 + (title_id >> 16 & 0xff);
                art.game_name = game.name;
                art.sides[0] = side(ui::ArtSide::Source::automatic, game.card.empty() ? std::string{} : game.background, 0, 6);
                art.sides[1] = side(ui::ArtSide::Source::automatic, game.card, 0, 5);
                if (game.name == "Kart Carnival Deluxe")
                    art.sides[1].unsure = true;
            }
        for (int kind = 0; kind < 2; ++kind)
        {
            const char hex[] = "0123456789ABCDEF";
            std::string key;
            for (int shift = 60; shift >= 0; shift -= 4)
                key += hex[(title_id >> shift) & 15];
            art.sides[kind].folder_names = key + (kind == 0 ? "-background.jpg" : "-card.jpg");
        }
        return art_.emplace(title_id, std::move(art)).first->second;
    }
    std::map<std::uint64_t, ui::GameArt> art_;
    unsigned art_serial_ = 0;
    ui::ArtUpload upload_;
    std::uint64_t upload_title_ = 0;
    int upload_kind_ = 0;
    ui::PairingStatus pair_;
    int pair_looks_ = 0;
    int pair_profile_ = 0;
    std::vector<std::string> linked_{"", "kids @ http://192.168.1.20:3000"};
    ui::SaveSync sync_;
    int sync_looks_ = 0;
    std::vector<ui::Game> remote_; // the sources' games not on the console
    std::vector<ui::Download> queue_;
    // Where a download that goes on was (verifying reads up to there first), by its key.
    std::vector<std::pair<std::string, std::uint64_t>> going_on_;
    std::uint64_t generation_ = 1;
    std::vector<ui::Game> games_;
    std::vector<std::uint64_t> handheld_;
    ui::GameSettings game_settings_;
    ui::Preferences preferences_;
    std::string saved_folder_;
    std::vector<std::uint64_t> modded_; // the games that have the sample mods
    std::vector<std::string> mods_off_{"Sharper textures"};
    std::vector<std::string> cheats_on_{"60 FPS"};
    bool mods_enabled_ = true;
    std::map<std::string, ui::WorksWith> works_with_; // the mods' Works with
    bool reading_mods_ = false;
    std::vector<ui::GameVersion> versions_; // as stored: names empty unless the player gave one
    std::string versions_last_;
    int versions_next_ = 1;
};

} // namespace pe::host
