// SPDX-License-Identifier: GPL-3.0-or-later
// The pictures of the games on the PS5's home screen (home_tiles.h): where each comes from, which are
// downloaded, and the wide one made.
//
// The square (icon0.png), the first of:
//   1. the player's own picture, beside the game or in its folder (OwnSquares);
//   2. the icon inside the game (for a game that is a folder: in its control folder, FolderIcons);
//   3. a square kept from iiDB or SteamGridDB (background_art.h, kSquare). It is asked for only when downloads
//      are allowed and 1 and 2 are known to be missing (SquaresMissing);
//   4. the app's own icon, until 3 is there.
//
// The background (pic0.dds), the first of the player's own (in the covers folder), an upload, a download
// (Fill): what the launcher shows behind the game, never the blurred stand-ins. Without one the tile has
// none, and the console shows its plain background.
//
// pic0.dds alone: the console shows pic1.dds only while an app starts, a second or two of a tile. It is
// 3840x2160 in BC7 as the app's own is, since the console is known to take that; 8.3 MB in the tile's
// folder and as much in each of the console's two copies.
//
// tile_art_check.cpp runs it on a PC.
#pragma once

#include "background_art.h"
#include "home_art.h"
#include "home_tiles.h"

#include <set>
#include <string>
#include <sys/statvfs.h>
#include <vector>

namespace Eden::TileArt {

// ---- the square ----

inline constexpr const char* kPictureExtensions[] = {".png", ".jpg", ".jpeg", ".PNG", ".JPG", ".JPEG"};

// Where the player's own square of a game may be. `game`: the game's file, or for a game that is a folder
// (`folder`) that folder: a picture beside it with its name, for a folder also cover.* or icon.* in it.
inline std::vector<std::string> OwnSquares(const std::string& game, bool folder) {
    std::vector<std::string> found;
    const std::size_t slash = game.find_last_of('/'), dot = game.find_last_of('.');
    const bool extension = !folder && dot != std::string::npos && (slash == std::string::npos || dot > slash);
    const std::string stem = extension ? game.substr(0, dot) : game;
    for (const char* end : kPictureExtensions) found.push_back(stem + end);
    if (folder)
        for (const char* name : {"/cover", "/icon"})
            for (const char* end : kPictureExtensions) found.push_back(game + name + end);
    return found;
}

// The icons a dumped game's folder may hold, as its control data names them (JPEG files).
inline std::vector<std::string> FolderIcons(const std::string& folder) {
    std::vector<std::string> found;
    for (const char* control : {"/control", "/base/control"})
        for (const char* language : {"AmericanEnglish", "BritishEnglish", "Japanese", "French", "German", "LatinAmericanSpanish",
                                     "Spanish", "Italian", "Dutch", "CanadianFrench", "Portuguese", "Russian", "Korean",
                                     "TraditionalChinese", "SimplifiedChinese", "BrazilianPortuguese"})
            found.push_back(folder + control + "/icon_" + language + ".dat");
    return found;
}

// The folder of a game that is one, from the program in it that starts it ("<folder>/base/exefs/main",
// "<folder>/exefs/main", "<folder>/updates/<version>/exefs/main"); "" for a file.
inline std::string FolderOf(const std::string& program) {
    static constexpr std::string_view kProgram = "/exefs/main", kBase = "/base", kUpdates = "/updates/";
    if (!program.ends_with(kProgram)) return {};
    std::string folder = program.substr(0, program.size() - kProgram.size());
    if (folder.ends_with(kBase)) return folder.substr(0, folder.size() - kBase.size());
    const std::size_t updates = folder.rfind(kUpdates);
    if (updates != std::string::npos && folder.find('/', updates + kUpdates.size()) == std::string::npos) folder.resize(updates);
    return folder;
}

// The titles a square is to be fetched for. `blank`: those whose file and folder were both looked at and have no
// picture (a game that could not be read is not among them: it may have one).
inline std::set<std::uint64_t> SquaresMissing(const std::vector<HomeTiles::Game>& games,
                                              const std::set<std::uint64_t>& blank) {
    std::set<std::uint64_t> missing;
    for (const HomeTiles::Game& game : games)
        if (game.title_id != 0 && game.cover.empty() && blank.contains(game.title_id))
            missing.insert(game.title_id);
    return missing;
}

// Whether to ask SteamGridDB for the square of a game now (`missing`: it is one of SquaresMissing). `again`: the
// player asked.
inline bool AskForSquare(const std::string& covers, std::uint64_t title_id, bool missing, bool again, std::time_t now) {
    namespace Art = BackgroundArt;
    return missing && Art::KeptSquare(covers, title_id).empty() &&
           (again || !Art::RecentMiss(Art::MissPath(covers, title_id, Art::kSquare), Art::kSteamGridDb, now));
}

// ---- a tile's pictures, from what the launcher keeps ----

// Fills in the pictures of a game of the list: its square when it has none of its own (`blank`), and its background.
inline void Fill(const std::string& covers, const std::set<std::uint64_t>& blank, std::time_t now, HomeTiles::Game& game) {
    namespace Art = BackgroundArt;
    if (game.title_id == 0) return; // nothing is known of it: its tile stays as it is
    if (game.cover.empty() && blank.contains(game.title_id))
        if (const std::string square = Art::KeptSquare(covers, game.title_id); !square.empty()) {
            game.cover = square;
            Art::Touch(square, now); // in use: kept
        }
    game.own_picture = !Art::UserPicture(covers, game.title_id, Art::kBackground).empty();
    if (game.own_picture) {
        // Its copy may still have to be made (the art thread does); this runs again after that.
        if (const std::string kept = Art::UserArtPath(covers, game.title_id); Art::Exists(kept)) game.picture = kept;
        game.picture_known = !game.picture.empty();
    } else {
        game.picture = Art::KeptArt(covers, game.title_id);
        game.picture_known = true;
    }
    if (!game.picture.empty())
        if (const std::string whole = Art::WholePath(game.picture); Art::Exists(whole)) {
            game.picture = whole;
            Art::Touch(whole, now); // in use: kept
        }
}

// ---- the background ----

// Room for the file, the console's two copies of it, and some to spare. Not known: yes (a write that fails
// leaves nothing behind).
inline constexpr std::uint64_t kRoom = 64ull << 20;
inline bool Room(const std::string& folder) {
    struct statvfs disk {};
    if (statvfs(folder.c_str(), &disk) != 0 || disk.f_frsize == 0) return true;
    return static_cast<std::uint64_t>(disk.f_bavail) * disk.f_frsize >= kRoom;
}

struct Stopped {};

// Writes `source` as the PS5's wide picture, its left darkened for the console's text as the app's own. `step` is
// called now and then: false ends it. False when it was ended or could not be written.
template <class Step>
bool WriteBackground(const HomeArt::Picture& source, const std::string& dds, Step step) {
    if (source.width <= 0 || source.height <= 0 ||
        source.rgba.size() < static_cast<std::size_t>(source.width) * static_cast<std::size_t>(source.height) * 4)
        return false;
    try {
        const std::vector<std::uint8_t> scaled = HomeArt::Scaled(source, 0.45f);
        const std::vector<std::uint8_t> file = Bc7::Dds(scaled.data(), HomeArt::kPictureWidth, HomeArt::kPictureHeight, [&] {
            if (!step()) throw Stopped{};
        });
        return HomeTiles::WriteFile(dds, {reinterpret_cast<const char*>(file.data()), file.size()}, 0777);
    } catch (const Stopped&) {
        return false;
    }
}

// What the page helper's answer means for a tile.
inline HomeTiles::Renewed Renewed(const HomeArt::Answer& answer) {
    using HomeTiles::Renewed;
    if (answer.status == HomeArt::Answer::Status::no_loader || answer.status == HomeArt::Answer::Status::stopped)
        return Renewed::no_helper;
    if (answer.status != HomeArt::Answer::Status::done) return Renewed::failed;
    for (const HomeArt::Copy& copy : answer.copies)
        if (copy.error != 0) return Renewed::failed;
    return Renewed::done; // (no copies: not registered yet)
}

} // namespace Eden::TileArt
