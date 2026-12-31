// SPDX-License-Identifier: GPL-3.0-or-later
// EdenServices: the games on the PS5's own home screen (home_tiles.h) and their pictures (tile_art.h).
#include "../home_row_note.h"
#include "../tile_art.h"
#include "behind_home.h"
#include "eden_services.h"
#include "pe/core/strings.hpp"
#include "pe/gfx/image.hpp"
#include "png_writer.h"

#include "diagnostics.h"
#include "joined_games.h"
#include "storage_paths.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <exception>
#include <mutex>
#include <set>
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include <string>
#include <utility>
#include <vector>

namespace Art = Eden::BackgroundArt;
using pe::tr;

// Where the PS5 home screen's tiles are kept and made (home_tiles.h). /data/homebrew is the
// folder ShadowMountPlus always scans, wherever the app itself is installed.
Eden::HomeTiles::Paths EdenServices::TilePaths() {
    return {Eden::ConfigFile("home-tiles.txt"), "/data/homebrew", Eden::AppFile("forwarder"),
            Eden::AppFile("sce_module/libc.prx"), Eden::AppFile("sce_sys/icon0.png"), "/user/app", 9021,
            Eden::ConfigFile("home-tiles-unregister.txt"), 10101, Eden::ConfigFile("home-tiles-taken-off.txt")};
}

namespace {
// A game's cover (the launcher's TGA, at most 512 a side, not always square) as a tile's icon: a
// 512x512 PNG, the cover scaled to fill the square and cut at its middle.
bool WriteTileIcon(const std::string& cover, const std::string& png) {
    Eden::HomeTiles::Trace("icon: reading the cover");
    pe::gfx::Image image;
    if (!pe::gfx::load_tga(cover, &image) || image.empty() ||
        image.rgba.size() < static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4)
        return false;
    constexpr int kSide = 512;
    const float scale = std::max(static_cast<float>(kSide) / static_cast<float>(image.width),
                                 static_cast<float>(kSide) / static_cast<float>(image.height));
    const float left = (static_cast<float>(image.width) - static_cast<float>(kSide) / scale) * 0.5f;
    const float top = (static_cast<float>(image.height) - static_cast<float>(kSide) / scale) * 0.5f;
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(kSide) * kSide * 3);
    const auto texel = [&](int x, int y) {
        x = std::clamp(x, 0, image.width - 1);
        y = std::clamp(y, 0, image.height - 1);
        return image.rgba.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) + static_cast<std::size_t>(x)) * 4;
    };
    for (int y = 0; y < kSide; ++y) {
        const float sy = top + (static_cast<float>(y) + 0.5f) / scale - 0.5f;
        const int y0 = static_cast<int>(std::floor(sy));
        const float fy = sy - static_cast<float>(y0);
        for (int x = 0; x < kSide; ++x) {
            const float sx = left + (static_cast<float>(x) + 0.5f) / scale - 0.5f;
            const int x0 = static_cast<int>(std::floor(sx));
            const float fx = sx - static_cast<float>(x0);
            const std::uint8_t* corners[4] = {texel(x0, y0), texel(x0 + 1, y0), texel(x0, y0 + 1), texel(x0 + 1, y0 + 1)};
            const float weights[4] = {(1.0f - fx) * (1.0f - fy), fx * (1.0f - fy), (1.0f - fx) * fy, fx * fy};
            // Over black: the home screen's icon has no see-through parts.
            float sum[3] = {0.0f, 0.0f, 0.0f};
            for (int corner = 0; corner < 4; ++corner)
                for (int channel = 0; channel < 3; ++channel)
                    sum[channel] += weights[corner] * static_cast<float>(corners[corner][channel]) *
                                    (static_cast<float>(corners[corner][3]) / 255.0f);
            std::uint8_t* out = rgb.data() + (static_cast<std::size_t>(y) * kSide + static_cast<std::size_t>(x)) * 3;
            for (int channel = 0; channel < 3; ++channel)
                out[channel] = static_cast<std::uint8_t>(std::clamp(sum[channel] + 0.5f, 0.0f, 255.0f));
        }
    }
    Eden::HomeTiles::Trace("icon: " + std::to_string(image.width) + "x" + std::to_string(image.height) + " scaled, packing the PNG");
    std::size_t length = 0;
    void* encoded = tdefl_write_image_to_png_file_in_memory_ex(rgb.data(), kSide, kSide, 3, &length, 6, 0);
    if (!encoded) return false;
    bool written = false;
    if (std::FILE* file = std::fopen(png.c_str(), "wb")) {
        written = std::fwrite(encoded, 1, length, file) == length;
        written = std::fclose(file) == 0 && written;
    }
    mz_free(encoded);
    if (!written) (void)std::remove(png.c_str());
    return written;
}
} // namespace

// The list of the tiles. The tiles themselves are looked at when the library has been read (FollowLibrary).
void EdenServices::LoadHomeTiles() {
    if (!Eden::FilesystemAccess()) return;
    const Eden::HomeTiles::Paths paths = TilePaths();
    // Every step of a run goes to the log, written out at once: a run that ends the app is
    // found by its last line.
    Eden::HomeTiles::Tracer() = [](const std::string& text) {
        Eden::Report("home tiles", text.c_str());
        std::fflush(stderr);
    };
    home_available_ = Eden::HomeTiles::Available(paths);
    home_registry_ = Eden::HomeTiles::Load(paths.registry);
    Eden::HomeTiles::Trace(std::string{"list read: "} + std::to_string(home_registry_.entries.size()) + " games, every game " +
                           (home_registry_.all ? "on" : "off") + (home_available_ ? "" : "; no forwarder in " + paths.forwarder));
}

void EdenServices::FollowLibrary(const std::vector<pe::ui::Game>& games, bool complete, std::set<std::uint64_t> blank) {
    if (!home_available_) return;
    // Not a game on a network share: a tile starts its game before the shares are connected.
    std::vector<Eden::HomeTiles::Game> local;
    for (const pe::ui::Game& game : games) {
        if (game.remote) continue;
        std::string rom = game_path(game.file);
        if (rom.rfind("/nfs/", 0) != 0) local.push_back({Eden::JoinedGames::Mine().TileKey(game.file), game.name, std::move(rom), game.cover, game.title_id});
    }
    // A tile of a single version, for the versions that asked for one (game_versions.h).
    for (Eden::HomeTiles::Game& tile : VersionTiles()) local.push_back(std::move(tile));
    {
        const std::lock_guard home(home_lock_);
        home_games_ = std::move(local);
        home_blank_ = std::move(blank);
        // A games folder that could not be read takes no tile away.
        home_complete_ = complete;
    }
    FollowArt();
}

void EdenServices::FollowArt() {
    {
        const std::lock_guard lock(home_lock_);
        if (!home_registry_.all && home_registry_.entries.empty()) return;
    }
    StartHomeSync();
}

std::set<std::uint64_t> EdenServices::MissingSquares() {
    const std::lock_guard lock(home_lock_);
    return home_available_ ? Eden::TileArt::SquaresMissing(home_games_, home_blank_) : std::set<std::uint64_t>{};
}

// Home's row at once, from the library as it was last read (home_row_note.h): a game whose file is there still.
void EdenServices::AddKnownGames(pe::ui::Home& home) {
    for (Eden::HomeRowNote::Game& game : Eden::HomeRowNote::Load(Eden::ConfigFile("home-row.txt"))) {
        const auto same = std::find_if(home.recents.begin(), home.recents.end(), [&](const pe::ui::Recent& one) { return one.file == game.file; });
        if (same != home.recents.end()) same->title_id = game.title_id;
        else if (struct stat info{}; stat(game_path(game.file).c_str(), &info) == 0)
            home.recents.push_back({game.file, std::move(game.name), std::move(game.cover), game.title_id});
    }
}

void EdenServices::NoteGames(const std::vector<pe::ui::Game>& games) {
    std::vector<Eden::HomeRowNote::Game> note;
    for (const pe::ui::Game& game : games)
        if (!game.remote) note.push_back({game.title_id, game.file, game.name, game.cover});
    if (!Eden::HomeRowNote::Save(Eden::ConfigFile("home-row.txt"), note)) Eden::Report("library", "The games for Home's row could not be noted");
}

// Before the art thread has come to a game (the launcher has only just opened): what is kept for it, looked for once.
void EdenServices::LookAtKept(std::uint64_t title_id) {
    if (title_id == 0 || !art_looked_.insert(title_id).second) return;
    const std::string covers = Eden::CoversDir();
    const auto first = [&](std::map<std::uint64_t, std::string>& shown, const std::string& own, const std::string& kept) {
        if (shown.contains(title_id)) return;
        if (Art::Exists(own)) shown[title_id] = own;
        else if (!kept.empty()) shown[title_id] = kept;
    };
    first(art_cards_, Art::UserCardPath(covers, title_id), Art::KeptCard(covers, title_id));
    first(art_ready_, Art::UserArtPath(covers, title_id), Art::KeptArt(covers, title_id));
    first(art_squares_, {}, Art::KeptSquare(covers, title_id));
}

std::string EdenServices::square(std::uint64_t title_id) {
    const std::lock_guard lock(art_lock_);
    LookAtKept(title_id);
    const auto found = art_squares_.find(title_id);
    return found != art_squares_.end() ? found->second : std::string{};
}

std::string EdenServices::card(std::uint64_t title_id) {
    const std::lock_guard lock(art_lock_);
    LookAtKept(title_id);
    const auto found = art_cards_.find(title_id);
    return found != art_cards_.end() ? found->second : std::string{};
}

// A tile's wide picture, below everything else the console runs. The launcher closing (a game starts) ends it.
bool EdenServices::TileBackground(const std::string& picture, const std::string& dds) {
    if (home_stop_) return false;
    if (!Eden::TileArt::Room(dds.substr(0, dds.rfind('/')))) {
        Eden::HomeTiles::Trace("no background: the disk is nearly full");
        return false;
    }
    pe::gfx::Image image;
    if (!pe::gfx::load_tga(picture, &image)) return false;
    image = Eden::BehindHome::Sharp(std::move(image));
    int policy = 0;
    sched_param before{};
    const bool lowered = pthread_getschedparam(pthread_self(), &policy, &before) == 0;
#if defined(PS5_NATIVE)
    if (lowered) {
        sched_param low = before;
        low.sched_priority = 767;
        pthread_setschedparam(pthread_self(), policy, &low);
    }
#endif
    const auto began = std::chrono::steady_clock::now();
    const bool written = Eden::TileArt::WriteBackground({image.width, image.height, std::move(image.rgba)}, dds, [&] {
        sched_yield();
        return !home_stop_.load();
    });
    if (lowered) pthread_setschedparam(pthread_self(), policy, &before);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    Eden::HomeTiles::Trace("background: " + std::to_string(took) + " ms" + (written ? "" : ", not written"));
    return written;
}

// ---- the PS5 home screen's tiles (home_tiles.h) ----

pe::ui::HomeTiles EdenServices::home_tiles() {
    const std::lock_guard lock(home_lock_);
    pe::ui::HomeTiles result;
    result.available = home_available_;
    result.all = home_registry_.all;
    result.tiles = home_registry_.Tiles();
    result.loader = home_loader_;
    result.waiting = static_cast<int>(std::count_if(home_registry_.entries.begin(), home_registry_.entries.end(),
                                                    [](const Eden::HomeTiles::Entry& entry) { return entry.unregister; }));
    return result;
}

bool EdenServices::home_tile(const std::string& name) {
    const std::string file = Eden::JoinedGames::Mine().TileKey(name);
    const std::lock_guard lock(home_lock_);
    return home_available_ && home_registry_.Wanted(file) &&
           std::any_of(home_games_.begin(), home_games_.end(),
                       [&](const Eden::HomeTiles::Game& game) { return game.file == file; });
}

bool EdenServices::set_home_tiles(bool all, std::string* message) {
    const auto say = [&](const char* text) { if (message) *message = text; };
    if (!home_available_) {
        say(tr("Not available: " EDEN_APP_NAME " cannot reach its files."));
        return false;
    }
    {
        const std::lock_guard lock(home_lock_);
        const bool before = home_registry_.all;
        home_registry_.all = all;
        if (!Eden::HomeTiles::Save(TilePaths().registry, home_registry_)) {
            home_registry_.all = before;
            say(tr("Could not save. Please try again."));
            return false;
        }
    }
    StartHomeSync();
    if (all && !MissingSquares().empty()) StartArt();
    // A new tile is on the home screen within a minute (ShadowMountPlus scans for it). One that was
    // removed stays there while EglantinePS5 is open: ShadowMountPlus takes none off until then.
    say(all ? tr("On. The games will appear on the PS5 home screen shortly.")
            : tr("Off. Close " EDEN_APP_NAME " to remove the games from the PS5 home screen."));
    return true;
}

bool EdenServices::set_home_tile(const pe::ui::Game& game, bool on, std::string* message) {
    const auto say = [&](const char* text) { if (message) *message = text; };
    if (!home_available_ || game.remote || !Eden::HomeTiles::Listable(game.file) ||
        game.file.find('\t') != std::string::npos) {
        say(tr("Not available: " EDEN_APP_NAME " cannot reach its files."));
        return false;
    }
    if (on && game_path(game.file).rfind("/nfs/", 0) == 0) {
        say(tr("A game on a network share cannot start from the PS5 home screen."));
        return false;
    }
    {
        const std::lock_guard lock(home_lock_);
        using Eden::HomeTiles::Choice;
        Eden::HomeTiles::Entry* entry = home_registry_.Find(Eden::JoinedGames::Mine().TileKey(game.file));
        const bool made = entry == nullptr;
        if (made) {
            home_registry_.entries.push_back({Eden::JoinedGames::Mine().TileKey(game.file), {}, Choice::follow, {}, {}, {}, false});
            entry = &home_registry_.entries.back();
        }
        const Choice before = entry->choice;
        entry->choice = on ? Choice::add : Choice::never;
        if (!Eden::HomeTiles::Save(TilePaths().registry, home_registry_)) {
            if (made) home_registry_.entries.pop_back();
            else entry->choice = before;
            say(tr("Could not save. Please try again."));
            return false;
        }
    }
    StartHomeSync();
    if (on && !MissingSquares().empty()) StartArt();
    say(on ? tr("Added. The game will appear on the PS5 home screen shortly.")
           : tr("Removed. Close " EDEN_APP_NAME " to remove the game from the PS5 home screen."));
    return true;
}

void EdenServices::StartHomeSync() {
    {
        const std::lock_guard lock(home_lock_);
        if (!home_available_ || home_stop_) return;
        if (home_running_) {
            home_again_ = true;
            return;
        }
        home_running_ = true;
    }
    // 4 MiB of stack: a default thread of the console has too little for the files read, the
    // icon drawn and the sockets of a run. Detached: the thread and its stack are given back as
    // soon as the run ends (the destructor waits on home_done_ instead of a join).
    pthread_attr_t attributes;
    pthread_t thread{};
    bool made = pthread_attr_init(&attributes) == 0;
    if (made) {
        made = pthread_attr_setstacksize(&attributes, 4u << 20) == 0 &&
               pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED) == 0 &&
               pthread_create(&thread, &attributes, [](void* self) -> void* {
                   static_cast<EdenServices*>(self)->HomeSync();
                   return nullptr;
               }, this) == 0;
        pthread_attr_destroy(&attributes);
    }
    if (!made) {
        Eden::Report("home tiles", "The thread could not start");
        const std::lock_guard lock(home_lock_);
        home_running_ = false;
        home_done_.notify_all();
    }
}

void EdenServices::HomeSync() try {
    namespace Tiles = Eden::HomeTiles;
    Tiles::Paths paths = TilePaths();
    const std::string helper = Eden::AppFile("page-helper.elf"); // it copies pictures into /user (page_protocol.h)
    Tiles::Trace("thread started; tiles in " + paths.tiles_root + ", programs from " + paths.forwarder);
    for (;;) {
        Tiles::Registry registry;
        std::vector<Tiles::Game> games;
        std::set<std::uint64_t> blank;
        bool complete = false;
        {
            const std::lock_guard lock(home_lock_);
            registry = home_registry_;
            games = home_games_;
            blank = home_blank_;
            complete = home_complete_;
            home_again_ = false;
        }
        Tiles::Trace("making sure " + paths.tiles_root + " is there");
        (void)Tiles::MakeFolder(paths.tiles_root);
        Tiles::Trace("reading ShadowMountPlus's settings");
        const int port = Tiles::ApiPort();
        Tiles::Trace("ShadowMountPlus's port: " + std::to_string(port));
        paths.api_port = port;
        for (Tiles::Game& game : games) Eden::TileArt::Fill(Eden::CoversDir(), blank, std::time(nullptr), game);
        Tiles::Pictures pictures;
        pictures.make = [this](const std::string& picture, const std::string& dds) { return TileBackground(picture, dds); };
        pictures.renew = [&](const std::string& tile) {
            const Eden::HomeArt::Answer answer =
                Eden::HomeArt::AskHelper(helper, 9021, tile, [this] { return home_stop_.load(); });
            for (const Eden::HomeArt::Copy& copy : answer.copies)
                Tiles::Trace("the console's copy " + copy.path + (copy.error ? ": errno " + std::to_string(copy.error) : ": renewed"));
            if (answer.copies.empty()) Tiles::Trace("the console's copies: " + (answer.why.empty() ? "it has none yet" : answer.why));
            return Eden::TileArt::Renewed(answer);
        };
        pictures.newer = [this] { return home_again_.load(); };
        const Tiles::Outcome outcome = Tiles::Sync(
            paths, registry, games, complete, WriteTileIcon,
            [port](const char* route, const std::string& body, std::string* reply) {
                return Tiles::HttpPost(port, route, body, reply);
            },
            [this] { return home_stop_.load(); }, pictures);
        if (outcome.made || outcome.changed || outcome.removed || outcome.failed || outcome.asked) {
            char line[200];
            std::snprintf(line, sizeof(line), "%d made, %d renewed, %d removed, %d failed; ShadowMountPlus %s", outcome.made,
                          outcome.changed, outcome.removed, outcome.failed,
                          !outcome.asked ? "not told" : !outcome.answered ? "did not answer" :
                          outcome.deferred ? "scans later" : "told");
            Eden::Report("home screen tiles", line);
        }
        const std::lock_guard lock(home_lock_);
        // What was done goes into the list; the choices are the menu's and may have changed since.
        for (const Tiles::Entry& done : registry.entries) {
            Tiles::Entry* live = home_registry_.Find(done.file);
            if (!live) {
                home_registry_.entries.push_back(done);
                continue;
            }
            const Tiles::Choice choice = live->choice;
            *live = done;
            live->choice = choice;
        }
        // A game the run dropped from the list (gone, with nothing to remember) leaves this one too.
        std::erase_if(home_registry_.entries, [&](const Tiles::Entry& entry) {
            return !registry.Find(entry.file) && entry.choice == Tiles::Choice::follow && entry.folder.empty() &&
                   !entry.unregister;
        });
        (void)Tiles::Save(paths.registry, home_registry_);
        if (outcome.asked) home_loader_ = !outcome.answered ? 2 : outcome.deferred ? 3 : 1;
        Tiles::Trace("list saved");
        if (!home_again_ || home_stop_) {
            Tiles::Trace("thread done; its memory is given back");
            home_running_ = false;
            home_done_.notify_all();
            return;
        }
    }
} catch (const std::exception& error) {
    // Nothing a run does is worth the app: it is tried again when the library is read next.
    Eden::Report("home tiles", (std::string{"stopped: "} + error.what()).c_str());
    const std::lock_guard lock(home_lock_);
    home_running_ = false;
    home_done_.notify_all();
}
