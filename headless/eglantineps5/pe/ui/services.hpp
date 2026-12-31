// EglantinePS5 - What the launcher screens ask of the application.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/ui/art_data.hpp"
#include "pe/ui/achievement_data.hpp"
#include "pe/ui/pack_data.hpp"
#include "pe/ui/report_data.hpp"
#include "pe/ui/character_files.hpp"
#include "pe/ui/setup_choices.hpp"
#include "pe/ui/job_data.hpp"
#include "pe/ui/check_data.hpp"
#include "pe/ui/space_data.hpp"
#include "pe/ui/update_data.hpp"
#include "pe/gfx/image.hpp"

#include <array>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>
#include <atomic>
#include <optional>
#include "../../../multiplayer.h"
#include "../../../update_check/update_check.h"
#include "../../../multiplayer_directory.h"

// 1 in a build that has the project's art server (art_server.h; CMakeLists.txt sets it): art needs no key of the player's.
#ifndef EDEN_HAS_ART_SERVER
#define EDEN_HAS_ART_SERVER 0
#endif

namespace pe::ui
{

// One pressed button (a first press, or a repeat of a held direction or shoulder button).
enum class Key : std::uint8_t
{
    cross,
    circle,
    square,
    triangle,
    options,
    l1,
    r1,
    up,
    down,
    left,
    right,
    l2,
    r2,
    touchpad,
};

// A game file in the games folder.
struct Game
{
    std::string name;
    std::string format; // "NSP", "XCI", "NUP" or "DIR"
    std::string size;   // "1.2 GB"
    std::string file;   // its name in the games folder
    std::string cover;  // image path; empty without cover art
    // Its wide art for Home, as image paths (headless/background_art.h). card: its key art WITH
    // its name or logo, in the art's own shape (16:9 or 2:1); empty without. background: a clean
    // 16:9 picture with no text (the player's, SteamGridDB's or a store screenshot), else the card
    // or the cover blurred past reading; empty while none is ready. Services::card and
    // Services::background tell when one arrives later.
    std::string card;
    std::string background;
    std::uint64_t title_id = 0;
    std::string addons;        // "Update 1.2.0, 2 DLC"; empty without either
    std::string addons_short;  // the same where there is little room: "v1.2.0, 2 DLC"
    std::string version;       // the version it runs as ("3.2.0"): its update's, else its own; empty unknown
    std::string language;      // the language the game will use
    std::string language_note; // set when that is not the chosen one
    // Its mods, and how many of them are switched on. The launcher counts them (Services::mods)
    // when it takes the list and whenever they change. With the game's Mods switch off
    // (Services::mods_enabled) none is on.
    int mods = 0;
    int mods_on = 0;
    bool mods_enabled = true;
    // The download sources that have the game (their names, in the order they are set up in): it
    // can be downloaded from any of them, again once deleted. Empty for a game only on the console.
    std::vector<std::string> sources;
    // Which game it is on the sources (the same on all of them; Download::key); empty without.
    std::string key;
    // Not on the console yet: on its sources only. Its file is the name it gets in roms/.
    bool remote = false;
    // Its versions (Services::game_versions): 0 or 1 starts it at once, 2 or more asks which.
    int versions = 0;
    // How many files of the games folder are this game (one title ID): the list shows it once.
    int files = 1;
};

// ---- game versions: several ways to start one game (headless/game_versions.h) ----
// How a mod or DLC goes with an update of its game (headless/content_compat.h: the same rules for
// every place a game starts from).
enum class Fit : std::uint8_t
{
    yes,
    no,      // made for (or said to work with) other updates; a DLC that needs a newer one
    unknown, // nobody knows: the mod names no build and its Works with is not set
};
// What the player says a mod that names no build of the game works with.
struct WorksWith
{
    bool any = false;
    std::vector<std::uint32_t> updates; // update numbers; 0: no update
    bool set() const
    {
        return any || !updates.empty();
    }
};

// An update installed for a game: in the updates folder, or inside one of its files.
struct VersionUpdate
{
    std::uint32_t version = 0;
    std::string label; // "3.0.3"
    std::string file;  // the game file that holds it; empty: the updates folder
};
// A DLC installed for a game.
struct VersionDlc
{
    std::uint64_t title_id = 0;
    std::string label; // its file's name
};
struct GameVersion
{
    std::string id;    // empty: a new one (set_game_versions gives it one)
    std::string name;  // as shown: the player's, or one made from its update and mods
    bool named = false; // the player named it
    std::string base;  // the game file it starts; empty: the library's
    std::uint32_t update = 0; // 0: no update
    std::string update_label;
    std::vector<std::uint64_t> dlc_off; // DLC it leaves out; every other one is used
    bool own_mods = false;              // false: the game's Mods settings
    std::vector<std::string> mods;      // the mods it uses when own_mods
    std::string save = "main";          // "main": the usual save; otherwise a version's ID
    bool tile = false;                  // a tile of its own on the PS5 home screen
    std::string problem; // why it cannot start now ("Update 3.0.3 not found"); empty when it can
    // What it uses when it starts (headless/content_compat.h): the mods and DLC that fit its
    // update; -1 when not known.
    int mods_used = -1;
    int dlc_used = -1;
};
// How a version's mods and DLC go with its update (Services::check_version).
// All three come from what the start itself decides (content_compat.h Resolve), never from a
// rule of the screen's own.
struct ItemCheck
{
    Fit fit = Fit::yes;
    bool used = true;      // used when this version starts
    bool left_out = false; // on (in the version, or in the game's Mods settings it follows) and still
                           // not used: it does not fit the update, or its version is not set
    bool blocking = false; // in the version's own list and it does not fit: the version cannot start
    bool detected = false; // a mod whose patches or cheats name its builds
    std::string note;      // "Made for 3.0.3", "Needs update 2.0.0 or newer", "Version not set"
};
// How a mod or DLC shows for a version (the version editor, the game's Mods screen): the one
// place that turns a check into on, faded and why. on: used when it starts. usable false: it
// cannot be turned on for this update (faded, with `reason`; Cross is refused). warning: on, and
// it keeps the version from starting (`reason` says so; turning it off is allowed).
struct ItemState
{
    bool on = false;
    bool usable = true;
    bool warning = false;
    std::string reason; // empty when there is nothing to say
};
ItemState item_state(const ItemCheck &check);
struct VersionCheck
{
    std::vector<ItemCheck> mods; // as GameVersions::mods
    std::vector<ItemCheck> dlc;  // as GameVersions::dlc
    // The version's own mods and the DLC it has on that do not fit its update: switching to that
    // update asks to turn them off.
    std::vector<std::string> conflict_mods;
    std::vector<std::uint64_t> conflict_dlc;
    std::string conflicts;       // the same, in a sentence
    std::string problem;         // why it cannot start; empty when it can
    // Following the game's Mods settings: how many of the game's mods that are on it uses and leaves out.
    int mods_used = 0;
    int mods_left_out = 0;
};
struct GameVersions
{
    std::uint64_t title_id = 0;
    std::string last;       // the version started last
    bool automatic = false; // made from the installed updates; changing any makes them the player's
    std::vector<GameVersion> list;
    std::vector<std::string> files;     // the game's files in the games folder, the library's first
    std::vector<VersionUpdate> updates; // installed, newest first
    std::vector<VersionDlc> dlc;
    std::vector<std::string> mods;      // the names of its mods
    // What the game's files hold and cannot be opened for want of a ticket, and nothing else provides.
    bool locked_update = false;
    int locked_dlc = 0;
    bool locked_ticket = false; // a ticket came with one of them but gave no key
    std::string locked_file;    // the name of a file that holds one
};

// A download source: a place on the network with games (headless/remote/remote.h).
struct SourceInfo
{
    std::string name;
    std::string address;
    bool refreshing = false; // its game list is being read
    bool online = false;     // the last look at it worked
    std::string error;       // why the last look failed, or what is wrong with its entry (English)
    int games = 0;
};
struct Sources
{
    bool configured = false; // sources.json names at least one source
    std::string setup_file;  // where sources.json goes
    std::string error;       // what is wrong with sources.json itself (English)
    std::vector<SourceInfo> list;
    // Changes when a source's games, their covers or the downloaded files changed: the Library
    // reads its list again.
    std::uint64_t generation = 0;
    int ftp_port = 2121; // the console's FTP server, which writes the downloads; it has to run
};

// The sync of a game's save data with the profile's save store (save-sync.json): before the game
// starts, and once the menu is back after it ended.
enum class SaveSyncStage : std::uint8_t
{
    idle,
    working,
    conflict, // both changed since they were last the same: the player chooses (choose_save_data)
    done,
    failed,
};
enum class SaveSyncOutcome : std::uint8_t
{
    same,       // nothing to do
    uploaded,   // the console's save data went to the server
    downloaded, // the server's replaced the console's (the console's is in the backups)
    kept,       // a conflict left as it is
    no_game,    // the server does not have the game, so it cannot keep its save data
};
struct SaveSync
{
    SaveSyncStage stage = SaveSyncStage::idle;
    bool before = true;      // before the game starts; false: after it ended
    std::string game;        // its name
    std::string profile;     // the profile's name
    std::string server;      // where it syncs to: "alex on http://nas:3000"
    SaveSyncOutcome outcome = SaveSyncOutcome::same; // done: what happened
    std::string error;       // failed: why (English, technical)
    // Failed because the server is older than the save sync takes (shown until the player confirms
    // it): its version and the oldest one taken.
    bool too_old = false;
    std::string server_version;
    std::string needed_version;
    // A conflict: when each was last changed (seconds since 1970, 0: not known), and the device
    // that changed the server's.
    std::int64_t console_time = 0;
    std::int64_t server_time = 0;
    std::string server_device;
};
// What the player chose in a conflict.
enum class SaveChoice : std::uint8_t
{
    console, // the console's goes to the server
    server,  // the server's replaces the console's
    neither, // both stay as they are
};

// Settings > Save sync: each profile and where it keeps its save data (save-sync.json).
struct SaveSyncProfile
{
    std::string name;
    bool current = false; // the one playing
    bool linked = false;  // its entry names a server
    std::string server;   // where: "player @ http://nas:3000" (who, when known)
    std::string note;     // what is wrong with its entry (English); empty when nothing
};
struct SaveSyncSetup
{
    std::vector<SaveSyncProfile> profiles;
    std::string error; // save-sync.json cannot be read (English): nothing syncs
    bool automatic = true;
    std::string file;  // where save-sync.json is, for editing it over FTP
};
// A server a profile can be paired with: a download source whose kind of server can pair.
struct PairServer
{
    std::string name;
    std::string address;
};
// A pairing: the code shown, approved on the server signed in as the profile's user.
enum class PairingStage : std::uint8_t
{
    idle,
    asking,  // the server is asked for a code
    waiting, // the code shows: approve it on the server
    done,    // approved: the profile syncs with that user
    failed,  // see error; denied and expired say so
};
struct PairingStatus
{
    PairingStage stage = PairingStage::idle;
    std::string profile;  // its name
    std::string server;   // the server's name
    std::string code;     // to tell the request on the server's page
    std::string address;  // the page that approves it, the code in it (the QR code)
    int seconds_left = 0; // until the code expires
    std::string user;     // done: who it signed in as
    bool denied = false;  // failed: the player said no on the server
    bool expired = false; // failed: nobody approved it in time
    std::string error;    // failed otherwise (English)
};

// A game in the download queue.
enum class DownloadState : std::uint8_t
{
    queued,
    downloading,
    verifying, // one that goes on from where it was: what its files have is read first, for the check
               // of their contents (done goes up to where it goes on)
    failed,
};
struct Download
{
    std::string key;     // which game it is (Game::key)
    std::string file;    // its file in roms/ once downloaded (from this source)
    std::string name;
    std::string source;  // the name of the source it comes from
    std::string cover;
    DownloadState state = DownloadState::queued;
    std::uint64_t done = 0;
    std::uint64_t total = 0; // 0 when not known
    std::uint64_t rate = 0;  // bytes a second while it downloads; 0 when not known yet
    std::string error;       // why it failed (English, technical)
};

struct Recent
{
    std::string file;
    std::string title;
    std::string cover;
    std::uint64_t title_id = 0; // 0: not known yet
};

// The home screen's content.
struct Home
{
    bool setup_ready = false; // the game files folder can be read: games are listed and can start
    // Keys and firmware passed their startup checks. Without them only unencrypted games start
    // (NUP containers, extracted game folders); .nsp and .xci need them (Services::launch_blocked).
    bool keys_ready = false;
    std::string status;    // a setup or launch problem; empty when there is none
    bool launch_failed = false; // the status is about the game that just failed to start
    std::string last_file; // the last game played; empty before the first one
    bool last_exists = false;
    std::string last_title;
    std::string last_caption;
    bool last_caption_warning = false; // the caption says what is wrong with the game
    std::string last_cover;
    // What the last game comes with, when it can be started: its title ID, its update and DLC
    // (as Game::addons) and the language it will use. Its mods are counted by the launcher.
    std::uint64_t last_title_id = 0;
    std::string last_addons;
    std::string last_language;
    int last_mods = 0;
    int last_mods_on = 0;
    std::vector<Recent> recents; // the last few played, then the library as it was last read
    std::string system_status;
};

// Button mapping: which DualSense button presses each of the game's buttons, on every controller.
// The game's buttons: A B X Y L R ZL ZR + - and the two stick presses; the DualSense buttons:
// Cross Circle Square Triangle L1 R1 L2 R2 L3 R3 Options Create Touchpad. A mapping never names
// a DualSense button twice (headless/button_mapping.h).
constexpr int kGameButtons = 12;
constexpr int kPadButtons = 13;
using ButtonMapping = std::array<int, kGameButtons>;
constexpr ButtonMapping kDefaultMapping = {1, 0, 3, 2, 4, 5, 6, 7, 10, 12, 8, 9};
// The game button takes the DualSense button; the one that had it gets this one's old one.
inline ButtonMapping assign_button(ButtonMapping mapping, int game, int pad)
{
    for (int other = 0; other < kGameButtons; ++other)
        if (other != game && mapping[static_cast<std::size_t>(other)] == pad)
            mapping[static_cast<std::size_t>(other)] = mapping[static_cast<std::size_t>(game)];
    mapping[static_cast<std::size_t>(game)] = pad;
    return mapping;
}

// One of the people who play on this console.
struct Profile
{
    std::string name;
    bool playing = false; // games start as this one
    std::string character; // the name its player gave their character; empty until they do
    // The pictures it can have, as files: the default (its character's), the characters', and last
    // its own from elsewhere when own_picture. Games show the chosen one.
    std::vector<std::string> pictures;
    int picture = 0;
    bool own_picture = false;
    bool hidden = false; // not in the main picker (user_page.hpp)
    std::vector<int> left_out; // the profiles not in this one's games, as places in the list
};
// What became of a typed name.
enum class NameResult
{
    saved,
    cut,      // to what a profile's name can hold
    numbered, // another profile has it: "Alex 2"
    empty,    // no name: the old one stays
    failed,   // could not be written
};
// The PS5 user who started the app got a profile of their own, or could not (all eight are taken).
struct ProfileArrival
{
    enum class What
    {
        none,
        made,
        full,
    } what = What::none;
    std::string user; // the PS5 user's name
};

// The setup guide's steps (setup.cpp), by the id kept in Preferences::introduced once the player
// has been shown one. After an update the guide offers ("New options") what the player has not
// seen:
//  - a new step: add its id here and its case in setup.cpp's setup_step();
//  - a new choice in a step shown before: add its line to the step's table (tokens.hpp
//    kBackgrounds, kSoundSets, kHomeMusic, kMenuMusic; motion.cpp; setup.cpp kGlints, kPictures) and
//    nothing else: the step comes back with a "New" tag on the choice, and what the player had
//    chosen stays. A choice's id is never renamed or reused.
// A new step with choices lists their ids in Launcher::setup_choice_ids (setup.cpp); which ids a
// player has seen is setup_choices.hpp's. Ids are lowercase letters, digits and '-'
// (settings_store.h ValidLauncherId).
inline constexpr const char *kSetupSteps[] = {"data-folder",      "other-emulator",   "game-files",   "language",         "look",             "home-pictures",    "home-name",        "home-character",   "app-background",
                                              "home-music",       "menu-music",       "background-art",
                                              "video-preset",     "frame-generation",  "home-tiles",       "interface-sounds",
                                              "focus-motion",     "focus-glint",
                                              "achievement-sharing", "mods-cheats",   "console-memory",   "logs", "features"};

// hud.h kHudFieldDefault: all but CPU, GPU and the render size; the heat in builds for testing alone (kHeatByDefault).
#ifdef MKW_DIAGNOSTIC_INPUT
inline constexpr int kDefaultHudFields = 0xecf;
#else
inline constexpr int kDefaultHudFields = 0xcf;
#endif

struct Preferences
{
    // For the whole app, whoever plays (headless/player_start.h, home_art.h).
    bool ask_player_app = true; // (with two users or more)
    bool ask_player_tile = true;
    // Settings > Updates: UPDATE_CHANNEL_BETA or _STABLE, one for the console.
    int update_channel = UPDATE_CHECK_DEFAULT_CHANNEL;
    // Settings > Achievements: they are followed at all; a pop-up over the game when one is earned; its sound.
    bool achievements = true;
    bool achievement_popup = true, achievement_sound = true;
    bool achievement_groups = false; // the page of all games: a game's saves as one entry
    bool achievement_sharing = true; // what was earned and is not confirmed yet is sent, without a name, to be counted
    bool hud = true;
    // The FPS overlay's look: what its line shows (a bit per field, hud.h's kHudField*, from the
    // renderer up to the ping), its size (0 1x, 1 1.5x, 2 2x) and corner (top left, top right,
    // bottom left, bottom right).
    int hud_fields = kDefaultHudFields; // settings_store.h's default
    int hud_size = 0;
    int hud_corner = 0;
    int volume = 100; // game volume, 0-100
    bool mute = false;
    bool detailed_logging = false;
    bool immediate_logs = false; // every log line written as it comes; from the next start
    bool logs = false;           // the app writes its log files at all (off for players); from the next game
    int renderer = 1; // 0 OpenGL, 1 Vulkan
    int resolution = 2;
    int filter = 0;
    int refresh = 0; // the output while a game runs: 0 60 Hz, 1 120 Hz
    int output = 0;  // the size of the picture, menu and games: 0 1080p, 1 1440p, 2 2160p
    // Frame generation (Vulkan only): between a game's own frames, show frames generated from
    // them, up to the output's rate.
    bool frame_gen = false;
    int frame_gen_type = 2;        // index into kFrameGenTypeKeys: 0 AMD FSR 3, 1 Lossless Scaling, 2 MihawkGen (default)
    int frame_gen_target = 0;      // index into kFrameGenTargetKeys: 60, 90, 120
    bool vibration = true;
    int vibration_strength = 100; // percent of what a game asks for: 25, 50, 75 or 100
    int rumble_feel = 0;          // 0 as the game sends it, 1 stronger
    int menu_rumble = 2;          // the menu's own: 0 off, 1 light, 2 normal, 3 strong
    int language = 0;
    int menu_volume = 70; // launcher sounds, 0-100
    int anti_aliasing = 0;    // Video: off, FXAA, SMAA (settings_store.h kAntiAliasingKeys)
    int anisotropy = 0;       // Video: auto, 2x, 4x, 8x, 16x
    int fsr_sharpness = 30;   // Video: percent, steps of 10
    bool amd_fsr31 = true;    // Video: AMD FSR 3.1 in place of a game's own upscaler (an adventure game)
    // Accessibility: how the launcher itself is shown (theme.hpp, Look).
    bool large_text = false;
    bool high_contrast = false;
    bool reduce_motion = false;
    // The launcher's theme and accent preset, by id (theme.hpp); "" is the theme's own accent.
    std::string theme = "slate";
    std::string accent;
    // How the highlight moves (motion.hpp FocusStyle), by id; "" is the default (Glide).
    std::string focus_motion;
    // The launcher's sound set (Settings > Audio > Interface sounds), by id; "" is the default
    // (Soft: none was ever chosen). The frontend plays the frame's cues from it.
    std::string interface_sounds;
    // Settings > Audio: the launcher's music (the frontend plays it): the menus' (every page but
    // Home, tokens.hpp kMenuMusic) and Home's (kHomeMusic). Each: the app's pieces ticked (_pieces,
    // a bit per row; all three by default) or, with none, the row _music (below kMusicPieces:
    // silence); their volume, 0 (off) to 100.
    int menu_pieces = 7;
    int menu_music = 0;
    int home_pieces = 7;
    int home_music = 0;
    int music_volume = 60;
    int sound_output = 0; // Settings > Audio: 0 automatic, 1 stereo, 2 surround (settings_store.h kSoundOutputKeys)
    // Performance: speed against accuracy, for every game.
    bool block_list = false;    // compile the code of earlier sessions ahead
    bool async_shaders = true;  // draw before a new shader is ready
    bool fast_gpu = false;      // the emulator's lowest GPU accuracy
    bool unsafe_cpu = false;    // inexact floating-point shortcuts
    bool unsafe_dma = false;    // unsafe DMA accuracy
    bool reactive_flushing = true;  // off is faster; some effects break
    bool skip_invalidation = false; // fewer invalidations of what the GPU caches hold
    // Memory and speed fixes (settings_store.h, FixSettings), from the next start.
    bool heap_scratch = true;
    bool gpu_zero_skip = true;
    bool free_hooks = true;
    bool asset_store = false;
    bool guest_cores = true;
    bool texture_cache = true;
    bool direct_renderer = true; // the NVN direct renderer (settings_store.h FixSettings), from the next start
    // Accessibility: each game's wide art for Home, downloaded in the background
    // (headless/background_art.h); the player's SteamGridDB key (its heroes are the backgrounds then).
    bool background_art = EDEN_HAS_ART_SERVER;
    std::string art_key;
    // Appearance > Game pictures on Home: 0 the game on the card is a square as the others are, 1 its wide picture. -1: never
    // chosen (the setup guide asks a new player, with nothing chosen for them): the wide one, as Home had it before.
    int home_pictures = -1;
    bool home_wide() const
    {
        return home_pictures != 0;
    }
    // Appearance > Game name on Home: the side of its letters in the character's colour (0) or in the letters' own, darker (1).
    int home_name_side = 0;
    // Home's figure: the character who stands at the right (art/characters/<id>/figure.glb). Empty, as it is: nobody, and
    // nothing of a figure is read or drawn. Appearance > Character on Home.
    std::string home_figure;
    // Beside it: the row's last square is there; false: the row ends before the character.
    bool home_last_game = true;
    // Home asks which picture to use when several fit a game equally well (Services::art_question).
    bool art_questions = true;
    // In a character's look: they stand on Home; false: the row of games has the whole width.
    bool home_look_figure = true;
    // Appearance > Focus glint: the focused game's frame (motion.hpp FocusGlint): 0 the turning ring
    // and the light (the default), 1 the ring only, 2 off (settings_store.h kFocusGlintKeys).
    int focus_glint = 0;
    ButtonMapping mapping = kDefaultMapping; // Settings > Controls > Button mapping
    // Settings > Appearance > App background: a tok::kBackgrounds id.
    std::string app_background = "tree-house";
    // Settings > Appearance > Theme (theme.hpp look_for()): one of look_style.cpp; "": the character's own.
    std::string surfaces;
    // Under it, for a look with a light ground: that look in its dark version (look_dark.hpp).
    bool darker_colors = false;
    // The setup guide: the steps already shown (kSetupSteps ids). new_install: no launcher
    // preferences had been saved before this start (read, never saved).
    std::vector<std::string> introduced;
    SetupChoices shown_choices; // and the choices each was shown with (setup_choices.hpp)
    bool new_install = false;
};

// What one game does differently from Settings (Library > Game settings). Each value is -1 while
// the game follows Settings; switches are 0 off, 1 on.
struct GameSettings
{
    int renderer = -1;   // 0 OpenGL, 1 Vulkan
    int resolution = -1; // index into Services::resolution_labels
    int filter = -1;     // index into Services::filter_labels
    int refresh = -1;    // 0 60 Hz, 1 120 Hz
    int hud = -1;        // FPS overlay
    int frame_gen = -1;  // frame generation (Vulkan only)
    int frame_gen_type = -1;        // index into kFrameGenTypeKeys
    int frame_gen_target = -1;      // index into kFrameGenTargetKeys
    int volume = -1;     // game volume, 0-100
    int mute = -1;
    int vibration = -1;
    int language = -1;   // index into Services::language_labels
    int controller = -1; // 0 Pro Controller, 1 handheld, 2 two small controllers, 3 left small controller, 4 right small controller
    bool own_mapping = false; // the game has a button mapping of its own
    ButtonMapping mapping = kDefaultMapping;
    // The Performance switches, in the order of Preferences: block list, async shaders, fast GPU,
    // unsafe CPU, unsafe DMA, reactive flushing, skip invalidation.
    std::array<int, 7> performance{-1, -1, -1, -1, -1, -1, -1};
    int64_t rng_seed = -1;
    // Console memory (headless/memory_size.h): -1 Auto, else 0 4 GB, 1 6 GB, 2 8 GB. memory_auto:
    // the size Auto gave the game's last start when above 4 GB (6 or 8; 0 otherwise), and
    // whether that was for its mods (else the game needed it). Only memory_size is saved.
    int memory_size = -1;
    int memory_auto = 0;
    bool memory_auto_for_mods = false;
    int anti_aliasing = -1; // index into Preferences::anti_aliasing's choices (off, FXAA, SMAA)
    int anisotropy = -1;    // index into Preferences::anisotropy's choices (auto, 2x, 4x, 8x, 16x)
};

// A video preset (Settings > Video > Preset, a game's own in Game settings > Video): the values
// it sets, as indices like Preferences' (headless/video_presets.h has the table).
struct VideoPreset
{
    const char *name = ""; // TR()-marked English: "Low", "Balanced", "High", "Ultra"
    int resolution = 2;    // index into Services::resolution_labels
    int filter = 0;        // index into Services::filter_labels
    int anti_aliasing = 0;
    int anisotropy = 0;
    bool operator==(const VideoPreset &other) const
    {
        return resolution == other.resolution && filter == other.filter && anti_aliasing == other.anti_aliasing &&
               anisotropy == other.anisotropy;
    }
};
// The preset recommended for a game, and why: tested (this port's own measurements of the game)
// or measured (the game's last session on this console).
struct VideoRecommendation
{
    int preset = -1; // index into Services::video_presets(); -1: none
    enum class Source : std::uint8_t
    {
        none,
        tested,
        measured,
    } source = Source::none;
    bool at_60 = false; // it ran at 60 FPS by itself when it was played last (game_rates.h)
};

// One cheat of a mod that lists several: each is chosen on its own.
struct Cheat
{
    std::string name;     // as its file names it
    bool enabled = false; // chosen: runs when its mod is on
    bool fits = true; // its file is for the version that launches
};

// A mod of one game, from the game files folder's mods/<title ID>/, or packed for another loader
// in a folder of its own in mods/ (headless/mods.h: Atmosphere's contents/<title ID>/ and
// exefs_patches/, or a mod folder naming no game that was matched or given to the game).
struct Mod
{
    std::string name;    // its folder's name
    std::string kind;    // what it is made of: "Patch", "Files", "Cheats"
    bool enabled = true; // used when the game starts
    std::vector<Cheat> cheats; // its cheats when it lists several; empty for a single one
    bool other_release = false; // another release of it runs with the version that launches
    // With the update the game's Mods settings start with (the versions that follow them, else
    // the newest update): whether it fits, and why not ("Made for 3.0.3", "Version not set").
    Fit fit = Fit::yes;
    std::string note;
    bool left_out = false;  // on, and still not used: it does not fit, or its version is not set in a game with versions
    bool detected = false;  // its patches or cheats name the builds it is for: Works with is not asked
    WorksWith works_with;   // the player's (or its folder's works-with.txt)
    std::string where;      // where it was found when not in mods/<title ID>/: "Atmosphere layout", ...
    bool elsewhere = false; // it does not fit the version that starts, but another one that is installed
    bool given = false;     // a mod naming no game that the player gave this game (Square takes it back)
    // Cheats an earlier version downloaded (headless/cheats_files.h): cheats lists those for the version of the game
    // that starts, and cheats_note says when there are none or the version is not known.
    bool database = false;
    std::string cheats_note;
    // Installed from GameBanana (headless/mod_install.h): it can be removed here, and newer says the
    // site has another file or version of it.
    std::uint64_t site = 0; // its ID there; 0: not from the site
    bool newer = false;
    bool cheats_only = false; // nothing but cheats: listed under Cheats
};

struct BrowseMod
{
    std::uint64_t id = 0;
    std::string name, author, version;
    bool installed = false;
    bool sensitive = false; // has content ratings; listed only when the player asked for such mods
    std::uint64_t likes = 0;
    std::int64_t downloads = -1; // -1: not read yet
    bool update = false;         // installed, and there is something newer
    bool fits = false;           // a file says it is for the version that launches
    bool link_only = false;      // no file on GameBanana
    std::string site{};          // "": GameBanana; else the other site's name
};
struct BrowseGame
{
    std::uint64_t id = 0;
    std::string name;
};
// What the Mods list is asked for. any: a mod matching one of the kinds of filter switched on is
// listed, else it has to match all of them; several categories always mean any of them.
struct BrowseQuery
{
    int sort = 0; // gamebanana.h Sort
    std::string name;
    std::vector<std::uint64_t> categories;
    bool featured = false, fits = false, installed = false, has_file = false;
    bool any = false;
};
struct BrowseCategory
{
    std::uint64_t id = 0, count = 0;
    std::string name;
};
struct BrowseList
{
    bool busy = false;
    std::string error;             // plain words; empty: none
    bool pick = false;             // which of games[] is this title: the player chooses
    std::vector<BrowseGame> games; // the site's matches for the title's name
    std::vector<BrowseMod> mods;
    bool more = false; // further pages
    std::vector<BrowseCategory> categories; // of the game, once read
};
struct BrowseFile
{
    std::uint64_t id = 0, size = 0, downloads = 0;
    std::string name;
    std::string refusal; // why it cannot be installed; empty: it can
    std::string version{}; // of the release, as its author wrote it
    std::string date{};    // "2026-03-14"
    std::string says{};    // the game versions it says it is for; empty: none said
    bool fits = false;   // it says the version that launches
    bool older = false;  // archived by its author
};
// Another place a mod can be had from (mod_links.h).
struct BrowseSource
{
    std::string url, host, label; // url: a Mega link's part after # is its key, never to be logged
    int kind = 0;                 // Eden::ModLinks::Kind
    bool same = false;            // names the same file as one before it (a mirror)
    std::string note;             // why it did not work, when it was tried
};
struct BrowsePage
{
    std::uint64_t id = 0; // 0: none asked for
    bool busy = false;
    std::string error;
    std::string name, author, version, text;
    std::uint64_t downloads = 0;
    bool installed = false, obsolete = false;
    std::string site; // "": GameBanana; else the other site's name: a phone downloads its files
    int pictures = 0;
    std::vector<BrowseFile> files;
    std::vector<BrowseSource> sources; // likely first; the ones that are no downloads last
    int preferred = 0; // the file to have selected
    std::string note;  // why that is not one made for the version that launches
};
struct ModInstall
{
    enum class Stage : std::uint8_t
    {
        none,
        downloading,
        installing, // checked and unpacked
        confirm,    // warning says why the player is asked before it goes on
        choose,     // the source has these files: the player says which
        done,
        failed,
    };
    Stage stage = Stage::none;
    std::uint64_t mod = 0;
    std::uint64_t received = 0, total = 0;
    std::string message, warning;
    std::string yes, no;              // the confirmation's two answers, when not the usual
    std::vector<std::string> choices; // choose: one line per file
    bool pausable = false;
    bool reopenable = false; // the PS5's browser can be opened on the page again
    std::string phone;       // meanwhile: the page a phone sends the file from
    std::string name{};      // the mod's
    std::string source;               // of another source than GameBanana: its address
};
// A download the player paused, kept for a few days.
struct PausedDownload
{
    std::string id, name, host;
    std::uint64_t size = 0, done = 0;
};

// What an item of a game's list can't, or may not, be on together with (headless/clashes.h).
struct ModClash
{
    std::string mod, cheat; // cheat: empty for the mod itself
    bool certain = false;   // "can't be on together", else "may clash"
    std::string with;       // the other item's name
    std::string why;
    std::vector<std::pair<std::string, std::string>> off; // certain: what to switch off (mod, cheat)
};
struct ClashState
{
    bool checked = false; // found is of the game's mods as they are now
    bool busy = false;
    std::vector<ModClash> found;
};

// A mod in mods/ that names no game and that no installed game's build IDs matched (headless/mods.h):
// the player can give it to a game in that game's Mods list.
struct LooseMod
{
    std::string name; // its folder's name
    std::string kind; // "Patch", "Files", "Cheats"
};

// Where a save to import was found, in the game files folder.
enum class SaveSource : std::uint8_t
{
    none,
    folder,  // save-import/<title ID>/, copied by hand
    ryujinx, // ryujinx/, a Ryujinx data folder
};

// The games on the PS5's own home screen (Settings > PS5 home screen, and each game's settings):
// a tile there starts its game in EglantinePS5 (headless/home_tiles.h).
struct HomeTiles
{
    bool available = false; // this build can make tiles, and reaches the folder they go in
    bool all = false;       // every game gets one, the ones added later too
    int tiles = 0;          // how many there are
    // What ShadowMountPlus, which puts them on the home screen, said the last time it was told of
    // a change: 0 not told yet, 1 it answered, 2 it did not answer, 3 it answered and scans later.
    int loader = 0;
    // Tiles that were removed and are still on the home screen: ShadowMountPlus takes them off
    // once Tengu is closed.
    int waiting = 0;
};

// The upload page a phone or a PC sends a picture to (Game settings > Art > Upload).
struct ArtUpload
{
    enum class State : std::uint8_t
    {
        off,
        waiting,   // the page is served: open the address
        receiving, // a picture is arriving
        done,      // it was converted and is shown
        failed,    // the server could not start, or the picture could not be used
    };
    State state = State::off;
    std::string url;     // http://<console>:<port>/<token>
    std::string message; // what happened, for the screen
    std::uint64_t received = 0;
};

// What a folder holds, for Settings > Game files. Counts are -1 without the subfolder.
struct FolderInfo
{
    bool keys = false;
    int firmware = -1;
    int games = -1;
};

// A data folder of our own, when there are two (headless/data_dir.h: /data/Tengu and /data/tengu).
struct DataFolder
{
    std::string path;
    int games = 0;
    int saves = 0;
    bool in_use = false;
};

// Another emulator's data on this console (the setup guide).
struct OtherEmulator
{
    std::string name;   // "ProsperoEden"
    std::string folder; // "/data/prosperoeden"
    int games = 0;      // files and folders that can be moved over
    int saves = 0;      // games that have saves there
    enum class Files { none, here, missing } files = Files::none; // its keys and firmware: none there, all of it here too, or missing here
};

// How much a game has been played (headless/play_time.h): every version of it together.
struct PlayRecord
{
    std::uint64_t seconds = 0; // in all
    std::int64_t last = 0;     // Unix time of its last session's end; 0 never played
    unsigned sessions = 0;
};

class Services : public CharacterFiles, public LongJobServices, public SpaceServices, public FileCheckServices
{
  public:

    // ---- home ----
    virtual Home home() = 0;
    virtual std::string clock() = 0;   // "14:05"
    // The time now as Unix time (for "Played 2 hours ago").
    virtual std::int64_t now()
    {
        return static_cast<std::int64_t>(std::time(nullptr));
    }
    // A game's play time (by title ID; any version's ID finds the game). Cheap: read once and kept
    // until home() is read again.
    virtual PlayRecord play_time(std::uint64_t title_id)
    {
        (void)title_id;
        return {};
    }
    // A game's achievements (by title ID; any version's ID finds the game), of each of its saves. Reads a few small files:
    // ask when a page that shows them opens, not every frame.
    virtual Achievements achievements(std::uint64_t title_id)
    {
        (void)title_id;
        return {};
    }
    // Sets one of a save (AchievementSave::save) aside, or takes it back. False: it could not be kept.
    virtual bool set_achievement_aside(std::uint64_t, const std::string &, const std::string &, bool)
    {
        return false;
    }
    // achievements() is also asked from a thread beside the menu: this is called on the menu's thread before a
    // round of those, for what must be looked up there (the player).
    virtual void achievements_prepare()
    {
    }
    // The games and saves the player has a record of achievements for (base title IDs), the latest played first. Cheap:
    // only the files' names and beginnings are read.
    virtual std::vector<AchievementSave> achievement_games()
    {
        return {};
    }
    // Another number each time a save that changed was read again while the menu is open.
    virtual unsigned achievements_changed()
    {
        return 0;
    }
    // Trophy packs that players made (pack_data.hpp); nullptr: there is no marketplace.
    virtual PackServices *packs()
    {
        return nullptr;
    }
    // Reports on how well games run (report_data.hpp); nullptr: there is no site for them.
    virtual ReportServices *reports()
    {
        return nullptr;
    }
    // The players (bit 0 is player 1) whose controller is connected right now.
    virtual unsigned controllers()
    {
        return 1u;
    }
    virtual std::string version() = 0; // "v1.000.040"
    // A newer release than this one is listed (asked once per launch): handed over once, when the
    // answer has come.
    virtual UpdateCheck update_check()
    {
        return {};
    }
    // Asks now, on the chosen channel; update_check() says how it goes.
    virtual void check_for_update() {}
    // True once, when the first stable release has just appeared.
    virtual bool take_stable_note()
    {
        return false;
    }
    virtual bool take_update(UpdateOffer *)
    {
        return false;
    }
    // Installing it (the offer must be installable): begin downloading and unpacking it beside the
    // app (false: it could not begin), where that is, stop it (nothing is changed before
    // apply_update), and once it is ready the go-ahead (true: the app must close now; its files
    // are replaced once it has). finish_update after a cancel or a failure.
    virtual bool start_update()
    {
        return false;
    }
    virtual UpdateStatus update_status()
    {
        return {};
    }
    virtual void cancel_update()
    {
    }
    virtual bool apply_update()
    {
        return false;
    }
    virtual void finish_update()
    {
    }

    // ---- library ----
    virtual std::vector<Game> games() = 0; // reads every game file: slow
    // The value the launcher hands back to start a game.
    virtual std::string game_path(const std::string &file) = 0;
    // Whether a game's file is still in the game files folder (one look at the file, no reading).
    virtual bool game_exists(const std::string &)
    {
        return true;
    }
    // Why a game cannot start with this setup (an encrypted one while keys or firmware are
    // missing), in the player's language; empty when it can.
    virtual std::string launch_blocked(const std::string &)
    {
        return {};
    }
    virtual bool docked(std::uint64_t title_id) = 0;
    virtual bool set_docked(std::uint64_t title_id, bool docked) = 0;
    virtual GameSettings game_settings(std::uint64_t title_id) = 0;
    virtual bool set_game_settings(std::uint64_t title_id, const GameSettings &settings) = 0;

    // ---- settings ----
    virtual Preferences preferences() = 0;
    virtual bool set_preferences(const Preferences &preferences) = 0;
    virtual const std::vector<std::string> &resolution_labels() = 0; // "1x (native)"
    virtual const std::vector<std::string> &resolution_keys() = 0;   // "1x"
    virtual const std::vector<std::string> &filter_labels() = 0;
    // The video presets, lowest first (empty: the build has none, and no preset row shows), and
    // the one recommended for a game.
    virtual const std::vector<VideoPreset> &video_presets()
    {
        static const std::vector<VideoPreset> none;
        return none;
    }
    virtual VideoRecommendation video_recommendation(std::uint64_t)
    {
        return {};
    }
    // Frame generation: 0 this build has none (its settings are not shown), 1 the user's
    // Lossless.dll is missing (they are shown greyed out), 2 ready.
    virtual int frame_gen_state()
    {
        return 0;
    }
    virtual const std::vector<std::string> &language_labels() = 0;
    virtual std::string language_region(int language) = 0;
    virtual std::string setup_details() = 0;
    // The last logs in one file without what a public report should not say (`games`: names to take out); its path.
    enum class Report { made, no_logs, failed };
    virtual Report make_report(const std::vector<std::string> &games, std::string *file) = 0;

    // ---- game files ----
    // The subfolder names of a folder; false when it cannot be opened.
    virtual bool folders(const std::string &directory, std::vector<std::string> *names) = 0;
    virtual FolderInfo folder_info(const std::string &directory) = 0;
    virtual std::string files_folder() = 0;       // in use by this process
    virtual std::string saved_files_folder() = 0; // used from the next start; empty when none
    virtual std::string default_files_folder() = 0;
    virtual bool set_files_folder(const std::string &directory) = 0;
    virtual int filesystem_access() = 0; // 0: the whole filesystem
    // Both data folders while the player has not said which one is used; none otherwise. The answer applies at the next start.
    virtual std::vector<DataFolder> data_folders() { return {}; }
    virtual bool choose_data_folder(const std::string &) { return false; }
    // Folders laid out as ours that hold games, on the console's storage and its drives (ours, the default, first).
    virtual std::vector<DataFolder> game_places() { return {}; }
    // Other emulators with games or saves to take over; none: the guide does not ask. Reads the storage.
    virtual std::vector<OtherEmulator> other_emulators() { return {}; }
    // Whether saves can be copied (there are none of our own), and from which folder they will be at the next start.
    virtual bool can_copy_saves() { return false; }
    virtual std::string files_copy_folder() { return {}; } // the keys' and the firmware's, the same way
    virtual bool set_files_copy_folder(const std::string &) { return false; }
    virtual std::string save_copy_folder() { return {}; }
    virtual bool set_save_copy_folder(const std::string &) { return false; } // empty: not copied
    // Moves its games, updates and mods to ours; what happened, for the screen.
    virtual bool move_games(const std::string &, std::string *) { return false; }

    // ---- save transfer: a game's save in from, or out to, a folder (not in every build) ----
    // ---- profiles: who is playing ----
    // Each profile keeps its own save data and its own recently played games. Empty: this build
    // has none to choose from.
    virtual std::vector<Profile> profiles()
    {
        return {};
    }
    // The profile games start with from now on.
    virtual bool choose_profile(int)
    {
        return false;
    }
    // A new profile, named by itself; its place in the list, or -1 (eight is the most).
    virtual int add_profile()
    {
        return -1;
    }
    // The next (step 1) or the one before (step -1) of the names a profile can take: the PS5
    // users signed in, then "Player 1" to "Player 8".
    virtual bool rename_profile(int, int)
    {
        return false;
    }
    // A name typed on the system keyboard, for a profile or (character) its character; nullopt when
    // cancelled. Blocking: on a thread of its own. Throws when the keyboard cannot be opened.
    virtual std::optional<std::string> ask_profile_name(const std::string & /*initial*/, bool /*character*/,
                                                        const std::atomic<bool> & /*stop*/)
    {
        return std::nullopt;
    }
    virtual NameResult name_profile(int, const std::string &)
    {
        return NameResult::failed;
    }
    // An empty name takes the character's name away.
    virtual NameResult name_character(int, const std::string &)
    {
        return NameResult::failed;
    }
    // The picture games show for the profile: an index into Profile::pictures.
    virtual bool choose_profile_picture(int, int)
    {
        return false;
    }
    // Once per start of the app, for the launcher to say.
    virtual ProfileArrival take_profile_arrival()
    {
        return {};
    }
    // Leaves a profile out of the main picker, or puts it back; false for the last one that is left in it.
    virtual bool hide_profile(int, bool)
    {
        return false;
    }
    // Not offered (or offered again) in the games of the first profile: the second one.
    virtual bool leave_out_profile(int, int, bool)
    {
        return false;
    }
    // Takes a profile off the list; its save data stays on the console. Not the one playing.
    virtual bool remove_profile(int)
    {
        return false;
    }

    virtual bool save_transfer_available()
    {
        return false;
    }
    // What there is to import for the game.
    virtual SaveSource save_import_source(std::uint64_t)
    {
        return SaveSource::none;
    }
    // Each returns whether it was done, with what to tell the player in message.
    virtual bool save_import(std::uint64_t, std::string *)
    {
        return false;
    }
    virtual bool save_export(std::uint64_t, std::string *)
    {
        return false;
    }

    // ---- mods: patches, replacement files and cheats the player added for a game ----
    virtual std::vector<Mod> mods(std::uint64_t)
    {
        return {};
    }
    virtual bool set_mod_enabled(std::uint64_t, const std::string &, bool)
    {
        return false;
    }
    // The clash check: asked with the list just read (on: the game's Mods switch), answered later;
    // clash_revision changes when clashes has something new.
    virtual void check_clashes(std::uint64_t, const std::vector<Mod> &, bool)
    {
    }
    virtual ClashState clashes(std::uint64_t)
    {
        return {};
    }
    virtual unsigned clash_revision()
    {
        return 0;
    }
    // One cheat of a mod that lists several. Choosing one of a group (two frame rates) takes the
    // other out: the list is read again afterwards.
    virtual bool set_cheat_enabled(std::uint64_t, const std::string &, const std::string &, bool)
    {
        return false;
    }
    // One switch for all of a game's mods (the Library's Mods switch), on unless turned off. The
    // mods keep their own switches behind it.
    virtual bool mods_enabled(std::uint64_t)
    {
        return true;
    }
    virtual bool set_mods_enabled(std::uint64_t, bool)
    {
        return false;
    }
    // The mods that name no game and are nobody's yet, and giving one to a game (or taking it back).
    virtual std::vector<LooseMod> loose_mods()
    {
        return {};
    }
    virtual bool give_mod(std::uint64_t, const std::string &, bool)
    {
        return false;
    }
    // Where a cheat file of the player's goes, with the name it needs for the version that starts.
    virtual std::string cheats_file(std::uint64_t)
    {
        return {};
    }
    // Settings and the setup guide: mods with content ratings in the list. Off until the player turns them on.
    virtual bool show_sensitive_mods()
    {
        return false;
    }
    virtual bool set_show_sensitive_mods(bool)
    {
        return false;
    }
    // The mods browser. What is asked for is fetched off the UI thread; browse_revision() changes
    // whenever a list, a page, a picture or the install has. Pictures are paths of kept files,
    // empty until fetched.
    virtual bool browse_offered(std::uint64_t)
    {
        return false;
    }
    virtual void browse_open(std::uint64_t, const std::string & /*name*/, const BrowseQuery &) {}
    // A mod's name to look for, typed on the system keyboard; nullopt when cancelled.
    virtual std::optional<std::string> ask_search(const std::string &, const std::atomic<bool> &)
    {
        return std::nullopt;
    }
    virtual void browse_pick(std::uint64_t /*game*/) {}
    virtual void browse_more() {}
    virtual void browse_retry() {}
    virtual void browse_close() {}
    virtual unsigned browse_revision()
    {
        return 0;
    }
    virtual BrowseList browse_list()
    {
        return {};
    }
    virtual void browse_mod(std::uint64_t) {}
    virtual BrowsePage browse_page()
    {
        return {};
    }
    virtual std::string browse_thumbnail(std::uint64_t /*mod*/, bool * /*waits: it is still to come*/)
    {
        return {};
    }
    virtual std::string browse_shot(int /*index*/)
    {
        return {};
    }
    // Downloads and installs one file of the page shown: the press is the player's consent.
    virtual bool install_mod(std::uint64_t /*file*/)
    {
        return false;
    }
    virtual ModInstall mod_install()
    {
        return {};
    }
    // The same from another of the page's sources (BrowsePage::sources). The player is asked first.
    virtual bool install_mod_source(const std::string & /*url*/)
    {
        return false;
    }
    virtual void choose_mod_file(int /*index, or -1 for none*/) {}
    virtual void pause_mod_install() {}
    virtual void reopen_mod_source() {}
    virtual std::vector<PausedDownload> paused_downloads()
    {
        return {};
    }
    virtual bool delete_paused_download(const std::string &)
    {
        return false;
    }
    virtual void confirm_mod_install(bool) {}
    virtual void cancel_mod_install() {}
    virtual bool remove_mod(std::uint64_t, const std::string &)
    {
        return false;
    }
    // Asks the site, for this game's installed mods, whether there is something newer.
    virtual void check_mod_updates(std::uint64_t) {}
    // Whether the cheats that are on are more code than the game can run: then none of them does.
    virtual bool too_many_cheats(std::uint64_t)
    {
        return false;
    }
    // Where a game's mods go, as the player would write it: "mods/0100.../".
    virtual std::string mods_folder(std::uint64_t)
    {
        return {};
    }
    // Makes that folder; false when it cannot be made.
    virtual bool make_mods_folder(std::uint64_t)
    {
        return false;
    }

    // ---- game versions ----
    // A game's versions, by any of its files. None, or one, and the game starts without a question.
    virtual GameVersions game_versions(const std::string &)
    {
        return {};
    }
    // Replaces a game's versions (new ones have no ID; a version without a name of the player's is
    // named after its update and mods). False when they could not be saved.
    virtual bool set_game_versions(const std::string &, const std::vector<GameVersion> &)
    {
        return false;
    }
    // The version the next start of the game uses (an ID of game_versions).
    virtual bool choose_version(const std::string &, const std::string &)
    {
        return false;
    }
    // A version's name, typed on the system keyboard; nullopt when cancelled.
    virtual std::optional<std::string> ask_version_name(const std::string &, const std::atomic<bool> &)
    {
        return std::nullopt;
    }
    // How a version (as edited, saved or not) goes with its update: each mod and DLC, and what
    // keeps it from starting. The picker, the editor and the start of the game use the same rules.
    virtual VersionCheck check_version(const std::string &, const GameVersion &)
    {
        return {};
    }
    // A mod's Works with (for a mod that names no build of the game); an unset one takes it away.
    virtual bool set_mod_works_with(std::uint64_t, const std::string &, const WorksWith &)
    {
        return false;
    }

    // ---- download sources: games on the network, downloaded to the games folder when wanted ----
    virtual Sources sources()
    {
        return {};
    }
    // Reads every source's game list again.
    virtual void refresh_sources()
    {
    }
    // Puts a game in the download queue, from one of its sources (an index into Game::sources):
    // first (to play it as soon as it is there) or last; a failed one is tried again. False when
    // the source no longer has it.
    virtual bool download(const Game &, int, bool)
    {
        return false;
    }
    // Takes a game (Game::key) out of the queue and deletes what it had downloaded.
    virtual bool cancel_download(const std::string &)
    {
        return false;
    }
    // The queue, in order.
    virtual std::vector<Download> downloads()
    {
        return {};
    }
    // Deletes a game that a source has from the console (Game::sources): its file and all of its
    // updates and DLC in updates/. Its save data and settings stay. Says what was done in message.
    virtual bool delete_game(const Game &, std::string *)
    {
        return false;
    }

    // ---- save sync: a game's save data in step with the profile's save store ----
    // Whether the profile playing syncs the game's save data before it starts and after it ended.
    virtual bool save_sync_wanted(const std::string &)
    {
        return false;
    }
    // Syncs a game's save data (its file in roms/), on a thread of its own; save_sync() tells how
    // it goes. before: the game is about to start (else: it ended, the menu is back).
    virtual void start_save_sync(const std::string &, bool)
    {
    }
    virtual SaveSync save_sync()
    {
        return {};
    }
    // The player's choice in a conflict.
    virtual void choose_save_data(SaveChoice)
    {
    }
    // What the last sync came to was shown: save_sync() is idle again.
    virtual void end_save_sync()
    {
    }
    // The player does not wait for the sync before a game: it stops, changing nothing more.
    virtual void stop_save_sync()
    {
    }
    // A game starts: once the menu is back, its save data is synced after it (start_save_sync,
    // not before), and on later starts until that worked.
    virtual void will_play(const std::string &)
    {
    }

    // ---- Settings > Save sync: profiles linked with a server ----
    virtual SaveSyncSetup save_sync_setup()
    {
        return {};
    }
    // The servers a profile can be paired with, in the order of sources.json.
    virtual std::vector<PairServer> pair_servers()
    {
        return {};
    }
    // Pairs a profile (an index into save_sync_setup().profiles) with a server (into
    // pair_servers()), on a thread of its own; pairing() tells how it goes. False when it cannot
    // start (one runs already).
    virtual bool start_pairing(int, int)
    {
        return false;
    }
    virtual PairingStatus pairing()
    {
        return {};
    }
    // Stops a pairing that waits, or forgets the end of one: pairing() is idle again.
    virtual void cancel_pairing()
    {
    }
    // Takes a profile's server out of save-sync.json: its save data stays on the console and on
    // the server.
    virtual bool unlink_profile(int)
    {
        return false;
    }

    virtual Eden::Multiplayer::Snapshot room_status() { return {}; }
    virtual Eden::Multiplayer::RoomDirectory public_rooms(const std::atomic<bool>&)
    { return {{}, "Public rooms are unavailable."}; }
    virtual Eden::Multiplayer::Connection room_connection() { return {}; }
    virtual bool connect_room(const Eden::Multiplayer::Connection&) { return false; }
    // Joins a room from the public directory. The saved private room stays as it is; only the
    // nickname is shared between the two.
    virtual bool connect_public_room(const Eden::Multiplayer::Connection&) { return false; }
    // Keeps what was typed across restarts: the whole private room form, or only the nickname.
    virtual void remember_room(const Eden::Multiplayer::Connection&, bool /*private_room*/) {}
    virtual void leave_room() {}
    virtual std::optional<std::string> room_text(int, const std::string&, const std::atomic<bool>&)
    { return std::nullopt; }
    // Asks for a game's RNG seed on the system keyboard (digits only), starting from the seed it
    // has (-1: none). The seed typed; -1 when what was typed is not a seed (0 to 4294967295);
    // nothing when the keyboard was cancelled. Throws when the keyboard cannot be opened.
    virtual std::optional<std::int64_t> ask_seed(std::int64_t /*current*/, const std::atomic<bool>& /*stop*/)
    { return std::nullopt; }
    // Settings > NFS shares: the addresses kept (one per line), and the keyboard to change them. The answer, once the
    // keyboard is accepted, is what came of connecting: nothing when it was cancelled.
    struct NfsResult
    {
        bool ok = false;
        std::string message; // how it went, in the player's language
        std::string shares;  // what is kept now
    };
    virtual std::string nfs_shares() { return {}; }
    virtual std::optional<NfsResult> edit_nfs_shares(const std::atomic<bool>& /*stop*/) { return std::nullopt; }
    // A game on a network share is read before it starts (its folders listed, which takes a while the first time):
    // whether this one is, and the reading itself, counting the folders and files it has seen. False when `stop` ended it.
    virtual bool game_needs_prepare(const std::string& /*file*/) { return false; }
    // `expected` is the files it will see, when an earlier reading of the same game knew (else it stays 0).
    virtual bool prepare_game(const std::string& /*file*/, const std::atomic<bool>& /*stop*/,
                              std::atomic<unsigned>& /*folders*/, std::atomic<unsigned>& /*files*/,
                              std::atomic<unsigned>& /*expected*/)
    { return true; }
    virtual bool can_launch_game() { return true; }

    // ---- the PS5's own home screen ----
    virtual HomeTiles home_tiles()
    {
        return {};
    }
    // Every game gets a tile (the ones added later too), or only the games chosen one by one.
    // Turning it off takes away the tiles it made; a game chosen by itself keeps its own. Says
    // what the player should know in message.
    virtual bool set_home_tiles(bool, std::string *)
    {
        return false;
    }
    // Whether a game (its file) is to have a tile: by its own choice, else by the setting above.
    virtual bool home_tile(const std::string &)
    {
        return false;
    }
    // A game's own choice, kept whatever the setting for every game says afterwards.
    virtual bool set_home_tile(const Game &, bool, std::string *)
    {
        return false;
    }

    // ---- images ----
    virtual bool load_image(const std::string &path, gfx::Image *image) = 0;
    // A game's background art as it is now (Game::background): its own or downloaded art, else the
    // blurred copy of `cover`, else empty. Cheap: Home asks for the focused game's every frame, and
    // a download that ends shows without reading the library again.
    virtual std::string background(std::uint64_t title_id, const std::string &cover)
    {
        (void)title_id;
        (void)cover;
        return {};
    }
    // The square downloaded for a game without a picture of its own, as soon as it is here; empty without.
    virtual std::string square(std::uint64_t title_id)
    {
        (void)title_id;
        return {};
    }
    // A game's card art as it is now (Game::card); empty without.
    virtual std::string card(std::uint64_t title_id)
    {
        (void)title_id;
        return {};
    }
    // ---- a game's art (Game settings > Art) ----
    // What is known and shown; cheap enough for every frame the page is open.
    virtual GameArt game_art(std::uint64_t title_id)
    {
        (void)title_id;
        return {};
    }
    // Whether the automatic choice is not sure for the game (GameArt::needs_choice): Home says so
    // quietly for the focused game. Cheap.
    virtual bool art_needs_choice(std::uint64_t title_id)
    {
        (void)title_id;
        return false;
    }
    // What there is to ask about the game's pictures. Cheap, but not for every frame.
    virtual ArtQuestion art_question(std::uint64_t title_id)
    {
        (void)title_id;
        return {};
    }
    virtual bool art_answer(std::uint64_t title_id, int kind, int picture) // one of ArtQuestion::pictures; it stays
    {
        (void)title_id;
        (void)kind;
        (void)picture;
        return false;
    }
    // Done on the art thread (GameArt::busy meanwhile; its message says how it went). `kind`: 0
    // the background, 1 the card.
    virtual bool art_choose_game(std::uint64_t title_id, std::uint64_t game) // one of the choices
    {
        (void)title_id;
        (void)game;
        return false;
    }
    virtual bool art_try_another(std::uint64_t title_id, int kind) // SteamGridDB's next best, pinned
    {
        (void)title_id;
        (void)kind;
        return false;
    }
    virtual bool art_keep(std::uint64_t title_id, int kind) // the one shown, pinned
    {
        (void)title_id;
        (void)kind;
        return false;
    }
    virtual bool art_reset(std::uint64_t title_id) // uploads and pins go: automatic again
    {
        (void)title_id;
        return false;
    }
    // Serves the upload page for a picture of `kind` for the game until it arrives or
    // stop_art_upload; art_upload says how it goes.
    virtual ArtUpload start_art_upload(std::uint64_t title_id, int kind, const std::string &name)
    {
        (void)title_id;
        (void)kind;
        (void)name;
        return {};
    }
    virtual ArtUpload art_upload()
    {
        return {};
    }
    virtual void stop_art_upload() {}
    // The same small server with the SteamGridDB API key's page (a paste field), until a key comes
    // or stop_art_upload; art_upload says how it goes, take_art_key gives the key that came, once.
    virtual ArtUpload start_key_page()
    {
        return {};
    }
    virtual std::optional<std::string> take_art_key()
    {
        return std::nullopt;
    }
    // Opens the page being served in the console's own browser. False when it did not open.
    virtual bool open_page_here()
    {
        return false;
    }
    // Asks for the SteamGridDB API key with the system keyboard (blocking: run it on a thread of its
    // own; Settings > Accessibility). nullopt when cancelled.
    virtual std::optional<std::string> ask_art_key(const std::string &initial, const std::atomic<bool> &stop)
    {
        (void)initial;
        (void)stop;
        return std::nullopt;
    }
};

} // namespace pe::ui
