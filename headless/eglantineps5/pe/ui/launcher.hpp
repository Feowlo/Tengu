// EglantinePS5 - The launcher: home, library, settings and their dialogs.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/audio/sounds.hpp"
#include "pe/ui/achievement_view.hpp"
#include "pe/ui/packs.hpp"
#include "pe/ui/components.hpp"
#include "pe/ui/paint_page.hpp"
#include "pe/ui/qr_code.hpp"
#include "pe/ui/report_page.hpp"
#include "pe/ui/row_arrivals.hpp"
#include "pe/ui/settings_page.hpp"
#include "pe/ui/tab_bar.hpp"
#include "pe/ui/user_page.hpp"
#include "pe/ui/widgets.hpp"

#include <array>
#include <deque>
#include <future>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace pe::ui
{

// Every screen of the launcher as one state machine. The frontend feeds it
// pressed buttons and frame time, draws its list and plays its cues; it ends
// when a game is chosen (and the closing animation has run).
class Launcher
{
  public:
    // first_start: the app just opened (false after returning from a game).
    Launcher(Services &services, Textures &textures, const Fonts &fonts, bool first_start);
    ~Launcher();
    Launcher(const Launcher &) = delete;
    Launcher &operator=(const Launcher &) = delete;

    void press(Key key);
    // A button let go (only the shoulder buttons matter: a tab bar's glyph pops while its one is held).
    void release(Key key);
    void update(float dt);
    void draw(gfx::DrawList &list);

    // The sounds asked for since the last call.
    std::vector<audio::CueEvent> take_cues();
    // Settings > Controls > Menu vibration: 0 off, 1 light, 2 normal, 3 strong. The frontend plays the
    // frame's cues in the controller too (cue_feel.hpp).
    int menu_rumble() const
    {
        return prefs_.menu_rumble;
    }
    // The overlay (Settings > Video), which the frontend draws over the page as over a game.
    struct Overlay
    {
        bool shown;
        int fields, size, corner;
    };
    Overlay overlay() const
    {
        return {prefs_.hud, prefs_.hud_fields, prefs_.hud_size, prefs_.hud_corner};
    }
    // Launcher sound level (0-100) as set in Settings > Audio.
    int menu_volume() const
    {
        return prefs_.menu_volume;
    }
    // The sound set in use, by id (tokens.hpp kSoundSets; Settings > Audio > Interface sounds).
    const std::string &interface_sounds() const
    {
        return prefs_.interface_sounds;
    }
    // The launcher's music as set in Settings > Audio: the menus' (tokens.hpp kMenuMusic) and
    // Home's (kHomeMusic), each the pieces ticked or, with none, a row alone or silence; and their volume
    // (0-100). The frontend plays them.
    int menu_pieces() const
    {
        return prefs_.menu_pieces;
    }
    int menu_music() const
    {
        return prefs_.menu_music;
    }
    int home_pieces() const
    {
        return prefs_.home_pieces;
    }
    int home_music() const
    {
        return prefs_.home_music;
    }
    // The piece highlighted in Settings > Audio's music lists, to hear in place of the page's own
    // music; none once the list is gone or a game is to start.
    MusicPreview music_preview() const
    {
        if (!done_ && modal_ == Modal::setup && setup_heard_ >= 0 && setup_index_ < static_cast<int>(setup_ids_.size()))
        {
            const std::string &step = setup_ids_[static_cast<std::size_t>(setup_index_)];
            if (step == "home-music")
                return {MusicRow::home, setup_heard_};
            if (step == "menu-music")
                return {MusicRow::menu, setup_heard_};
        }
        if (done_ || screen_ != Screen::settings || modal_ != Modal::none)
            return {};
        return settings_page_.music_preview();
    }
    int music_volume() const
    {
        return prefs_.music_volume;
    }
    // For the PC preview's scripted walk: what is on screen. A dialog's name, else the page's,
    // with the category of Settings or of a game's settings ("settings/Audio", "game/Mods").
    std::string showing() const;
    // And the label of the row focused inside that category ("" in the column, or elsewhere).
    std::string focused() const;
    // Which music the page shown asks for: Home's on Home (and under the small dialogs that rise
    // over it: a game's versions to choose from, a download, an update), the menus' everywhere
    // else: the Library, Settings, Files, Language, About, and over Home a game's own settings,
    // its mods, the mapping, Profiles, the version editor, the setup guide and the other pages that
    // fill the screen.
    bool on_home_page() const
    {
        switch (modal_)
        {
        case Modal::none:
        case Modal::update:
        case Modal::download:
        case Modal::source:
        case Modal::save_sync:
        case Modal::preparing:
        case Modal::version_pick:
        case Modal::start_memory:
            return screen_ == Screen::home;
        default:
            return false;
        }
    }
    // The size the picture is put out at, as set in Settings > Video (Preferences::output). The
    // frontend opens its display again when it changes, and then names its new font texture.
    int output() const
    {
        return prefs_.output;
    }
    void set_font_texture(std::uint32_t texture)
    {
        fonts_.texture = texture;
    }
    // While something is in front of the launcher (the start animation): no dialog or notice opens
    // by itself. Set before update().
    void hold_back(bool held)
    {
        held_back_ = held;
    }
    bool done() const
    {
        return done_;
    }
    // Empty until a game is chosen.
    const std::string &selected_game() const
    {
        return selected_game_;
    }
    // Whether that game was started from the Library page (else from Home).
    bool launched_from_library() const
    {
        return launched_from_library_;
    }
    // Opens on the Library, with the last game played chosen, instead of Home: where a game that
    // did not start was started from (headless/boot_monitor.h). Right after construction.
    void open_on_library();
    // Opens with the version picker of a game (its file) over Home: a PS5 home screen tile of a game
    // with several versions (headless/game_versions.h). Nothing when it has fewer than two.
    void ask_version(const std::string &file);
    // Opens with the question whether a game (its file) starts though the console has too little memory
    // free (headless/start_memory.h), both in MiB (start_memory.cpp).
    void ask_start_memory(const std::string &file, long free_mib, long wanted_mib);
    // The launcher ended for the app to start again.
    bool restart_wanted() const { return restart_wanted_; }
    // Whether the game chosen was started by that question's "Start anyway".
    bool started_short_of_memory() const;

  private:
    enum class Screen : std::uint8_t
    {
        home,
        library,
        settings,
        files,
        language,
        credits,
        about,
        achievements, // all games' achievements (achievements.cpp)
    };
    enum class Modal : std::uint8_t
    {
        none,
        game,         // a game's own settings: a settings page (settings_model.cpp)
        mods,         // a game's mods, opened from its settings
        mapping,      // the button mapping: Settings > Controls', or a game's own
        profiles,     // the users' page: from the top left corner, or Settings > Users (profiles.cpp)
        update,       // a newer release of the app: install it or not (update.cpp)
        download,     // a game from a download source, started once it is downloaded (remote.cpp)
        source,       // which source a game is downloaded from, when several have it (remote.cpp)
        sources,      // Settings > Downloads: the download sources and the queue (remote.cpp)
        save_sync,    // a game's save data synced before it starts, or a conflict after (save_sync.cpp)
        sync_setup,   // Settings > Save sync: the profiles and their servers (pairing.cpp)
        pairing,      // a profile paired with a server by a QR code (pairing.cpp)
        multiplayer,
        preparing,    // a game on a network share, read before it starts (remote.cpp)
        version_pick, // a game's versions: which one starts, add, edit (versions.cpp)
        version_edit, // one version (versions.cpp)
        setup,        // the setup guide: a few useful options, one step at a time (setup.cpp)
        art,          // a game's own picture: the upload page's QR code and the covers folder (art.cpp)
        art_key,      // the SteamGridDB API key: its page's QR code, this console's browser, the keyboard (art.cpp)
        achievements, // a game's achievements (achievements.cpp)
        art_question, // which of several pictures that fit a game equally well (art_question.cpp)
        start_memory, // too little memory free for a game: start it anyway? (start_memory.cpp)
        restart,      // a change needs the app to start again: now or later (restart.cpp)
        packs,        // trophy packs that players made (packs.cpp)
        space,        // a game or its mods made to take less room: which, and the question (space.cpp)
        job,          // a long job: the question before it, its course, its end; nothing else meanwhile (job.cpp)
        check,        // damaged games and mods: what to do about them (check.cpp)
        report,       // how well a game runs, for others to read (report_page.cpp)
        crash_question, // may crash reports be sent? (report_page.cpp)
    };
    // Why the setup guide is open: a new install, options a newer version added, or Settings >
    // Setup guide (every step again).
    enum class SetupMode : std::uint8_t
    {
        first,
        news,
        again,
    };
    // The update dialog's steps: the offer, installing, stopping it, closing for the helper to
    // finish, and a failure.
    enum class UpdateStage : std::uint8_t
    {
        offer,
        notes, // the release notes, opened from the offer
        working,
        cancelling,
        closing,
        failed,
    };

    // ---- shell (launcher.cpp) ----
    // way: see CueEvent; a move without one goes the way of the button pressed.
    void cue(audio::Cue value, int way = 0);
    // sound: Cue::open going forward, Cue::back going back; the page bar (L1/R1) plays Cue::page either way
    void open(Screen screen, bool forward, bool page_bar = false);
    // Opens a screen as its way in does (the Library reads its list, Settings the preferences).
    void go_to(Screen screen, bool forward, bool page_bar = false);
    // ---- the page bar: Home, Library, Settings, About; L1 and R1 go along it (launcher.cpp) ----
    static constexpr int kPages = 6;
    // The page a screen belongs to (the pages under Settings are Settings'); a page's screen.
    static int page_of(Screen screen);
    static Screen page_screen(int page);
    // A page of the bar itself (not one of the pages under Settings, which have their own title).
    static bool top_level(Screen screen)
    {
        return screen != Screen::files && screen != Screen::language;
    }
    // L1 (-1) or R1 (1): the page before or after; at either end nothing happens (it does not wrap).
    void switch_page(int delta);
    void draw_page_bar(Canvas &c);
    // The page bar with the focus (Up from a page's top): Left/Right move its pill, Cross or Down
    // open that page, Circle gives the focus back.
    // Up from a page's top, or Circle where nothing is left to go back to; Circle again returns to the page as it was.
    void to_page_bar(Key key);
    void press_page_bar(Key key);
    // The hint bar's hints while the page bar has the focus.
    std::vector<Hint> page_bar_hints() const;
    void open_modal(Modal modal);
    void close_modal();
    void say(const std::string &text, bool warning = false);
    // Starts a game: its save data is synced first when the profile syncs it (save_sync.cpp).
    void launch(const std::string &file, const std::string &title, const std::string &cover);
    // Starts it now.
    void start_game(const std::string &file, const std::string &title, const std::string &cover);
    void launch_game(const std::string &file, const std::string &title, const std::string &cover);
    // A game on a network share: read before it starts, with a screen that says how far it is.
    void begin_prepare(const std::string &file, const std::string &title, const std::string &cover);
    void update_prepare(float dt);
    void draw_prepare(Canvas &c, float open);
    void draw_screen(Canvas &c, Screen screen);
    void draw_frame(Canvas &c, const char *title, const char *copy);
    void draw_footer(Canvas &c, const Hint *hints, int count);
    void draw_launch(Canvas &c);
    // The notification of a newer release the app cannot install itself, at the top right for ten
    // seconds.
    void draw_update_notice(Canvas &c);
    // quiet: a change that shows at once needs no "Saved" line.
    bool save_preferences(bool quiet = false);
    // Shows the launcher as the preferences' accessibility switches say.
    void apply_look();

    // ---- home (home.cpp) ----
    void press_home(Key key);
    void update_controllers(float dt);
    void draw_home(Canvas &c);
    void draw_controllers(Canvas &c);
    void open_library_at_last();
    void open_library_at(const std::string &file);
    // A game's settings from Home: the Library on the game, its settings over it.
    void open_home_game_settings(const std::string &file);
    // Home's row: every game on the console, the most recently played first (Services::play_time),
    // then the ones played before play time was kept (the recent games), then the others by name.
    struct HomeEntry
    {
        std::string file;
        std::string title;
        std::string cover;
        std::uint64_t title_id = 0;
    };
    // Made again only when the games or the home screen's content change (home_cache_valid_).
    const std::vector<HomeEntry> &home_entries() const;
    // "Played 2 hours ago  /  12 h in total", or "Not played yet" (Services::play_time).
    std::string played_line(std::uint64_t title_id);
    // The card and the art behind show home_entries()[index] (they cross-fade to it).
    void show_home_game(int index);
    // Left / Right on the row: the game `index` comes onto the card (the row slides), and shows.
    void slide_home_row(int index);
    // A game's mode ("Docked" / "Handheld"), read once per game shown; home_summary_own_ is how
    // many of its settings are its own (0: it follows Settings).
    const std::string &home_summary(const std::string &file, std::uint64_t title_id);
    // The art of the game the card shows, over the whole screen behind the page bar.
    std::string home_second_line(const HomeEntry &entry, bool *warning) const; // under the play time: what is wrong, or ""
    bool character_to_ask() const; // (the setup guide's step)
    OptionPreview::Stander home_stander();
    std::string asked_of_, asked_figure_, asked_still_; // (home_stander)
    void draw_home_figure(Canvas &c); // the character at the right
    std::string character() const; // who is with the player: the profile's, or whose theme it is
    float wide_share() const;       // how far Achievements, with its room for the character, is there
    bool home_figure_here();  // whether one is chosen and its file is there
    void look_figure_row(PageRow &row); // Appearance > Character on Home, in a character's look
    bool home_someone_here(); // that, or in a character's look the picture of one without a figure
    float home_shown_share() const;   // 0..1: how far Home is there as the pages slide
    void draw_home_art(Canvas &c);
    float over_last(float tile) const;
    void draw_look_art(Canvas &c, const LookStyle &look, float page);
    float look_art_ = 0.0f; // how far the game's picture lies over a character's ground
    void draw_logo(Canvas &c, float x, float cy, float size, float width); // browse.cpp
    // Where each of the home screen's items is (home_focus_: 0 Play, 1 Game settings, 2 the card, 3 its trophies);
    // an item that cannot be focused now has no width.
    std::vector<Rect> home_items() const;
    static constexpr std::size_t kHomeItems = 4;
    // The trophies beside the buttons (home_trophies.cpp): of the game on the card, when it has a list that can be opened.
    const achievement_view::Tally *home_tally() const;
    float home_trophies_width() const;
    void draw_home_trophies(Canvas &c, const Rect &r, bool plate);
    void draw_home_name(Canvas &c, const std::string &name, float x, float y, float width);

    // ---- library and game settings (library.cpp) ----
    // The game list is read beside the menu: reading every game takes a moment.
    void start_scan();
    void finish_scan(bool wait);
    void apply_games(std::vector<Game> games);
    void name_home_games();
    void take_squares(float dt); // a picture downloaded for a game without one is shown as soon as it is here
    // The home screen's content, with its game's mods counted.
    void read_home();
    // A game's mods as its list has them: how many, and how many are switched on.
    void count_mods(Game &game, const std::vector<Mod> &mods);
    // Games whose file left the game files folder leave the home screen and the Library.
    void check_games_present();
    bool drop_missing_games();
    // Reads a game's mods for its dialogs, with the rows of the Mods list.
    void read_mods(Game &game);
    // What a game comes with, on one line: "Update 1.2.0, 2 DLC, 2 mods"; "None" without any.
    // brief: for Game::addons_short, where the line would not fit ("v1.2.0, 2 DLC, 1/2 mods").
    static std::string addons_line(const std::string &addons, int mods, int mods_on,
                                   bool brief = false);
    // A refresh rate setting as the player reads it: 0 is "60 Hz", 1 is "120 Hz".
    static std::string hertz(int refresh);
    void enter_library();
    void press_library(Key key);
    // All of the selected game's mods on or off at once (Game settings > Mods).
    void toggle_library_mods();
    void draw_library(Canvas &c);
    void draw_library_hints(Canvas &c);
    // The Library in the painted looks (library_look.cpp).
    static float library_pitch(); // from row to row, in the look in use
    void update_painted_pages(float dt);
    void draw_library_details(Canvas &c, const Game &game, float shown); // in a character's look
    void draw_achievements_wide(Canvas &c);                              // in a character's look
    void draw_library_painted(Canvas &c);
    // The achievements' pages there (achievements.cpp), Game files' and Language's (browse.cpp).
    void draw_achievements_painted(Canvas &c);
    void draw_achievement_page_painted(Canvas &c);
    void draw_achievements_hints(Canvas &c);
    void draw_achievement_page_end(Canvas &c, bool empty); // the hints, and the question about a hidden one
    void draw_files_painted(Canvas &c);
    void draw_language_painted(Canvas &c);
    void draw_about_painted(Canvas &c);
    void refresh_selected_game();
    void press_game(Key key);
    void draw_game(Canvas &c, float open);
    void press_mods(Key key);
    void draw_mods(Canvas &c, float open);

    // ---- achievements (achievements.cpp) ----
    struct AchievementSummary
    {
        achievement_view::Counts counts; // of all its saves together: each achievement once
        std::string name; // the game's, as its list has it
        std::unordered_map<std::string, achievement_view::Counts> saves; // with several, of each: by AchievementSave::save
        bool old = false; // a save was read again since
        bool coming = false; // Achievements::coming
    };
    // A row of the page of all games: one save of a game, or all of them.
    struct AchievementRow
    {
        AchievementSave of;
        int together = 0; // so many saves; 0: one
    };
    void want_achievements(std::uint64_t title_id);
    const AchievementSummary *achievement_summary(std::uint64_t title_id) const; // nullptr: not read yet
    void settle_achievements();
    void poll_achievements();
    void enter_achievements();
    void achievement_game(std::uint64_t title_id, std::string *name, std::string *cover) const;
    // achievement_saves.cpp: a game's saves, apart or as one entry.
    static AchievementSummary summary_of(const Achievements &read);
    void list_achievement_games();
    bool achievement_row(const AchievementRow &row, std::string *name, std::string *cover) const; // true: the version is in the name
    // Such a name no wider than `room`: the game's is cut, the version stays.
    static std::string keep_version(const Canvas &c, const std::string &name, float size, float room);
    const achievement_view::Counts *achievement_counts(const AchievementRow &row) const; // nullptr: not read yet
    void group_achievement_games();
    void choose_achievement_save(std::uint64_t title_id);
    std::uint64_t ach_choosing_ = 0; // the page lists this game's saves only
    bool ach_folded_ = false;        // the earned ones of a game are put away
    void follow_achievement_saves();
    void take_achievement_list(Achievements read);
    void count_achievement_page();
    void step_achievement_save(int step);
    int achievement_saves_shown() const; // the page's lists: 1 or, with all saves of a game, so many
    std::string achievement_heading(int heading) const;
    std::string achievement_heading_note(int heading) const; // empty: none
    std::string achievement_options() const;
    void press_achievements(Key key);
    void draw_achievements_screen(Canvas &c);
    // save: nullptr all of the game's.
    void open_achievements(std::uint64_t title_id, const std::string &name, const std::string &cover, Modal back,
                           const std::string *save = nullptr);
    void arrange_achievements();
    void press_achievement_page(Key key);
    int chosen_achievement() const; // the focused item of the page, -1 none
    bool still_hidden(int item) const;
    // achievement_aside.cpp: those only noticed while the game runs, and the ones set aside.
    bool can_set_aside(int item) const;
    std::string playing_note(int item) const;
    void answer_aside();
    void draw_aside_question(Canvas &c);
    void draw_achievement_row(Canvas &c, int item, const Rect &r);
    void draw_achievement_page(Canvas &c, float open);
    // Trophy packs that players made (packs.cpp, packs_draw.cpp). game: from its achievements' page; 0: from the page of all.
    static constexpr float kPackPitch = 112.0f;
    void open_packs(std::uint64_t game);
    void close_packs();
    void list_packs();
    void open_pack(const Pack &pack);
    void update_packs(float dt);
    void packs_answered();
    void type_pack_words(bool name);
    void take_pack_words();
    void press_packs(Key key);
    void press_pack(Key key);
    static bool can_report(const Pack &pack);
    void ask_packs(PackAsk what, int count, int row);
    void close_packs_ask();
    void press_packs_ask(Key key);
    void answer_packs_ask();
    void draw_packs(Canvas &c, float open);
    static void draw_packs_way_in(Canvas &c); // on the page of all games
    void draw_packs_header(Canvas &c);
    void draw_packs_rows(Canvas &c);
    void draw_pack_trophies(Canvas &c);
    void draw_pack_details(Canvas &c, const Pack &pack, bool page);
    void draw_packs_hints(Canvas &c);
    void draw_packs_ask(Canvas &c);
    void draw_packs_address(Canvas &c);
    std::string pack_games(const Pack &pack) const; // their names, as far as they are known
    // The character who stands there with what was won (achievement_figure.cpp).
    const std::string &carrying_file(); // empty: this one has none
    bool on_achievements() const;       // one of these pages is shown or on its way
    gfx::Won carried_now() const;
    bool carrier_here();                // she stands on the page: the list keeps its room for her
    void draw_carrier(Canvas &c);
    void draw_carried_numbers(Canvas &c);

    // ---- game versions (versions.cpp) ----
    // A game with two or more versions asks which one starts: true when the picker opened.
    void back_to_version_pick();
    bool pick_version(const std::string &file, const std::string &title, const std::string &cover);
    // The versions dialog, the same from a game starting and from Game settings > Versions;
    // `back`: where Circle goes.
    void open_versions_dialog(const std::string &file, const std::string &title, const std::string &cover, Modal back);
    void press_version_pick(Key key);
    void draw_version_pick(Canvas &c, float open);
    void open_versions(const std::string &file);
    // The dialog's rows (their second lines kept in `details`).
    std::vector<DialogRow> version_rows(std::vector<std::string> &details) const;
    std::string locked_notice() const;
    void add_version();
    GameVersion usual_version() const;
    void remove_version(int row);
    // One version per mod, all with the update at this index (the last: none).
    void versions_per_mod(int update_index);
    void open_version_edit(int version);
    PageModel version_model();
    // A change to the edited version, saved; `said`: what is said in place of "Saved".
    bool edit_version(const std::function<bool(GameVersion &, std::vector<GameVersion> &)> &edit,
                      const std::string &said = {});
    void press_version_edit(Key key);
    void draw_version_edit(Canvas &c, float open);
    // Saves the list (the services name and number new versions) and reads it back.
    bool save_versions(std::vector<GameVersion> list);
    // A version's name typed on the system keyboard, taken when it closes.
    void rename_version(int version);
    void update_version_name();
    // Settings > Accessibility > SteamGridDB API key: the system keyboard, on a thread.
    void edit_art_key();
    void update_art_key();
    // Checks and saves a key (empty: takes it away); false when it is not one or was not saved.
    bool keep_art_key(const std::string &key);
    // The dialog that sets it (art.cpp), over Settings or the setup guide.
    void open_art_key();
    void close_art_key();
    void press_art_key(Key key);
    void draw_art_key(Canvas &c, float open);
    void poll_upload(float dt);
    // What a version is, on one line: "Update 3.0.3 · 2 mods · Own save data".
    std::string version_summary(const GameVersion &version) const;
    std::string version_save_label(const GameVersion &version) const;
    // The edited version's mods and DLC against its update (headless/content_compat.h), read again
    // after each change.
    void refresh_version_check();
    // Adds an update to what a mod that names no build works with (its Works with).
    bool mark_works_with(const std::string &mod, std::uint32_t update);

    // ---- a game's RNG seed and the button mapping (game_options.cpp) ----
    // The RNG seed is typed on the system keyboard: opens it, and takes its answer when it closes.
    void edit_seed();
    void update_game_options();
    // Settings > NFS shares: the keyboard for the addresses, and what came of connecting.
    void edit_nfs();
    void update_nfs();

    // ---- video presets (video_presets.cpp) ----
    // The preset a set of values is (Services::video_presets), or -1: Custom.
    int video_preset_of(int resolution, int filter, int anti_aliasing, int anisotropy) const;
    // What a preset sets, on one line ("1x · Bilinear · FXAA · 4x"), and its card's icon.
    std::string video_preset_detail(int preset) const;
    static Icon video_preset_icon(int preset);
    // Its name for a row: the preset's, or "Custom".
    std::string video_preset_name(int preset) const;
    // The selected game's preset: -2 while it follows Settings (none of the four values is its
    // own), else video_preset_of its values.
    int game_video_preset() const;
    // For the game's Video rows: its preset's name, empty while it follows Settings; with
    // `settings` true, Settings' preset's name.
    std::string game_preset_label(bool settings = false) const;
    // ---- profiles (profiles.cpp) ----
    void read_profiles();
    void settle_ask(PageRow &row) const;
    UserHost user_host();
    void open_profiles(bool manage);
    void user_did(const UserResult &result);
    void play_as(int index);
    void update_users(float dt);
    // The picture and name of who is playing, at the page bar's left end; returns its width.
    float draw_user_corner(Canvas &c, float x, float cy);
    void press_profiles(Key key);
    void draw_profiles(Canvas &c, float open);
    void draw_user_figure(Canvas &c, const std::string &picture, float cx, float foot, float tall);
    std::string chosen_picture_, chosen_character_, chosen_figure_, chosen_still_; // (draw_user_figure)
    std::string playing_character_; // the one of the profile playing, by its folder; empty: not known
    int playing_at_ = -1; // their place in profiles_
    const char *mods_name(); // "Mods and cheats", or "Mods" with cheats turned off
    void say_profile_arrival();
    // press() without the end-of-list bump.
    void route_press(Key key);
    void open_mapping(bool for_game);
    void press_mapping(Key key);
    void draw_mapping(Canvas &c, float open);

    // ---- the settings pages (settings_model.cpp): Settings' and the selected game's own ----
    PageModel settings_model();
    bool reset_all_settings();
    // Settings > Updates (update.cpp): its two rows; returns what the category's line says.
    std::string update_rows(std::vector<PageRow> &rows, int &key);
    PageRow music_row(MusicRow which); // Home music, Menu music
    PageRow background_row();          // App background
    PageRow look_row();                // Look
    PageRow report_row(int key); // report_row.cpp
    PageRow darker_row();              // Darker colors, under it for a look with a light ground
    PageRow home_pictures_row();
    PageRow home_name_row(); // for a look whose letters have a side
    void home_rows(std::vector<PageRow> &rows, int &key); // these two
    PageModel game_model();
    // A change to the preferences, saved (quiet: no "Saved" line); false, and nothing changed,
    // when it could not be saved.
    bool edit_prefs(const std::function<void(Preferences &)> &edit, bool quiet = false);
    // The same for the selected game's own settings.
    bool edit_game(const std::function<void(GameSettings &)> &edit);
    // Plays the sound of an interaction (tokens.hpp).
    void play(tok::Interaction what, int way = 0);
    // Opens the selected game's settings page (Library's Triangle, Home's Game settings).
    void open_game_settings();
    // Deletes the selected game a download source has (asked twice).
    void delete_selected_game();

    // ---- settings and its dialogs (settings.cpp) ----
    void press_settings(Key key);
    void draw_settings(Canvas &c);
    // Frame generation cannot be used: Lossless Scaling is chosen and its Lossless.dll is missing.
    bool frame_gen_locked() const;
    // Settings > PS5 home screen: a tile there for every game (Services::home_tiles). Cross turns
    // it on, and off once asked again; while Settings shows it, it follows what the tiles' thread
    // has done since.
    void toggle_home_tiles();
    // One game's tile on the PS5 home screen, added or removed: from its game settings, from
    // Home and the Library (R2 on a game). Says what happened.
    void toggle_home_tile(const Game &game);
    // The game in the list with this file, or none.
    const Game *game_of(const std::string &file) const;
    // The game Home's focus is on (the one to continue, or a recent one), or none.
    const Game *home_focused_game() const;
    // Square on a game, in Home and in the Library: its achievements, or the error sound when it has no list.
    bool has_achievements(std::uint64_t title_id) const;
    void open_game_achievements(const Game &game);
    void refresh_home_tiles(float dt);

    // ---- the setup guide (setup.cpp) ----
    // The steps that can show on this console, in order (kSetupSteps ids); with `unseen`, only
    // those the player has not been shown (Preferences::introduced).
    std::vector<std::string> setup_steps(bool unseen) const;
    // The ids of a step's choices in this build, in their order (none for a switch or a plate).
    std::vector<std::string> setup_choice_ids(const std::string &step) const;
    // Opens the guide once the menu is free, when there are steps the player has not seen (not on
    // a start for a game's version picker or after a game that failed: the next normal start).
    void setup_offer();
    void open_setup(SetupMode mode);
    // Leaves the guide: the steps of this run are remembered as shown.
    void close_setup();
    // To step `to` (forward or back), sliding.
    void setup_go(int to);
    // The step shown is new: its control as its value is now.
    void setup_enter();
    void setup_update(float dt);
    // The step shown: its title, lines and control, built from the preferences each time.
    struct SetupStep;
    SetupStep setup_step(const std::string &id) const;
    void sharing_step(SetupStep *step) const;
    void frames_step(SetupStep *step) const;
    void other_emulator_step(SetupStep *step) const;
    void data_folder_step(SetupStep *step) const;
    void game_files_step(SetupStep *step) const;
    void features_step(SetupStep *step) const;
    void name_step(SetupStep *step) const;
    void character_step(SetupStep *step) const;
    bool folder_step(const std::string &id, SetupStep *step) const;
    // Cross and the D-pad on the step's control.
    void press_setup(Key key);
    void draw_setup(Canvas &c, float open);
    // One step's content in the panel (`focused` false: the one sliding away).
    void draw_setup_step(Canvas &c, const Rect &panel, int index, bool focused);

    // ---- a newer release of the app (update.cpp) ----
    // Takes the update check's answer when it comes, and opens the dialog once the menu is free.
    void update_offer(float dt);
    // Follows the install: progress, its speed, the ready and failed steps.
    void update_install(float dt);
    void begin_update();
    void press_update(Key key);
    void draw_update(Canvas &c, float open);
    // The release notes view: opened from the offer, laid out once per text size, scrolled.
    void open_notes();
    void close_notes();
    void layout_notes(Canvas &c);
    void scroll_notes(float by, bool page = false); // page: L1 / R1, a page's sound
    float notes_window() const;
    float notes_max_scroll() const;
    void draw_notes(Canvas &c, float height);

    // the setup guide (setup.cpp)
    std::vector<DataFolder> data_folders_; // two of them, and the player has to say which
    int data_folder_ = 0;
    std::vector<DataFolder> game_places_; // where games were found, ours first
    int game_place_ = 0;
    std::vector<OtherEmulator> others_;   // what the guide's first step offers, read as the guide opens
    int other_chosen_ = 0;
    bool can_copy_saves_ = false;
    std::string copy_from_;               // the folder the saves are copied from at the next start; empty: none
    std::string files_from_;              // the keys and the firmware, the same way
    bool move_armed_ = false;             // Cross was pressed once on "Move your games here"
    void read_other_emulators();
    bool setup_waiting_ = false;          // steps the player has not seen: the guide opens once the menu is free
    SetupMode setup_mode_ = SetupMode::first;
    std::vector<std::string> setup_ids_;  // this run's steps
    int setup_index_ = 0;                 // the step shown
    int setup_leaving_ = -1;              // the step sliding away
    bool setup_forward_ = true;
    tween::Timer setup_slide_;
    CardChooser setup_cards_;             // a step's cards
    CardChooser setup_cards_leaving_;     // the leaving step's, as they were
    FocusHighlight setup_rows_hl_;        // a step's rows
    // The buttons at the panel's foot: 0 Back, 1 Next; -1 with the focus on the step's own control.
    int setup_button_ = -1;
    FocusHighlight setup_button_hl_;
    std::vector<Rect> setup_buttons(const Fonts &fonts) const; // Back (no width on the first step), Next
    const char *setup_next_label() const;
    void setup_focus_button(int button); // -1: back to the control
    FocusHighlight setup_rows_leaving_;
    int setup_row_ = 0;
    std::unordered_map<std::string, SwitchState> setup_switches_;
    ListDialog setup_list_;               // a choice of many (the game language)
    std::vector<CheckBadge> setup_badges_; // a step's list of ticks
    int setup_heard_ = -1;                 // the piece of it to hear (-1: none yet)
    float setup_dwell_ = 0.0f;             // how long the highlight has rested
    std::vector<tween::Spring> setup_dots_; // each progress dot's width: 1 at the step shown

    // ---- games on download sources (remote.cpp) ----
    // Looks at the queue and the sources a few times a second: the Library reads its list again
    // when their games changed, and the game being played starts once it is there.
    void poll_sources(float dt);
    // The queue's entry of a game (Game::key); nullptr when it has none.
    const Download *download_of(const std::string &key) const;
    // What a game on its sources shows in the Library: its source (or how many), queued, its
    // share, failed.
    std::string remote_state(const Game &game, Color *color) const;
    // The cover of a game on its sources: darker, with a cloud at its bottom right.
    static void remote_cover(Canvas &c, const std::string &path, const Rect &r, float radius, float shadow = 0.0f);
    // Cross on one: downloaded first and started (the download dialog). Square: into the queue,
    // or out of it. With several sources, which one is asked first (the source dialog).
    void play_remote(const Game &game);
    void queue_remote(const Game &game);
    void choose_source(const Game &game, bool play);
    void download_from(const Game &game, int source, bool play);
    void press_choice(Key key);
    void draw_choice(Canvas &c, float open);
    void press_download(Key key);
    void draw_download(Canvas &c, float open);
    int source_row_count() const;
    void open_sources();
    void press_sources(Key key);
    void draw_sources(Canvas &c, float open);

    // ---- save sync (save_sync.cpp) ----
    // Looks at the sync a few times a second: the game starts once its save data is in step, a
    // conflict opens the dialog, and the end of a sync after a game shows at the top right.
    void poll_save_sync(float dt);
    void press_save_sync(Key key);
    void draw_save_sync(Canvas &c, float open);
    void draw_save_sync_question(Canvas &c, const std::string &game, float open);
    void draw_save_sync_notice(Canvas &c);

    // ---- too little memory for a game (start_memory.cpp) ----
    void press_start_memory(Key key);
    void draw_start_memory(Canvas &c, float open);

    // ---- games and mods made to take less room (space.cpp) ----
    enum class SpaceAsk : std::uint8_t
    {
        mods, // which of its mods
        mod,  // what to do with it
        stop, // what is under way
        old_files, // of a game that is one file now
        updates,   // which of them goes
        update,    // the chosen one
        move_to,   // where a game goes
        move_what, // with what belongs to it
        move_same, // one of a name that is taken there
    };
    enum class SpaceDo : std::uint8_t
    {
        choose,
        pack,
        unpack,
        stop,
        back,
        delete_old,
        delete_one,
        choose_update,
        take_out,
        move_to,
        move_what,
        move_replace,
        move_both,
        move_skip,
    };
    struct SpaceRow
    {
        SpaceDo what = SpaceDo::back;
        std::string title, detail;
        int mod = -1; // choose: which, -1 all
    };
    PageRow move_row(const Game &game, int key);
    std::string move_place_name(int place) const;
    void move_next(); // the next name that is taken, or the job
    std::vector<MovePlace> move_places_;
    std::vector<MoveItem> move_items_; // all; then those that go
    int move_place_ = -1;
    std::size_t move_at_ = 0;
    PageRow measure_row(const Game &game, int key);
    void game_space_rows(std::vector<PageRow> &rows, int &key, const Game &game); // Game settings > Storage
    PageRow shrink_row(const Game &game, bool in_settings, int key);
    void shrink_rows(std::vector<PageRow> &rows, int &key); // Settings > Game files: every game that can be made smaller
    PageRow pack_row(const Game &game, int key);
    std::string mods_rows(std::vector<PageRow> &rows, int &key, const Game &game); // Game settings > Mods; its status
    void ask_space(SpaceAsk what, const std::string &name, const std::string &file = {});
    std::string update_name(std::uint32_t version) const;
    bool space_taken() const;
    void space_begun(bool begun);
    std::vector<SpaceRow> space_rows() const;
    const ModSpace &chosen_mod_space() const;
    std::string mod_space_text(const ModSpace &mod) const;
    std::string space_working() const;
    void space_back();
    void press_space(Key key);
    void poll_space();
    void draw_space(Canvas &c, float open);
    SpaceJob space_job_; // as last asked
    SpaceAsk space_ask_ = SpaceAsk::mods;
    Modal space_from_ = Modal::none; // the page it was opened over
    std::string space_name_;
    std::uint64_t space_title_ = 0;
    ModsSpace space_mods_;
    int space_mod_ = -1; // -1: all of them
    std::string space_file_; // a game's one file, whose old files or updates are asked about
    std::string joined_file_; // one just made: its old files are asked about once the menu has it
    OldFiles space_old_;
    std::vector<VersionUpdate> space_updates_; // that can go
    std::uint32_t space_update_ = 0;
    UpdateUses space_uses_;
    ListView space_rows_;

    // ---- the check of games and mods (check.cpp) ----
    enum class CheckDo : std::uint8_t
    {
        choose,
        fix,
        later,
        never,
    };
    struct CheckRow
    {
        CheckDo what = CheckDo::later;
        std::string title, detail;
        int fault = -1; // choose: which
    };
    std::vector<FileFault> check_faults() const;
    std::vector<CheckRow> check_rows() const;
    void check_settings(std::vector<PageRow> &rows, int &key); // Settings > Game files
    void open_check(std::vector<std::string> keys, bool asking);
    void check_back();
    void poll_check();
    void press_check(Key key);
    void draw_check(Canvas &c, float open);
    FileCheck file_check_; // as last asked
    unsigned check_revision_ = 0;
    std::vector<std::string> check_keys_; // the faults the question is about
    int check_at_ = 0;                    // which of them; -1: the list
    bool check_asking_ = false;           // it opened by itself, on Home
    Modal check_from_ = Modal::none;
    ListView check_view_;

    // ---- a long job (job.cpp): while it runs, this is all there is ----
    enum class JobDo : std::uint8_t
    {
        none,
        start,
        close,
        ask_cancel,
        keep_going,
        cancel,
        go_on,
        forget,
    };
    struct JobRow
    {
        JobDo what = JobDo::none;
        std::string title, detail;
    };
    bool job_blocks(); // says so, too
    void poll_job();
    std::vector<JobRow> job_rows() const;
    void job_rows_changed();
    void press_job(Key key);
    void draw_job(Canvas &c, float open);
    PageRow continue_row(int key);
    LongJob job_; // as last asked
    Modal job_from_ = Modal::none;
    JobStage job_shown_ = JobStage::none;
    unsigned job_number_ = 0;
    bool job_cancel_asked_ = false;
    ListView job_view_;

    // ---- a change that only a start reads (restart.cpp) ----
    void needs_restart();
    void restart_offer();
    void settings_changed(const Preferences &before); // asks as Settings is left, when it changed what only a start reads
    void press_restart(Key key);
    void draw_restart(Canvas &c, float open);
    ListView restart_rows_;

    // ---- how well games run (report_page.cpp) ----
    bool reports_open() const; // the site takes reports in: else nothing of this shows
    std::string report_rows(std::vector<PageRow> &rows, int &key, const Game &game); // Game settings > How it runs; its status
    void crash_report_row(std::vector<PageRow> &rows, int &key);                     // Settings > Diagnostics
    void open_report(const Game &game);
    void show_report(ReportPage::Sheet sheet, int row);
    void close_report();
    void update_report();
    void send_report();
    void press_report(Key key);
    void draw_report(Canvas &c, float open);
    void crash_question_offer();
    void press_crash_question(Key key);
    void draw_crash_question(Canvas &c, float open);
    ReportPage report_;
    bool game_reports_ = false; // the open game settings have the category
    ListView crash_question_rows_;
    float crash_question_at_ = 0.0f; // time_ when it opened

    // ---- pictures of a game that tie (art_question.cpp) ----
    void art_question_offer(float dt);
    void press_art_question(Key key);
    void draw_art_question(Canvas &c, float open);
    ArtQuestion art_question_;
    std::uint64_t art_question_title_ = 0;
    std::string art_question_name_;
    float art_question_rest_ = 0.0f;      // how long Home has shown one game
    std::uint64_t art_arriving_ = 0;      // the game whose chosen picture is on its way
    float art_arriving_looked_ = 0.0f;
    std::set<std::uint64_t> art_answered_; // (the art thread takes a moment)
    ListView art_question_rows_;
    bool restart_pending_ = false; // to be asked as soon as nothing else is open
    bool restart_settings_ = false; // the same for Settings: asked as it is left, once for all changes
    bool restart_wanted_ = false;  // "Restart now": the launcher ends, the app starts again
    // A game's name and cover by its file, as far as Home and the Library know them (versions.cpp).
    void title_and_cover(const std::string &file, std::string &title, std::string &cover);

    // ---- Settings > Save sync and pairing (pairing.cpp) ----
    void open_sync_setup();
    void open_multiplayer();
    void press_multiplayer(Key key);
    void update_multiplayer();
    void draw_multiplayer(Canvas& c, float open);
    void refresh_public_rooms();
    void draw_public_rooms(Canvas& c);
    enum class RoomPage { choice, private_room, public_rooms };
    RoomPage room_page_ = RoomPage::choice;
    Eden::Multiplayer::RoomDirectory room_directory_;
    std::atomic<bool> room_directory_stop_{false};
    std::future<Eden::Multiplayer::RoomDirectory> room_directory_request_;
    bool room_directory_loaded_ = false;
    bool room_directory_refresh_ = false;
    bool room_password_join_ = false;
    Eden::Multiplayer::Connection room_connection_;
    Eden::Multiplayer::Snapshot room_status_;
    int room_row_ = 0;
    int room_edit_field_ = 0;
    std::atomic<bool> room_edit_stop_{false};
    std::future<std::optional<std::string>> room_edit_;
    // Reads the profiles' servers again (save-sync.json) while Settings shows them.
    void refresh_sync_setup(float dt);
    void press_sync_setup(Key key);
    void draw_sync_setup(Canvas &c, float open);
    void start_pairing(int profile, int server);
    void poll_pairing(float dt);
    void press_pairing(Key key);
    void draw_pairing(Canvas &c, float open);

    // ---- a game's art: Game settings > Art (art.cpp; its rows are in settings_model.cpp) ----
    // The game settings' category of the art (Home opens it when the art needs the player).
    static constexpr int kGameArtCategory = 12;
    // Reads the game's art while its settings are open; says an outcome once, and has a picture
    // that changed read again.
    void poll_game_art(float dt);
    // The own-picture screen for a kind (0 background, 1 card): the upload page is served while it
    // is open.
    void open_art_upload(int kind);
    void press_art(Key key);
    void draw_art(Canvas &c, float open);

    // ---- game files, language, about (browse.cpp) ----
    void enter_files();
    bool browse_to(const std::string &directory);
    void press_files(Key key);
    void draw_files(Canvas &c);
    void enter_language();
    void press_language(Key key);
    void draw_language(Canvas &c);
    void draw_about(Canvas &c);
    void press_about(Key key);
    // Credits, a page of its own: everyone whose work is in the app (Up/Down scroll where Larger
    // text makes it taller than the page).
    void press_credits(Key key);
    void draw_credits(Canvas &c);
    // Its two panels, each scrolled by itself: which one Up and Down move, and how far each is, is drawn, and can go.
    int credits_side_ = 0;
    float credits_scroll_[2] = {}, credits_shown_[2] = {}, credits_reach_[2] = {};
    // The panel of the dialogs that keep their own selection (Mods, Profiles, ...).
    DialogPane tall_;

    Services &services_;
    Textures &textures_;
    Fonts fonts_;
    Backdrop backdrop_;
    std::vector<audio::CueEvent> cues_;
    bool pressing_ = false; // in press(), for a cue's way and whether the player asked for it
    Key pressed_key_ = Key::cross;
    float time_ = 0.0f;
    float clock_wait_ = 0.0f;
    float presence_wait_ = 0.0f; // time since the shown games' files were last looked at
    std::string update_version_;       // the newer release being announced
    float update_notice_left_ = 0.0f;  // seconds its notification still shows
    tween::Spring update_notice_in_;   // 0 away .. 1 in place
    int update_channel_seen_ = UPDATE_CHECK_DEFAULT_CHANNEL;
    bool stable_note_ = false; // the notification says there is a stable version now
    // The update dialog.
    UpdateOffer update_;
    bool update_waiting_ = false;      // an offer waits for the menu to be free
    UpdateStage update_stage_ = UpdateStage::offer;
    float update_stage_time_ = 0.0f;   // seconds in this step
    int update_choice_ = 0;            // 0: the first button, 1: the second
    tween::Spring update_choice_x_;    // the highlight between the two buttons
    tween::Spring update_height_;      // the panel's height: shorter while it works
    UpdateStatus update_status_;
    tween::Spring update_fraction_;    // the shown share done, 0..1
    float update_spin_ = 0.0f;         // the waiting arc's turn
    float update_rate_ = 0.0f;         // bytes per second, smoothed
    std::uint64_t update_rate_done_ = 0;
    float update_rate_wait_ = 0.0f;
    // The release notes, laid out: one entry per drawn line, and the boxes behind callouts.
    struct NoteLine
    {
        std::string text;
        float y = 0.0f;      // from the top of the text
        float height = 0.0f; // the line's pitch
        float size = 0.0f;
        Color color{};
        float indent = 0.0f;
        bool bullet = false; // the first line of a list item
    };
    struct NoteBox
    {
        float top = 0.0f;
        float bottom = 0.0f;
        bool warning = false;
    };
    std::vector<NoteLine> notes_lines_;
    std::vector<NoteBox> notes_boxes_;
    float notes_height_ = 0.0f;   // the whole text's height
    bool notes_laid_out_ = false;
    bool notes_large_ = false;    // laid out for Larger text
    float notes_target_ = 0.0f;   // where the scroll is going
    tween::Spring notes_scroll_;  // where it is
    tween::Spring notes_bounce_;  // the give at either end
    std::string clock_;
    std::string version_;

    // navigation
    Screen screen_ = Screen::home;
    Screen leaving_ = Screen::home;
    tween::Timer transition_;
    bool forward_ = true;
    // The page bar (launcher.cpp) and the Mods and cheats page's tabs (mods_browser.cpp). That page
    // covers the page bar, so both take L1 / R1.
    TabBar page_bar_{TabSize::page_bar, TabButtons::l1_r1};
    TabBar mods_bar_{TabSize::in_page, TabButtons::l1_r1};
    bool page_bar_focus_ = false;
    bool bumper_again_ = false; // the press being handled is of a button still held down
    // The page bar while it has the focus: the page the pill is on, gliding between them.
    int bar_page_ = 0;
    Modal modal_ = Modal::none;
    Modal modal_shown_ = Modal::none; // still drawn while it closes
    tween::Spring modal_open_;
    tween::Spring dim_;   // darkness over the art behind full screens
    tween::Spring scene_; // the painted looks: how much of the painting itself lies behind (Home: none)
    float press_ = 0.0f;  // 1 at a confirm, then decays: the focused item dips
    std::string message_; // the last result ("Saved..."), shown where the screen has room
    bool message_warning_ = false;
    float message_age_ = 0.0f;

    // launching a game
    std::string trophies_of_, trophies_file_; // whose trophies the icons are, and their file
    bool trophies_known_ = false;
    std::string home_figure_of_, home_figure_file_, home_still_file_;
    std::string carry_of_, carry_file_;
    float carrier_in_ = 0.0f; // how far she has come in, in the last frame
    std::string selected_game_;
    bool launched_from_library_ = false;
    // Too little memory for a game: which, and the figures of the question (MiB).
    std::string short_file_, short_title_, short_cover_;
    long short_free_ = 0, short_wanted_ = 0;
    bool started_short_ = false;
    ListView short_rows_;
    std::string launch_title_;
    std::string launch_cover_;
    tween::Timer launch_;
    bool done_ = false;

    // home: 0 the main action (continue, or the Library or Settings), 4 game details, 5-8 recent,
    // 9 all games (1-3 were the header's links, now the page bar's pages)
    Home home_;
    // The controllers connected now (bit 0 is player 1), and how lit each one's icon is.
    unsigned controllers_ = 0;
    bool controllers_known_ = false;
    std::array<tween::Spring, 4> controller_lit_{};
    std::array<float, 4> controller_pop_{}; // 1 when a controller appears, then decays
    int home_focus_ = 0;
    std::vector<tween::DampedSpring> home_springs_ = std::vector<tween::DampedSpring>(kHomeItems); // each item's focus (the style's item spring)
    Glide home_glide_;    // Home's outline, gliding between its buttons and tiles
    FocusHighlight home_hl_; // Home's one highlight: Play, Game settings or the card
    int home_pick_ = 0;           // the game on the card (home_entries()): Play and Game settings are its
    int home_shown_ = 0;          // the game the art behind and the lines show (the card's)
    int home_shown_before_ = -1;  // the one they showed before, fading out
    float home_shown_mix_ = 1.0f; // 0 just changed .. 1 the new one fully shown
    tween::DampedSpring home_card_width_;  // the card's width now (its art's shape, set as the row slides)
    tween::DampedSpring home_buttons_top_; // Play's top: under the lines the shown game has
    tween::DampedSpring home_width_late_;  // what is left of a jump in the width (a key art that arrived late)
    tween::DampedSpring home_fit_;         // how many squares fit beside the card
    tween::DampedSpring home_fit_late_;
    int home_row_lo_ = -1;                 // the row as last laid out, to tell a late art from the slide
    std::array<float, 2> home_wide_was_{}; // the two games' widths and squares then
    std::array<float, 2> home_fit_was_{};
    RowArrivals home_row_new_;             // the squares that come late, and those that make room
    tween::Slide home_row_scroll_;         // which game is on the card (fractions while the row slides)
    mutable std::vector<HomeEntry> home_cache_; // home_entries()
    mutable bool home_cache_valid_ = false;
    std::string home_summary_file_;
    std::string home_summary_;
    int home_summary_own_ = 0;
    Glide room_glide_;    // the Multiplayer dialog's rows
    float intro_ = 0.0f;
    bool first_start_ = true;
    bool held_back_ = false; // hold_back()

    // library
    std::vector<Game> games_;
    std::string report_said_; // Settings > Diagnostics: what became of the report to share
    std::future<std::vector<Game>> scan_; // the list being read
    bool games_loaded_ = false;
    float squares_age_ = 0.0f;
    ListView library_;
    bool selected_docked_ = true;
    tween::Spring detail_; // the details fade in after the selection moves
    // The painted pages (paint_page.hpp): what is chosen in each list, and the title beside it.
    int home_art_now_ = 0, home_art_before_ = -1; // whose picture is behind Home: it follows home_shown_ once the row rests
    float home_art_wait_ = 0.0f, home_art_mix_ = 1.0f;
    page::Choice library_choice_, ach_choice_, ach_item_choice_, files_choice_, language_choice_;
    page::Title library_title_, ach_title_words_, files_title_, language_title_;

    // settings and dialogs
    Preferences prefs_;
    SettingsPage settings_page_;
    SettingsPage game_page_;
    PageModel settings_cache_; // the pages' content as last built (again on a press, or twice a second)
    PageModel game_cache_;
    bool page_dirty_ = true;
    float page_age_ = 0.0f;
    GameSettings game_settings_;
    bool game_docked_ = true;
    SaveSource import_source_ = SaveSource::none; // what Save data could import for the game
    bool import_armed_ = false;                   // Cross was pressed once: the next one imports
    bool delete_armed_ = false;                   // the same before a game is deleted
    HomeTiles home_tiles_;                        // the PS5 home screen's tiles, as last asked
    float home_tiles_wait_ = 0.0f;
    bool home_tiles_armed_ = false;               // Cross was pressed once on the setting that is on
    bool game_home_ = false;                      // the game of the game dialog is to have a tile
    std::vector<Mod> mods_;                       // the game's mods, read when its dialog opens
    std::vector<LooseMod> loose_mods_;           // mods/ mods that name no game, offered to this one
    // The Mods list's rows: each mod, then its cheats when it lists several; then the mods without
    // a game, each of which can be given to this one.
    struct ModRow
    {
        int mod = 0;
        int cheat = -1; // -1: the mod itself
        int loose = -1; // >= 0: loose_mods_[loose], and mod is not used
        int paused = -1;  // >= 0: paused_[paused], a download to go on with; mod is not used
    };
    std::vector<ModRow> mod_list_;
    std::vector<PausedDownload> paused_; // of the Installed tab
    bool cheats_over_ = false;       // its cheats that are on are too many to run
    ListView mod_rows_;
    // "Mods and cheats" (library.cpp: Installed and Cheats; mods_browser.cpp: Mods and a mod's page).
    enum ModsTab
    {
        tab_installed,
        tab_mods,
        tab_cheats,
    };
    int mods_tab_ = tab_installed;
    bool mods_from_library_ = false; // Circle goes back there, else to the game's settings
    bool mod_page_ = false; // a mod's page is open over the tab
    int browse_focus_ = -1; // in the Mods part: the bar, the chips, then the cards
    int grid_top_ = 0;      // the grid's first row shown
    tween::Slide grid_scroll_;
    FocusHighlight page_hl_; // the Mods part's and a mod's page's
    RowsPane mods_pane_;     // Installed, Cheats, a mod's files
    ListDialog order_dialog_;
    bool order_open_ = false;
    int filter_row_ = 0;
    tween::Slide filter_scroll_;
    int file_chosen_ = 0; // of the mod's page: what its button installs (a file, then a source)
    bool other_sources_ = false; // the sources that are no downloads are listed too
    int source_count_ = 0;       // of the page, when it was last looked at
    std::string source_qr_url_;  // the address source_qr_ is of
    QrCode source_qr_;
    int sources_shown() const;
    std::string busy_with() const;
    bool browse_asked_ = false;
    // Search, order and filters, kept for the session: the Mods list's and the cheats'.
    BrowseQuery query_;
    std::uint64_t query_title_ = 0; // whose categories query_ names
    bool filters_open_ = false;
    bool page_chosen_ = false; // the page's preferred file has been selected
    std::string cheat_search_;
    int cheat_sort_ = 0; // 0 the file's order, 1 by name
    int cheat_show_ = 0; // all, on, for this version, downloaded, your own
    int cheat_bar_ = -1; // the Cheats' bar: search, order, show, then what narrows the list; -1: the rows
    int cheat_menu_ = 0; // the list open over it: 1 order, 2 which are shown
    bool cheats_any_ = false; // the game has cheats at all, shown or not
    // What can't be on together (headless/clashes.h), as last answered.
    ClashState clash_;
    unsigned clash_seen_ = 0;
    bool clash_open_ = false;   // the question over the list: switch the other off?
    bool clash_dialog_ = false; // order_dialog_ shows that question (also while it closes)
    std::string clash_mod_, clash_cheat_; // the row the question is about
    std::string clash_title_, clash_why_, clash_yes_;
    std::vector<std::pair<std::string, std::string>> clash_off_;
    const ModClash *clash_of(const std::string &mod, const std::string &cheat) const;
    bool ask_clash(const Mod &mod, const Cheat *cheat); // true: asked, nothing is switched yet
    void press_clash(Key key);
    std::vector<DialogRow> clash_rows() const;
    // The page stands for nothing to list: one line, one button (Cross), the folder below.
    bool mods_empty() const;
    bool press_cheat_bar(Key key); // true: the press was the bar's or its list's
    void draw_cheat_bar(Canvas &c);
    std::future<std::optional<std::string>> search_edit_;
    std::atomic<bool> search_edit_stop_{false};
    unsigned browse_seen_ = 0;
    BrowseList browse_;
    BrowsePage page_;
    ModInstall install_;
    ListView page_rows_;
    int shot_ = 0;       // the page's picture shown
    enum class ModSide : std::uint8_t { panel, pictures, text }; // where the focus is on it (mod_page_side.cpp)
    ModSide mod_side_ = ModSide::panel;
    int text_line_ = 0, text_most_ = 0; // the description's first line shown, and the last that can be
    void draw_mod_thumbnail(Canvas &c, std::uint64_t mod, bool near, const Rect &r);
    bool press_mod_side(Key key); // true: that was all of it
    std::span<const Hint> mod_side_hints() const;
    void draw_mod_side(Canvas &c, const Rect &picture, const Rect &whole);
    std::string removing_; // Square was pressed once on this mod
    std::vector<int> mods_tabs() const;
    void show_mods_tab(int tab);
    void open_mods(bool from_library);
    void leave_mods();
    void open_mod_page(std::uint64_t mod);
    void press_browse(Key key);
    void press_mod_page(Key key);
    void draw_browse(Canvas &c, float open);
    void draw_phone_page(Canvas &c, const Rect &area);
    void draw_source(Canvas &c, const Rect &area, const BrowseSource &source);
    std::string_view source_button(const BrowseSource &source) const; // the words on the button that uses it
    void draw_mod_page(Canvas &c, float open);
    void open_browse();
    void edit_search();
    void press_filters(Key key);
    void draw_filters(Canvas &c, float open);
    void draw_mods_header(Canvas &c, std::string_view over, std::string_view title, bool tabs);
    void draw_mods_list(Canvas &c, const DialogContent &content, float open);
    void poll_browse();
    // game versions (versions.cpp)
    GameVersions versions_;          // of the game the version dialogs are about
    std::string versions_file_;      // its file
    std::string versions_title_;     // its name and cover, to start it from the picker
    std::string versions_cover_;
    bool version_chosen_ = false;    // the picker answered: the start goes on without asking again
    Modal versions_back_ = Modal::none; // where Circle goes from the versions list
    ListDialog versions_dialog_;     // the versions
    // Options' menu over it: its actions, a removal to confirm, the update for one version per mod.
    enum class VersionMenu : std::uint8_t
    {
        none,
        actions,
        remove,
        per_mod,
    };
    VersionMenu version_menu_kind_ = VersionMenu::none;
    ListDialog version_menu_;
    std::vector<int> version_actions_; // 0 rename, 1 remove, 2 one version per mod
    std::vector<std::string> version_menu_titles_;
    std::vector<std::string> version_menu_details_;
    std::string version_menu_title_;
    int version_editing_ = -1;       // the version the editor shows (index into versions_.list)
    SettingsPage version_page_;      // the editor
    PageModel version_cache_;
    int remove_armed_ = -1;          // the version Remove was pressed on once
    VersionCheck version_check_;     // the edited version's mods and DLC against its update

    std::atomic<bool> name_edit_stop_{false};
    std::future<std::optional<std::string>> name_edit_;
    std::atomic<bool> art_key_stop_{false};
    std::future<std::optional<std::string>> art_key_edit_;
    int name_edit_version_ = -1;
    std::atomic<bool> prepare_stop_{false};
    std::future<bool> prepare_;                    // the reading, while it runs
    std::atomic<unsigned> prepare_folders_{0}, prepare_files_{0}, prepare_expected_{0};
    std::string prepare_file_, prepare_title_, prepare_cover_;
    float prepare_time_ = 0.0f;
    std::atomic<bool> nfs_edit_stop_{false};
    std::future<std::optional<Services::NfsResult>> nfs_edit_; // the keyboard and the connection, while they run
    std::string nfs_shares_;                                   // the addresses kept
    bool nfs_rescan_ = false;                                  // the games are read again once the scan in progress ends
    std::atomic<bool> seed_edit_stop_{false};
    std::future<std::optional<std::int64_t>> seed_edit_;  // the keyboard, while it is open
    bool mapping_for_game_ = false; // the mapping dialog edits the game's own mapping
    ListView mapping_rows_;
    std::vector<Profile> profiles_; // the people who play on this console
    std::string playing_;           // the one games start as
    std::string playing_picture_;
    UserPage user_page_;            // while Modal::profiles is open
    float corner_flash_ = 0.0f;     // seconds the corner is still lit after a switch
    static constexpr float kBarRow = 40.0f; // the page bar's top
    float boundary_at_ = -1.0f;  // time_ of the last end-of-list bump (held keys bump once)

    // game files
    std::string browse_dir_;
    std::vector<std::string> browse_entries_; // ".." first unless at "/", then subfolders
    ListView files_;
    FolderInfo folder_info_;

    // language
    ListView language_;

    // achievements
    std::unordered_map<std::uint64_t, AchievementSummary> ach_summaries_; // by base title, as read
    std::deque<std::uint64_t> ach_wanted_; // on screen, not read yet
    std::string ach_player_;               // whose they are
    std::vector<AchievementRow> ach_games_; // the page of all games
    std::vector<std::uint64_t> ach_titles_; // its games, each once: what was won in all is counted by these
    unsigned ach_changed_ = 0;              // Services::achievements_changed as last seen
    bool ach_several_ = false;              // one of them has several saves
    std::optional<std::string> ach_save_;   // the page is of this save alone
    achievement_view::Counts ach_counts_;   // of the page: an achievement of several saves once
    bool ach_again_ = false;                // its list is read again, with the old one on screen
    ListView ach_rows_;
    std::uint64_t ach_title_ = 0;          // the game of the page
    std::string ach_name_, ach_cover_;
    Modal ach_back_ = Modal::none;
    Achievements ach_list_;
    bool ach_ready_ = false;               // its list is read
    achievement_view::Sort ach_sort_ = achievement_view::Sort::level; // both kept while the menu is open
    achievement_view::Filter ach_filter_ = achievement_view::Filter::all;
    std::vector<achievement_view::Entry> ach_entries_;
    ListView ach_view_;
    std::vector<int> ach_revealed_;        // hidden ones shown on request
    int ach_asking_ = -1;                  // the one the question is about
    ListDialog ach_reveal_;
    bool ach_reveals_ = true;              // it asks about a hidden one, else about setting one aside
    PackPages packs_;
    std::uint64_t ach_job_title_ = 0;
    std::future<Achievements> ach_job_;    // one game being read

    // the download sources
    Sources sources_;
    std::vector<Download> downloads_;
    std::uint64_t sources_generation_ = 0; // the sources' games as the Library's list has them
    bool lists_asked_ = false;             // the player asked for the game lists: the menu says when they are in
    float sources_wait_ = 0.0f;
    bool rescan_ = false;                  // the list is read again once the current reading is in
    Game download_game_;                   // the game the download dialog shows (and then starts)
    std::string download_file_;            // its file once there (as its source names it)
    bool download_open_ = false;
    Game choice_game_;                     // the game the source dialog asks about
    bool choice_play_ = false;             // it is then played (else queued)
    ListView choice_rows_;
    tween::Spring download_fraction_;
    float download_time_ = 0.0f;
    ListView source_rows_; // Settings > Downloads: the sources, then the downloads

    // save sync
    SaveSync save_sync_;            // as last looked at
    float save_sync_wait_ = 0.0f;
    std::string sync_file_;         // the game that starts once its save data is in step
    std::string sync_title_;
    std::string sync_cover_;
    bool sync_launch_ = false;      // the dialog is for a game about to start
    bool sync_started_ = false;     // its sync was asked for (after the one before it ended)
    ListView sync_rows_;            // the answers to a conflict or a failure
    float sync_time_ = 0.0f;
    SaveSync sync_notice_;          // what the notice at the top right says
    float sync_notice_left_ = 0.0f; // seconds it still shows
    tween::Spring sync_notice_in_;

    // Settings > Save sync and pairing
    SaveSyncSetup sync_setup_;
    std::vector<PairServer> pair_servers_;
    float sync_setup_wait_ = 1000.0f; // read at once the first time Settings shows
    ListView sync_setup_rows_;
    bool sync_setup_choosing_ = false; // the rows are the servers to pair sync_setup_profile_ with
    int sync_setup_profile_ = 0;
    int pair_server_ = 0;
    int unlink_armed_ = -1;            // Square once on this profile: once more unlinks it
    PairingStatus pairing_;
    float pairing_wait_ = 0.0f;
    float pairing_time_ = 0.0f;
    QrCode pairing_qr_;
    std::string pairing_qr_text_;      // the address pairing_qr_ is of
    GameArt game_art_;                 // the game's art as last read (poll_game_art)
    std::uint64_t game_art_title_ = 0;
    float game_art_wait_ = 1000.0f;
    unsigned game_art_said_ = 0;       // the outcome said last (GameArt::serial)
    int art_kind_ = 0;                 // the own-picture screen's kind
    ArtUpload art_upload_;
    QrCode art_qr_;
    std::string art_qr_text_;
    float art_time_ = 0.0f;
    float art_wait_ = 0.0f;
    OptionPreview setup_preview_;         // the guide's step: what the highlighted choice looks like
    OptionPreview setup_preview_leaving_; // the step sliding away
    Modal art_key_back_ = Modal::none; // what the key's dialog was opened over
    bool art_key_done_ = false;        // a key was saved: the dialog says so
    int art_key_row_ = 0;
    FocusHighlight art_key_hl_;
    std::string art_key_note_;         // the browser did not open, the key was refused
    bool art_key_note_warning_ = false;
};

} // namespace pe::ui
