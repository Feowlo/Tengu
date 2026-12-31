// SPDX-License-Identifier: GPL-3.0-or-later
// What the launcher screens ask of the app, answered from the console: the games folder,
// the settings file, Eden's metadata reader.
#pragma once

#include "core/file_sys/locked_content.h"
#include "character_folder.h"
#include "mod_browser.h"
#include "file_checker.h"
#include "space_saver.h"
#include "pe/ui/services.hpp"
#include "remote/remote.h"
#include "../home_tiles.h"
#include "../game_versions.h"
#include "../joined_games.h"
#include "../content_compat.h"
#include "../play_time.h"
#include "achievement_reading.h"
#include "pack_desk.h"
#include "achievement_sharing.h"
#include "game_reporting.h"
#include "art_upload.h"
#include "../clash_worker.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace Eden::BackgroundArt {
struct ArtState;
}
namespace Eden::ArtIiDb {
class Game;
}

class EdenServices final : public pe::ui::Services {
public:
    // launch_error: why the game chosen last time did not start (empty: nothing to report).
    explicit EdenServices(std::string launch_error, Eden::Multiplayer::RoomClient& rooms);
    std::string figure_file(const std::string& character) override;
    std::string heaps_folder() override { return HeapsFolder(); }
    std::string character_picture(const std::string& character, const std::string& name) override;
    // Downloads from the download sources stop while a game runs (the menu is gone then).
    ~EdenServices() override;

    pe::ui::Home home() override;
    std::string clock() override;
    pe::ui::PlayRecord play_time(std::uint64_t title_id) override;
    pe::ui::Achievements achievements(std::uint64_t title_id) override;
    void achievements_prepare() override;
    bool set_achievement_aside(std::uint64_t title_id, const std::string& save, const std::string& id, bool aside) override;
    std::vector<pe::ui::AchievementSave> achievement_games() override;
    pe::ui::ReportServices* reports() override { return &game_reporting_; }
    pe::ui::PackServices* packs() override { return Eden::AchievementMarket::There() ? &packs_ : nullptr; }
    unsigned achievements_changed() override { return achievement_reading_.Changed(); }
    unsigned controllers() override;
    std::string version() override;

    std::vector<pe::ui::Game> games() override;
    std::string game_path(const std::string& file) override;
    bool game_exists(const std::string& file) override;
    std::string launch_blocked(const std::string& file) override;
    pe::ui::UpdateCheck update_check() override;
    void check_for_update() override;
    bool take_stable_note() override;
    bool take_update(pe::ui::UpdateOffer* offer) override;
    bool start_update() override;
    pe::ui::UpdateStatus update_status() override;
    void cancel_update() override;
    bool apply_update() override;
    void finish_update() override;
    bool docked(std::uint64_t title_id) override;
    bool set_docked(std::uint64_t title_id, bool docked) override;
    pe::ui::GameSettings game_settings(std::uint64_t title_id) override;
    bool set_game_settings(std::uint64_t title_id, const pe::ui::GameSettings& settings) override;

    pe::ui::Preferences preferences() override;
    bool set_preferences(const pe::ui::Preferences& preferences) override;
    const std::vector<std::string>& resolution_labels() override;
    const std::vector<std::string>& resolution_keys() override;
    const std::vector<pe::ui::VideoPreset>& video_presets() override;
    pe::ui::VideoRecommendation video_recommendation(std::uint64_t title_id) override;
    const std::vector<std::string>& filter_labels() override;
    int frame_gen_state() override;
    const std::vector<std::string>& language_labels() override;
    std::string language_region(int language) override;
    std::string setup_details() override;
    Report make_report(const std::vector<std::string>& games, std::string* file) override;

    bool folders(const std::string& directory, std::vector<std::string>* names) override;
    pe::ui::FolderInfo folder_info(const std::string& directory) override;
    std::string files_folder() override;
    std::string saved_files_folder() override;
    std::string default_files_folder() override;
    bool set_files_folder(const std::string& directory) override;
    std::vector<pe::ui::DataFolder> data_folders() override;
    bool choose_data_folder(const std::string& path) override;
    std::vector<pe::ui::DataFolder> game_places() override;
    std::vector<pe::ui::OtherEmulator> other_emulators() override;
    bool can_copy_saves() override;
    std::string files_copy_folder() override;
    bool set_files_copy_folder(const std::string& folder) override;
    std::string save_copy_folder() override;
    bool set_save_copy_folder(const std::string& folder) override;
    bool move_games(const std::string& folder, std::string* message) override;
    int filesystem_access() override;

    std::vector<pe::ui::Profile> profiles() override;
    bool choose_profile(int index) override;
    int add_profile() override;
    bool rename_profile(int index, int step) override;
    std::optional<std::string> ask_profile_name(const std::string& initial, bool character, const std::atomic<bool>& stop) override;
    pe::ui::NameResult name_profile(int index, const std::string& name) override;
    pe::ui::NameResult name_character(int index, const std::string& name) override;
    bool choose_profile_picture(int index, int picture) override;
    pe::ui::ProfileArrival take_profile_arrival() override;
    bool hide_profile(int index, bool hidden) override;
    bool leave_out_profile(int index, int other, bool out) override;
    bool remove_profile(int index) override;

    bool save_transfer_available() override;
    pe::ui::SaveSource save_import_source(std::uint64_t title_id) override;
    bool save_import(std::uint64_t title_id, std::string* message) override;
    bool save_export(std::uint64_t title_id, std::string* message) override;

    std::vector<pe::ui::Mod> mods(std::uint64_t title_id) override;
    std::vector<pe::ui::LooseMod> loose_mods() override;
    bool give_mod(std::uint64_t title_id, const std::string& name, bool give) override;
    bool set_mod_enabled(std::uint64_t title_id, const std::string& name, bool enabled) override;
    void check_clashes(std::uint64_t title_id, const std::vector<pe::ui::Mod>& shown, bool mods_on) override;
    pe::ui::ClashState clashes(std::uint64_t title_id) override;
    unsigned clash_revision() override;
    bool set_cheat_enabled(std::uint64_t title_id, const std::string& mod, const std::string& cheat,
                           bool enabled) override;
    bool mods_enabled(std::uint64_t title_id) override;
    bool set_mods_enabled(std::uint64_t title_id, bool enabled) override;
    std::string cheats_file(std::uint64_t title_id) override;
    bool too_many_cheats(std::uint64_t title_id) override;
    bool show_sensitive_mods() override;
    bool set_show_sensitive_mods(bool on) override;
    pe::ui::GameSpace game_space(const std::string& file) override;
    pe::ui::ModsSpace mods_space(std::uint64_t title_id) override;
    pe::ui::SpaceJob space_job() override;
    bool shrink_games(const std::vector<std::string>& files, const std::string& shown) override;
    bool pack_mods(std::uint64_t title_id, const std::vector<std::string>& names, bool unpack, const std::string& shown) override;
    pe::ui::LongJob long_job() override;
    bool long_job_running() override { return jobs_ && jobs_->Running(); }
    void start_long_job() override { if (jobs_) jobs_->Start(); }
    void cancel_long_job() override { if (jobs_) jobs_->Cancel(); }
    void close_long_job() override { if (jobs_) jobs_->Close(); }
    void continue_long_job() override { if (jobs_) (void)jobs_->Continue(); }
    void forget_long_job() override { if (jobs_) jobs_->Forget(); }
    bool join_game(const std::string& file, const std::string& name, std::uint64_t title_id) override;
    std::vector<pe::ui::MovePlace> move_places(const std::string& file) override;
    std::vector<pe::ui::MoveItem> move_items(const std::string& file, int place) override;
    bool move_game(const std::string& file, const std::string& shown, int place, const std::vector<pe::ui::MoveItem>& items) override;
    bool take_out_update(const std::string& file, const std::string& shown, std::uint32_t version) override;
    std::string joined_game() override;
    pe::ui::OldFiles old_files(const std::string& file) override;
    bool delete_old_files(const std::string& file, bool the_one, std::string* message) override;
    pe::ui::UpdateUses update_uses(const std::string& file, std::uint32_t version) override;
    void stop_space_job() override;
    bool measure_game(const std::string& file, const std::string& name, std::uint64_t title_id) override;
    bool compress_new_mods() override;
    bool set_compress_new_mods(bool on) override;
    unsigned file_check_revision() override; // eden_file_check.cpp, as the next six
    pe::ui::FileCheck file_check() override;
    void check_files() override;
    bool set_check_files(bool automatic) override;
    void fix_files(const std::vector<std::string>& keys) override;
    void told_files(const std::vector<std::string>& keys, bool never) override;
    bool browse_offered(std::uint64_t title_id) override;
    void browse_open(std::uint64_t title_id, const std::string& name, const pe::ui::BrowseQuery& query) override;
    std::optional<std::string> ask_search(const std::string& initial, const std::atomic<bool>& stop) override;
    void browse_pick(std::uint64_t game) override;
    void browse_more() override;
    void browse_retry() override;
    void browse_close() override;
    unsigned browse_revision() override;
    pe::ui::BrowseList browse_list() override;
    void browse_mod(std::uint64_t mod) override;
    pe::ui::BrowsePage browse_page() override;
    std::string browse_thumbnail(std::uint64_t mod, bool* waits) override;
    std::string browse_shot(int index) override;
    bool install_mod(std::uint64_t file) override;
    pe::ui::ModInstall mod_install() override;
    bool install_mod_source(const std::string& url) override;
    void choose_mod_file(int index) override;
    void pause_mod_install() override;
    void reopen_mod_source() override;
    std::vector<pe::ui::PausedDownload> paused_downloads() override;
    bool delete_paused_download(const std::string& id) override;
    void confirm_mod_install(bool go) override;
    void cancel_mod_install() override;
    bool remove_mod(std::uint64_t title_id, const std::string& name) override;
    void check_mod_updates(std::uint64_t title_id) override;
    std::string mods_folder(std::uint64_t title_id) override;
    bool make_mods_folder(std::uint64_t title_id) override;

    pe::ui::GameVersions game_versions(const std::string& file) override;
    bool set_game_versions(const std::string& file, const std::vector<pe::ui::GameVersion>& list) override;
    bool choose_version(const std::string& file, const std::string& id) override;
    std::optional<std::string> ask_version_name(const std::string& initial, const std::atomic<bool>& stop) override;
    pe::ui::VersionCheck check_version(const std::string& file, const pe::ui::GameVersion& version) override;
    bool set_mod_works_with(std::uint64_t title_id, const std::string& name, const pe::ui::WorksWith& works) override;

    pe::ui::Sources sources() override;
    void refresh_sources() override;
    bool download(const pe::ui::Game& game, int source, bool first) override;
    bool cancel_download(const std::string& file) override;
    std::vector<pe::ui::Download> downloads() override;
    bool delete_game(const pe::ui::Game& game, std::string* message) override;

    bool save_sync_wanted(const std::string& file) override;
    void start_save_sync(const std::string& file, bool before) override;
    pe::ui::SaveSync save_sync() override;
    void choose_save_data(pe::ui::SaveChoice choice) override;
    void end_save_sync() override;
    void stop_save_sync() override;
    void will_play(const std::string& file) override;

    pe::ui::SaveSyncSetup save_sync_setup() override;
    std::vector<pe::ui::PairServer> pair_servers() override;
    bool start_pairing(int profile, int server) override;
    pe::ui::PairingStatus pairing() override;
    void cancel_pairing() override;
    bool unlink_profile(int profile) override;

    bool load_image(const std::string& path, pe::gfx::Image* image) override;
    std::string background(std::uint64_t title_id, const std::string& cover) override;
    std::string card(std::uint64_t title_id) override;
    std::string square(std::uint64_t title_id) override;
    std::optional<std::string> ask_art_key(const std::string& initial, const std::atomic<bool>& stop) override;
    pe::ui::GameArt game_art(std::uint64_t title_id) override;
    bool art_needs_choice(std::uint64_t title_id) override;
    pe::ui::ArtQuestion art_question(std::uint64_t title_id) override;
    bool art_answer(std::uint64_t title_id, int kind, int picture) override;
    bool art_choose_game(std::uint64_t title_id, std::uint64_t game) override;
    bool art_try_another(std::uint64_t title_id, int kind) override;
    bool art_keep(std::uint64_t title_id, int kind) override;
    bool art_reset(std::uint64_t title_id) override;
    pe::ui::ArtUpload start_art_upload(std::uint64_t title_id, int kind, const std::string& name) override;
    pe::ui::ArtUpload art_upload() override;
    void stop_art_upload() override;
    pe::ui::ArtUpload start_key_page() override;
    std::optional<std::string> take_art_key() override;
    bool open_page_here() override;

    Eden::Multiplayer::Snapshot room_status() override;
    Eden::Multiplayer::RoomDirectory public_rooms(const std::atomic<bool>& stop) override;
    Eden::Multiplayer::Connection room_connection() override;
    bool connect_room(const Eden::Multiplayer::Connection&) override;
    bool connect_public_room(const Eden::Multiplayer::Connection&) override;
    void remember_room(const Eden::Multiplayer::Connection&, bool private_room) override;
    void leave_room() override;
    std::optional<std::string> room_text(int, const std::string&, const std::atomic<bool>&) override;
    std::optional<std::int64_t> ask_seed(std::int64_t, const std::atomic<bool>&) override;
    std::string nfs_shares() override;
    std::optional<NfsResult> edit_nfs_shares(const std::atomic<bool>&) override;
    bool game_needs_prepare(const std::string&) override;
    bool prepare_game(const std::string&, const std::atomic<bool>&, std::atomic<unsigned>&, std::atomic<unsigned>&,
                      std::atomic<unsigned>&) override;
    bool can_launch_game() override;
    pe::ui::HomeTiles home_tiles() override;
    bool set_home_tiles(bool all, std::string* message) override;
    bool home_tile(const std::string& file) override;
    bool set_home_tile(const pe::ui::Game& game, bool on, std::string* message) override;
private:
    Eden::Multiplayer::RoomClient& rooms_;
    // The play time of the profile that plays, as last read (play_time.h); read again with home().
    std::vector<Eden::PlayTime::Entry> play_times_;
    bool play_times_read_ = false;
    std::string achievement_user_; // achievements_prepare(); read by achievements() on any thread
    int user_ = -1; // the PS5 user who started the app (negative: unknown)
    pe::ui::ProfileArrival arrival_;
    std::string launch_error_;
    std::string setup_; // what is missing from keys and firmware; empty when ready
    std::mutex bridge_; // Eden's metadata reader keeps state between calls: one caller at a time
    // What each game holds, for its versions (game_versions.h): read with the library (games()),
    // kept by title ID, with bridge_ held.
    struct TitleContents {
        std::string primary;                               // the library's file of the game
        std::string name;
        std::string cover;
        std::vector<std::string> files;                    // every file of it, the library's first
        std::vector<Eden::GameVersions::Installed> updates; // newest first
        std::vector<pe::ui::VersionDlc> dlc;
        // Updates and DLC that cannot be opened (locked_content.h), and their files' names.
        std::vector<FileSys::LockedContent> locked;
        std::vector<std::string> locked_files;
        // For the rules of content_compat.h: each update's and the game's own code build IDs, and
        // the version each DLC needs.
        std::vector<Eden::Compat::Build> builds;
        std::vector<Eden::Compat::Dlc> dlc_needs;
    };
    std::map<std::uint64_t, TitleContents> contents_;
    // contents_ and file_titles_ are replaced at the end of a Library read and looked up under this
    // lock, not bridge_: the version picker opens at once while the Library is read again in the
    // background (that read holds bridge_ for seconds).
    std::mutex state_lock_;
    // A game's versions are read, changed and written one caller at a time (the Library's read
    // and the launcher's dialogs).
    std::recursive_mutex versions_lock_;
    // The game a file is and what it holds: as the Library read it (without bridge_), else read now
    // (with bridge_). False when the file is no game.
    bool Lookup(const std::string& file, std::uint64_t& title_id, TitleContents& contents);
    // Moving to a drive and back (eden_move.cpp).
    std::vector<std::string> UpdateFiles(std::uint64_t title_id); // the files in the updates folders that hold something for it
    std::vector<Eden::Mods::Mod> ModsNow(std::uint64_t title_id);
    std::optional<Eden::LongJob::Task> MoveJob(const std::string& target);
    Eden::LongJob::Outcome DoMove(const std::string& target, Eden::LongJob::Control& control);
    void RenamedMod(const std::string& path, const std::string& mods, const std::string& was, const std::string& now);
    // Mods that name no game (mods.h): those whose build IDs are one installed game's are given
    // to it, kept in the settings (mod_games) for the game's start; with bridge_ held.
    void MatchModGames();
    // The builds and DLC of each game read (contents_), for the Mods screen's compatibility notes
    // (content_compat.h) without waiting for bridge_ while the Library is being read.
    struct CompatFacts {
        std::vector<Eden::Compat::Build> builds;
        std::vector<Eden::Compat::Dlc> dlc;
        std::uint32_t newest = 0; // the newest installed update; 0: none
    };
    std::mutex compat_lock_;
    std::map<std::uint64_t, CompatFacts> compat_;
    void KeepCompatFacts(std::uint64_t title_id, const TitleContents& contents);
    std::map<std::string, std::uint64_t> file_titles_;
    // The game a file is, and what it holds: as the library read it, else read now (one file and
    // the updates folder). With bridge_ held.
    std::uint64_t TitleOf(const std::string& file);
    TitleContents ContentsOf(std::uint64_t title_id, const std::string& file);
    // The versions as they are now (automatic ones follow the updates); with bridge_ held.
    std::string WholeFile(std::uint64_t title_id, const std::vector<std::size_t>& members, const std::vector<pe::ui::Game>& games,
                          const std::map<std::uint64_t, TitleContents>& contents);
    static void OneFileSetup(Eden::SpaceSaver::Setup& setup); // eden_one_file.cpp, as the next two
    std::vector<Eden::JoinedGames::File> OldFiles(const std::string& file, bool* started);
    Eden::GameVersions::Title CurrentVersions(std::uint64_t title_id, const TitleContents& contents);
    // What the rules of content_compat.h look at for a game: its builds and DLC (contents) and its
    // mods now, with the Works with the player set.
    Eden::Compat::Facts FactsOf(std::uint64_t title_id, const TitleContents& contents);
    // The tiles of single versions on the PS5 home screen, for the games read (with bridge_ held).
    std::vector<Eden::HomeTiles::Game> VersionTiles();
    // The download sources' games as titles (Remote::Titles), read again when their lists changed:
    // the menu asks for its downloads four times a second.
    std::vector<Eden::Remote::Title> Titles();
    // The key of the title a source's game is in, without copying the titles.
    std::string TitleKeyOf(const std::string& source, const std::string& id);
    void RefreshTitles(); // with titles_lock_ held
    std::mutex titles_lock_;
    std::vector<Eden::Remote::Title> titles_;
    std::uint64_t titles_generation_ = 0;

    // The save sync (remote/save_sync.h): one at a time, on a thread of its own. Before a game
    // starts it syncs that game; after one ended, every game still waiting for that (pending.json).
    struct SyncJob {
        std::string profile; // its ID
        std::string file;    // the game's file in roms/
    };
    void StartSync(std::vector<SyncJob> jobs, bool before);
    std::thread sync_thread_;
    std::mutex sync_lock_;
    std::condition_variable sync_changed_;
    pe::ui::SaveSync sync_;
    std::optional<pe::ui::SaveChoice> sync_choice_;
    std::atomic<bool> sync_stop_{false};

    // A pairing (Settings > Save sync), on a thread of its own: it asks the server for a code and
    // then whether it was approved, until it was, or the code expired, or it is cancelled.
    std::thread pair_thread_;
    std::mutex pair_lock_;
    pe::ui::PairingStatus pair_;
    std::chrono::steady_clock::time_point pair_until_;
    std::atomic<bool> pair_stop_{false};

    // The PS5 home screen's pictures of the app itself (home_art.h), made on a thread of its own.
    std::string HomePictureNow(bool chosen);
    void HomeArt(const std::string& picture, const std::string& look);
    void StartSpace();
    void HomeArtSync();
    std::mutex home_art_lock_;
    std::optional<pthread_t> home_art_thread_;
    std::pair<std::string, std::string> home_art_wanted_; // the app background and the look to show there
    bool home_art_running_ = false;
    std::atomic<bool> home_art_stop_{false};
    bool home_art_no_helper_ = false; // no loader took the helper: not tried again (that thread's)

    // The games on the PS5 home screen (home_tiles.h). The list is kept here and in home-tiles.txt;
    // the tiles' folders are made and removed on a thread of its own, started when the library was
    // read and when a choice changed, so the menu never waits for it.
    static Eden::HomeTiles::Paths TilePaths();
    void LoadHomeTiles();
    // The library was read: the tiles follow it. `blank`: its titles without a square picture (tile_art.h).
    void FollowLibrary(const std::vector<pe::ui::Game>& games, bool complete, std::set<std::uint64_t> blank);
    void FollowArt();                         // the kept art may have changed
    std::set<std::uint64_t> MissingSquares(); // the titles whose tile needs a square downloaded
    void StartHomeSync();
    void HomeSync();
    bool TileBackground(const std::string& picture, const std::string& dds);
    std::mutex home_lock_;
    Eden::HomeTiles::Registry home_registry_;
    std::vector<Eden::HomeTiles::Game> home_games_; // the library as last read
    bool home_complete_ = false;                    // and whether that reading saw all of it
    std::set<std::uint64_t> home_blank_;            // its titles without a square picture
    bool home_available_ = false;
    bool home_running_ = false; // the thread is at work
    std::atomic<bool> home_again_{false}; // and has to go round once more: something changed meanwhile
    int home_loader_ = 0;       // pe::ui::HomeTiles::loader
    // A thread with a stack of its own size (the console's default is small; update_notice.cpp).
    // Detached; home_done_ tells the destructor (and anyone waiting) that a run has ended.
    std::condition_variable home_done_;
    std::atomic<bool> home_stop_{false};

    // Each game's background art for Home (background_art.h), found, downloaded and made on a
    // thread of its own after the library was read and when its settings changed. Like the
    // tiles' thread: detached, one run at a time, a change meanwhile makes it go round again.
    struct ArtGame {
        std::uint64_t title_id = 0;
        std::string name;
        std::string cover;
        bool square = false; // its tile needs a square downloaded
    };
    void StartArt();
    void ArtRun();
    // What is ready, by title ID (its card, its background) and by cover (its blurred copy):
    // card() and background() read these alone.
    std::string ReadyBackground(std::uint64_t title_id, const std::string& cover); // with art_lock_ held
    // The mods browser (mod_browser.h), made at its first use. browse_title_: the game it is on.
    Eden::ModBrowser& Browser();
    // The switch, read once (-1: not yet): pages ask every frame.
    int show_sensitive_ = -1;
    int compress_new_ = -1;
    std::unique_ptr<Eden::LongJob::Runner> jobs_; // the same; what adds jobs to it comes after it
    std::unique_ptr<Eden::SpaceSaver> space_; // made with the object; none without filesystem access
    void StartFileCheck(std::function<Eden::Mods::Index()> all_mods);
    std::vector<std::string> CheckedFiles(std::uint64_t title_id);
    std::unique_ptr<Eden::FileChecker> checker_; // the same; it asks both of them, and goes before them
    bool held_check_ = false; // only when the player asks: the menu crashed the last time
    std::unique_ptr<Eden::ModBrowser> browser_;
    Eden::Clashes::Worker clashes_; // (its thread stops with the object, before a game starts)
    std::uint64_t browse_title_ = 0;
    // The build IDs of the version of the game that launches; empty: not known.
    std::vector<std::string> ChosenBuildIds(std::uint64_t title_id);
    std::mutex art_lock_;
    std::vector<ArtGame> art_games_;     // the library's games on the console: their art is fetched
    std::set<std::uint64_t> art_titles_; // every title in the library: what is kept follows it
    bool art_complete_ = false;          // the library was read whole (else nothing is removed)
    std::map<std::uint64_t, std::string> art_ready_;
    std::map<std::uint64_t, std::string> art_cards_;
    std::map<std::uint64_t, std::string> art_squares_; // downloaded for games with no picture of their own
    std::map<std::string, std::string> art_blur_;
    bool art_running_ = false;
    bool art_again_ = false;
    std::condition_variable art_done_;
    std::atomic<bool> art_stop_{false};
    // Game settings > Art: what was decided per game (<title ID>-art.json, background_art.h),
    // read once and kept here; the player's requests, served on the art thread one at a time per
    // game; what each came to; the upload page.
    struct ArtRequest {
        enum class What : std::uint8_t { game, another, keep, reset, picture };
        What what = What::keep;
        std::uint64_t title_id = 0;
        int kind = 0;
        std::uint64_t game = 0; // or the picture's place in ArtPick::tied
    };
    struct ArtNote {
        std::string text;
        bool warning = false;
        unsigned serial = 0;
    };
    void SettleArt(const ArtGame& game, std::time_t now);
    std::mutex art_settle_lock_; // SettleArt: from the art thread and the upload's
    std::shared_ptr<const Eden::BackgroundArt::ArtState> ArtStateOf(std::uint64_t title_id);
    void KeepArtState(std::uint64_t title_id, const Eden::BackgroundArt::ArtState& state);
    void LookAtKept(std::uint64_t title_id); // art_lock_ held
    void AddKnownGames(pe::ui::Home& home); // home_row_note.h
    void NoteGames(const std::vector<pe::ui::Game>& games);
    int FetchArt(const ArtGame& game, const std::string& key, std::time_t now, bool again);
    int FetchKinds(const ArtGame& game, const std::string& key, Eden::BackgroundArt::ArtState& state, std::time_t now, bool again,
                   const std::array<bool, Eden::BackgroundArt::kKinds>& wanted_kinds, Eden::ArtIiDb::Game* iidb);
    std::pair<std::string, bool> ServeArt(const ArtRequest& request, const ArtGame& game, const std::string& key,
                                          std::time_t now);
    bool QueueArt(const ArtRequest& request);
    std::map<std::uint64_t, std::shared_ptr<const Eden::BackgroundArt::ArtState>> art_states_;
    std::deque<ArtRequest> art_requests_;
    std::set<std::uint64_t> art_busy_;
    std::map<std::uint64_t, ArtNote> art_notes_;
    unsigned art_serial_ = 0;
    std::set<std::uint64_t> art_looked_; // LookAtKept: these games were
    Eden::PictureUpload art_upload_;
    std::uint64_t art_upload_title_ = 0;
    std::optional<std::string> art_key_sent_; // from the key's page, until take_art_key (art_lock_)
    Eden::AchievementReading achievement_reading_; // and its
    Eden::PackDesk packs_{[this] { achievement_reading_.Again(); }};
    Eden::GameReporting game_reporting_;           // (its thread ends with this object too)
    Eden::AchievementSharing achievement_sharing_; // its thread ends with this object, before a game starts
};
