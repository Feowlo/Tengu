// SPDX-License-Identifier: GPL-3.0-or-later
// A game's wide art for the launcher's Home, of two kinds (and a square, below):
//
//   card        the game's key art WITH its name or logo, in the art's own shape (a banner is 16:9
//               or 2:1, never cut into its logo): the large card of the focused game;
//   background  a clean wide picture of the game with NO text or logo: the whole screen behind it,
//               like the art the PS5's own home screen shows.
//
// The game files hold neither: a game's control data has its name and a square icon
// (icon_<language>.dat, a 256x256 JPEG on the first generation, up to 1024x1024 on the second generation); a NUP's metadata
// records hold the same (control data, icon, localized icons and titles, and hashes). The
// repository holds no picture of any game either (docs/BACKGROUND-ART.md). So each kind comes,
// per title ID, from the first of:
//
//   1. a picture of the player's: in the covers folder, <title ID>-card.jpg and
//      <title ID>-background.jpg (or .jpeg, .png), for example
//      /data/Tengu/covers/0100152000022000-background.jpg (it comes first), else one
//      sent from a phone or a PC (Game settings > Art > Upload, art_upload.h);
//   2. a download, only when the player turned on Settings > Accessibility > Download background
//      art (off by default) and gave their own SteamGridDB API key, to this console only:
//        SteamGridDB  steamgriddb.com, its documented API: the game by its name (MatchGame: one
//                     clear game, never a guess; else the player chooses in Game settings > Art),
//                     then its "heroes" (wide art without logos, by its rules) for the background
//                     and its grids (wide key art) for the card, scored (ScoreCandidate) and looked
//                     at (CheckPicture): the best that passes is kept. Requests go one at a time,
//                     paced, and a "too many requests" answer is waited out (eden_services.cpp Get).
//        iiDB         iidb.iisu.network, only through the project's art server (iidb_art.h): its banners and
//                     heroes are weighed for the background with SteamGridDB's heroes, by one rule
//                     (art_agree.h); its box art is the square; a banner with its logo on it is the
//                     card while SteamGridDB has none ("-card-iidb.tga": a made one). A card
//                     SteamGridDB has later is used, and the player asked which of the two stays.
//      No other site is asked: nothing is taken from the console maker's websites or store.
//      A picture is downloaded once and kept; a game the source has nothing for is asked again
//      after kMissRetryDays;
// A third kind, the square, is no part of Home: it is the icon of a game on the PS5's home screen that
// has none in its file or beside it, and is asked for such a game only (tile_art.h, SquaresMissing).
//
//   3. none: a card stays empty (Home shows the cover); a background is the card blurred and
//      darkened until no letter of its logo is left, else the square cover blurred the same way
//      (pe::gfx::blurred_backdrop).
//
// Art follows the library: it is fetched for the games in it only, and what was kept for a game
// that left it (no file of that title in the games folder, on a share or drive, or on a download
// source) is deleted with its "no art" notes (PurgeOthers). The player's own pictures in the covers
// folder are never deleted.
//
// What is kept, in covers/backgrounds/ (sized to the menu's output, 24-bit TGA, the format the
// launcher reads fastest):
//   <title ID>-card-user.tga, -card-upload.tga, -card-steamgriddb.tga          the card (1, 2)
//   <title ID>-background-user.tga, -background-upload.tga,
//              -background-steamgriddb.tga                                     a background (1, 2)
//   <title ID>-square-steamgriddb.tga                                          the square, 512x512
//   <title ID>-<kind>-iidb.tga                                                 the same from iiDB
//   <title ID>-iidb.miss                       iiDB was asked for the game's list, whatever it had
//   <title ID>-art.json                        what was decided: the SteamGridDB game, each kind's
//                                              pick, whether the player chose it (never replaced
//                                              then), whether it was too close to call (ArtState)
//   <title ID>-background-blur.tga                                             the card, blurred (3)
//   <title ID>-<kind>.miss                     no art from a source (text: the sources' keys)
//   blur-<hash>.tga                                                            a cover, blurred (3)
// Files not used for kUnusedDays go, and the oldest go first past kBudgetBytes. Files of a source
// no longer asked (kRetiredSources: "-card-nintendo.tga", "-background-nintendo.tga") go at the
// next reading of the library, with the blurred card made from them (PurgeRetired).
//
// Nothing here needs the emulator or a network: background_art_check.cpp runs it on a PC.
#pragma once
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utime.h>
#include <vector>

#include <nlohmann/json.hpp>

namespace Eden::BackgroundArt {

enum Kind : int {
    kCard = 0,
    kBackground = 1,
    kSquare = 2,
};
inline constexpr int kKinds = 3;
inline constexpr const char* kKindNames[kKinds] = {"card", "background", "square"};

// Where a picture was downloaded from, as file names and miss notes say it.
enum Source : int {
    kSteamGridDb = 0,
    kIiDb,
    kSources,
};
inline constexpr const char* kSourceKeys[kSources] = {"steamgriddb", "iidb"};
// Sources earlier versions asked and this one does not: their kept files are deleted.
inline constexpr const char* kRetiredSources[] = {"nintendo"};

inline constexpr int kMissRetryDays = 14;
inline constexpr int kUnusedDays = 30;
inline constexpr std::uint64_t kBudgetBytes = 320ull << 20;
// A download larger than this is not a picture this needs.
inline constexpr std::size_t kMaxDownload = 16u << 20;

// The title ID as file names have it: 16 hex digits.
inline std::string TitleKey(std::uint64_t title_id, bool upper = true) {
    char text[17];
    std::snprintf(text, sizeof(text), upper ? "%016llX" : "%016llx", static_cast<unsigned long long>(title_id));
    return text;
}

inline std::string Folder(const std::string& covers) { return covers + "/backgrounds"; }
inline std::string Kept(const std::string& covers, std::uint64_t title_id, std::string_view name) {
    return Folder(covers) + "/" + TitleKey(title_id) + "-" + std::string(name) + ".tga";
}
inline std::string CardPath(const std::string& covers, std::uint64_t title_id, Source source) {
    return Kept(covers, title_id, std::string("card-") + kSourceKeys[source]);
}
inline std::string UserCardPath(const std::string& covers, std::uint64_t title_id) {
    return Kept(covers, title_id, "card-user");
}
inline std::string ArtPath(const std::string& covers, std::uint64_t title_id, Source source) {
    return Kept(covers, title_id, std::string("background-") + kSourceKeys[source]);
}
// (No upload and no picture in the covers folder: the player's own square is the one beside the game.)
inline std::string SquarePath(const std::string& covers, std::uint64_t title_id, Source source = kSteamGridDb) {
    return Kept(covers, title_id, std::string("square-") + kSourceKeys[source]);
}
inline std::string UserArtPath(const std::string& covers, std::uint64_t title_id) {
    return Kept(covers, title_id, "background-user");
}
inline std::string CardBlurPath(const std::string& covers, std::uint64_t title_id) {
    return Kept(covers, title_id, "background-blur");
}
inline std::string MissPath(const std::string& covers, std::uint64_t title_id, Kind kind) {
    return Folder(covers) + "/" + TitleKey(title_id) + "-" + kKindNames[kind] + ".miss";
}
// iiDB gives all of a game's pictures in one list, which is asked for once in kMissRetryDays.
inline std::string IiDbNotePath(const std::string& covers, std::uint64_t title_id) {
    return Folder(covers) + "/" + TitleKey(title_id) + "-iidb.miss";
}
// A download of a kind (CardPath, ArtPath and SquarePath by its kind).
inline std::string DownloadPath(const std::string& covers, std::uint64_t title_id, Kind kind, Source source) {
    return Kept(covers, title_id, std::string(kKindNames[kind]) + "-" + kSourceKeys[source]);
}
// The same background once more, whole and in focus, for the PS5's home screen (art_keep.cpp); only of one three times as
// wide as high, and of use only while the background itself is kept.
inline constexpr int kWholeHeight = 900;
inline std::string WholePath(const std::string& background) {
    return background.substr(0, background.size() - std::min<std::size_t>(4, background.size())) + "-whole.tga";
}
// FNV-1a of the cover's path: a cover's file is named after its game's file (eden_services.cpp).
inline std::string FallbackPath(const std::string& covers, const std::string& cover) {
    std::uint32_t hash = 2166136261u;
    for (const unsigned char c : cover) hash = (hash ^ c) * 16777619u;
    char name[24];
    std::snprintf(name, sizeof(name), "/blur-%08x.tga", hash);
    return Folder(covers) + name;
}

inline bool Exists(const std::string& path) {
    struct stat info{};
    return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}
inline std::time_t Modified(const std::string& path) {
    struct stat info{};
    return ::stat(path.c_str(), &info) == 0 ? info.st_mtime : 0;
}

// The background kept for a game: the player's upload (Game settings > Art), else SteamGridDB's or
// iiDB's (only one of them is there); "" without one.
inline std::string KeptArt(const std::string& covers, std::uint64_t title_id) {
    for (const std::string& path : {Kept(covers, title_id, "background-upload"), ArtPath(covers, title_id, kSteamGridDb),
                                    ArtPath(covers, title_id, kIiDb)})
        if (Exists(path)) return path;
    return {};
}

// The card kept for a game: the player's upload (Game settings > Art), else SteamGridDB's, else the
// one made of iiDB's; "" without one.
inline std::string KeptCard(const std::string& covers, std::uint64_t title_id) {
    for (const std::string& path : {Kept(covers, title_id, "card-upload"), CardPath(covers, title_id, kSteamGridDb),
                                    CardPath(covers, title_id, kIiDb)})
        if (Exists(path)) return path;
    return {};
}

// The square kept for a game, "" without one.
inline std::string KeptSquare(const std::string& covers, std::uint64_t title_id) {
    for (const Source source : {kIiDb, kSteamGridDb})
        if (const std::string path = SquarePath(covers, title_id, source); Exists(path)) return path;
    return {};
}

// The player's own picture of a kind for the game, or "" without one.
inline std::string UserPicture(const std::string& covers, std::uint64_t title_id, Kind kind) {
    for (const bool upper : {true, false})
        for (const char* extension : {".jpg", ".jpeg", ".png", ".JPG", ".JPEG", ".PNG"}) {
            const std::string path =
                covers + "/" + TitleKey(title_id, upper) + "-" + kKindNames[kind] + extension;
            if (Exists(path)) return path;
        }
    return {};
}

// The title ID a kept file is of ("0100152000022000-card-steamgriddb.tga"), 0 for other files.
inline std::uint64_t TitleOfFile(std::string_view name) {
    if (name.size() < 17 || name[16] != '-') return 0;
    std::uint64_t id = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        const char c = name[i];
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return 0;
        id = id << 4 | static_cast<std::uint64_t>(digit);
    }
    return id;
}

// Deletes what was kept for games that are not in the library: every file of a title not in
// `titles`, and every blurred cover not in `blurs` (FallbackPath of the library's covers); also
// a half-written file (".new") left by a run that ended. Only covers/backgrounds/: the player's
// own pictures, in the covers folder, stay. Returns how many went.
inline std::size_t PurgeOthers(const std::string& covers, const std::set<std::uint64_t>& titles,
                               const std::set<std::string>& blurs) {
    std::size_t removed = 0;
    std::error_code error;
    std::vector<std::string> gone;
    for (const auto& entry : std::filesystem::directory_iterator(Folder(covers), error)) {
        const std::string name = entry.path().filename().string();
        const std::string path = Folder(covers) + "/" + name;
        bool keep;
        if (name.ends_with(".new")) keep = false;
        else if (const std::uint64_t id = TitleOfFile(name); id != 0) keep = titles.contains(id);
        else if (name.starts_with("blur-")) keep = blurs.contains(path);
        else keep = true; // not one of these files: left alone
        if (!keep) gone.push_back(path);
    }
    for (const std::string& path : gone) removed += std::remove(path.c_str()) == 0;
    return removed;
}

// Deletes the files of the sources no longer asked (kRetiredSources): their cards and
// backgrounds, and the blurred card of a title that had such a card (it may be made from it; it is
// made again from the card that is left). Returns how many went.
inline std::size_t PurgeRetired(const std::string& covers) {
    std::size_t removed = 0;
    std::error_code error;
    std::vector<std::string> gone;
    std::set<std::uint64_t> blurred;
    for (const auto& entry : std::filesystem::directory_iterator(Folder(covers), error)) {
        const std::string name = entry.path().filename().string();
        const std::uint64_t id = TitleOfFile(name);
        if (id == 0) continue;
        for (const char* source : kRetiredSources) {
            const std::string card = std::string("-card-") + source + ".tga";
            if (name.ends_with(card) || name.ends_with(std::string("-background-") + source + ".tga")) {
                gone.push_back(Folder(covers) + "/" + name);
                if (name.ends_with(card)) blurred.insert(id);
            }
        }
    }
    for (const std::uint64_t id : blurred) gone.push_back(CardBlurPath(covers, id));
    for (const std::string& path : gone) removed += std::remove(path.c_str()) == 0;
    return removed;
}

// Whether `source` had no art of a kind for the game recently enough not to ask it again (now:
// seconds). The note names every source that had none.
inline bool RecentMiss(const std::string& miss_path, Source source, std::time_t now) {
    std::FILE* file = std::fopen(miss_path.c_str(), "rb");
    if (!file) return false;
    char text[64]{};
    const std::size_t size = std::fread(text, 1, sizeof(text) - 1, file);
    std::fclose(file);
    const std::string_view sources(text, size);
    bool named = false;
    for (std::size_t at = 0; at <= sources.size();) {
        const std::size_t end = std::min(sources.find(' ', at), sources.size());
        named = named || sources.substr(at, end - at) == kSourceKeys[source];
        at = end + 1;
    }
    if (!named) return false;
    const std::time_t at = Modified(miss_path);
    return at != 0 && now - at < std::time_t{kMissRetryDays} * 86400;
}

inline bool WriteMiss(const std::string& miss_path, Source source, std::time_t now) {
    std::string sources;
    if (std::FILE* file = std::fopen(miss_path.c_str(), "rb")) {
        char text[64]{};
        sources.assign(text, std::fread(text, 1, sizeof(text) - 1, file));
        std::fclose(file);
    }
    // A note older than kMissRetryDays starts over.
    if (now - Modified(miss_path) >= std::time_t{kMissRetryDays} * 86400) sources.clear();
    if (RecentMiss(miss_path, source, now)) return true;
    if (!sources.empty()) sources += ' ';
    sources += kSourceKeys[source];
    std::FILE* file = std::fopen(miss_path.c_str(), "wb");
    if (!file) return false;
    const bool ok = std::fwrite(sources.data(), 1, sources.size(), file) == sources.size();
    return std::fclose(file) == 0 && ok;
}

// Marks a kept file as used (its time), at most once a day: TrimCache removes unused ones.
inline void Touch(const std::string& path, std::time_t now) {
    const std::time_t at = Modified(path);
    if (at != 0 && now - at > 86400) (void)::utime(path.c_str(), nullptr);
}

// Removes kept files not used for kUnusedDays, then the oldest while the folder holds more than
// budget bytes. Returns how many went.
inline std::size_t TrimCache(const std::string& covers, std::time_t now, std::uint64_t budget = kBudgetBytes) {
    struct File {
        std::string path;
        std::uint64_t bytes;
        std::time_t modified;
    };
    std::vector<File> kept;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(Folder(covers), error)) {
        const std::string path = entry.path().string();
        struct stat info{};
        if (::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
        if (path.ends_with("-art.json")) continue; // the player's choices: they go with the game only
        kept.push_back({path, static_cast<std::uint64_t>(std::max<long long>(info.st_size, 0)), info.st_mtime});
    }
    std::sort(kept.begin(), kept.end(), [](const File& a, const File& b) { return a.modified < b.modified; });
    std::uint64_t total = 0;
    for (const File& file : kept) total += file.bytes;
    std::size_t removed = 0;
    for (const File& file : kept) {
        const bool unused = now - file.modified > std::time_t{kUnusedDays} * 86400;
        if (!unused && total <= budget) break;
        if (std::remove(file.path.c_str()) == 0) {
            total -= file.bytes;
            ++removed;
        }
    }
    return removed;
}

// A game's name as it is searched: without the trademark signs the names in a game's control data
// carry ("a racing game™ 8 Deluxe"), the rest as it was.
inline std::string SearchName(std::string_view name) {
    std::string out;
    for (std::size_t i = 0; i < name.size();) {
        if (name.substr(i).starts_with("\xE2\x84\xA2")) {
            i += 3;
            continue;
        }
        if (name.substr(i).starts_with("\xC2\xAE") || name.substr(i).starts_with("\xC2\xA9")) {
            i += 2;
            continue;
        }
        out += name[i++];
    }
    const auto trim = [&] {
        while (!out.empty() && out.back() == ' ') out.pop_back();
        while (!out.empty() && out.front() == ' ') out.erase(0, 1);
    };
    trim();
    // What a file's name has after the game's: "... [0400000000000000][v0]".
    while (!out.empty() && out.back() == ']') {
        const std::size_t open = out.rfind('[');
        if (open == std::string::npos || open == 0) break;
        out.erase(open);
        trim();
    }
    return out;
}

// ---- SteamGridDB: community art, with the player's API key ----

inline constexpr const char* kSteamGridDbApi = "https://www.steamgriddb.com/api/v2";

inline std::string SteamGridDbHeroesUrl(std::uint64_t game) {
    // Still pictures only, none marked as adult or as a joke.
    return std::string{kSteamGridDbApi} + "/heroes/game/" + std::to_string(game) +
           "?types=static&nsfw=false&humor=false";
}

// Its grids in the wide shapes (920x430, 460x215): key art with the game's logo, for the card.
inline std::string SteamGridDbGridsUrl(std::uint64_t game) {
    return std::string{kSteamGridDbApi} + "/grids/game/" + std::to_string(game) +
           "?dimensions=920x430,460x215&types=static&nsfw=false&humor=false";
}

// Its square grids (512x512 and larger), for the icon of a tile on the PS5's home screen.
inline std::string SteamGridDbSquaresUrl(std::uint64_t game) {
    return std::string{kSteamGridDbApi} + "/grids/game/" + std::to_string(game) +
           "?dimensions=512x512,1024x1024&types=static&nsfw=false&humor=false";
}

inline std::string SteamGridDbListUrl(Kind kind, std::uint64_t game) {
    return kind == kBackground ? SteamGridDbHeroesUrl(game) :
           kind == kSquare     ? SteamGridDbSquaresUrl(game) : SteamGridDbGridsUrl(game);
}

// ---- The SteamGridDB game: matched by name, never guessed ----

// A year in brackets at the end of a name, as SteamGridDB tells games apart ("Prince of Persia
// (2008)", "a team shooter [2022]"): its value, and the name without it; 0 and the name as it was
// without one. Only four digits from 1970 to 2099 in brackets: "FIFA 23", "1-2-Switch" and
// "Blocks 99" keep their numbers, and a name that is only a year stays whole.
inline int TrailingYear(std::string_view name, std::string* rest = nullptr) {
    std::size_t end = name.size();
    while (end > 0 && name[end - 1] == ' ') --end;
    if (end < 6) return 0;
    const char close = name[end - 1];
    const char open = name[end - 6];
    if (!((open == '(' && close == ')') || (open == '[' && close == ']'))) return 0;
    int year = 0;
    for (std::size_t i = end - 5; i < end - 1; ++i) {
        if (name[i] < '0' || name[i] > '9') return 0;
        year = year * 10 + (name[i] - '0');
    }
    if (year < 1970 || year > 2099) return 0;
    std::string_view before = name.substr(0, end - 6);
    while (!before.empty() && before.back() == ' ') before.remove_suffix(1);
    if (before.empty()) return 0; // the year is the whole name
    if (rest) *rest = std::string(before);
    return year;
}

// A name as names are compared: lower case, without trademark signs and punctuation, without a
// year in brackets at its end (TrailingYear) and without an edition at its end ("second-generation edition
// ", "Deluxe Edition", "- Definitive Edition"), the words single-spaced. "an older racing game
// " stays itself: only words before "edition" go.
inline std::string NormalName(std::string_view name) {
    std::string words;
    std::string plain = SearchName(name);
    if (std::string rest; TrailingYear(plain, &rest) != 0) plain = rest;
    for (std::size_t i = 0; i < plain.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(plain[i]);
        // Punctuation of Unicode's General Punctuation block (dashes, quotes, the ellipsis: E2 80
        // xx) separates words like ASCII's; its right single quote is an apostrophe.
        if (c == 0xE2 && i + 2 < plain.size() && static_cast<unsigned char>(plain[i + 1]) == 0x80) {
            const bool apostrophe = static_cast<unsigned char>(plain[i + 2]) == 0x99;
            i += 2;
            if (!apostrophe && !words.empty() && words.back() != ' ') words += ' ';
            continue;
        }
        if (c >= 0x80) { // other UTF-8 letters stay as they are ("a creature game" with its accent)
            words += static_cast<char>(c);
            continue;
        }
        if (std::isalnum(c)) words += static_cast<char>(std::tolower(c));
        else if (c == '\'') continue; // "Fortune's" is "fortunes"
        else if (!words.empty() && words.back() != ' ') words += ' ';
    }
    while (!words.empty() && words.back() == ' ') words.pop_back();
    // An edition at the end: "<up to four words> edition", and "for nintendo switch".
    static constexpr std::string_view kEditions[] = {
        " nintendo switch 2 edition", " switch 2 edition", " definitive edition", " complete edition",
        " deluxe edition", " game of the year edition", " goty edition", " special edition",
        " standard edition", " digital edition", " remastered edition", " for nintendo switch",
        " nintendo switch edition"};
    for (bool again = true; again;) {
        again = false;
        for (const std::string_view edition : kEditions)
            if (words.size() > edition.size() && words.ends_with(edition)) {
                words.resize(words.size() - edition.size());
                again = true;
            }
    }
    return words;
}

// A game SteamGridDB's name search found.
struct FoundGame {
    std::uint64_t id = 0;
    std::string name;
    bool verified = false;
    int year = 0; // of its release date, 0 when not given
};

// What the name search made of a game: one clear game, or none with the games to choose from
// (an unclear match: the player picks), and why, for the log and Game settings > Art.
struct GameMatch {
    std::uint64_t id = 0;
    std::string name;
    std::vector<FoundGame> choices; // at most kMaxGameChoices, when there is no single clear match
    std::string why;
};
inline constexpr std::size_t kMaxGameChoices = 4;

inline std::vector<FoundGame> SteamGridDbGames(std::string_view answer) {
    std::vector<FoundGame> games;
    const auto document = nlohmann::json::parse(answer, nullptr, false);
    if (document.is_discarded() || !document.is_object() || !document.value("success", false)) return games;
    const auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return games;
    for (const auto& item : *data) {
        if (!item.is_object()) continue;
        FoundGame game;
        if (const auto id = item.find("id"); id != item.end() && id->is_number_unsigned()) game.id = id->get<std::uint64_t>();
        if (const auto name = item.find("name"); name != item.end() && name->is_string()) game.name = name->get<std::string>();
        if (const auto verified = item.find("verified"); verified != item.end() && verified->is_boolean())
            game.verified = verified->get<bool>();
        if (const auto date = item.find("release_date"); date != item.end() && date->is_number_integer()) {
            const std::time_t at = date->get<std::int64_t>();
            std::tm when{};
            if (at > 0 && gmtime_r(&at, &when)) game.year = when.tm_year + 1900;
        }
        if (game.id != 0 && !game.name.empty()) games.push_back(std::move(game));
    }
    return games;
}

// The game for `name`: the one whose name is the same once normalized (NormalName); of several
// such, the one released in `year` when only one is (the game's year, 0 when not known), else the
// one SteamGridDB verified when only one is. Anything less sure is no match: the games that came
// closest are offered to choose from (with their years), and nothing is downloaded.
// A game's console tells its age where no date is known: `from_year` is the year that console came out, and of several
// games of one name the only one that is no older is it (a remake beside the game it is made from).
inline int ConsoleYear(std::uint64_t title_id) { return title_id >> 56 == 0x04 ? 2025 : title_id >> 56 == 0x01 ? 2017 : 0; }

// A name written as one word, in its words ("TwoWords": "Two Words"), as the other site may have it; "" for any other name.
inline std::string SpacedName(std::string_view name) {
    const std::string plain = SearchName(name);
    if (plain.find(' ') != std::string::npos) return {};
    std::string out;
    for (std::size_t i = 0; i < plain.size(); ++i) {
        const auto letter = [&](std::size_t at, char from, char to) { return plain[at] >= from && plain[at] <= to; };
        if (i > 0 && letter(i, 'A', 'Z') && letter(i - 1, 'a', 'z')) out += ' ';
        out += plain[i];
    }
    return out == plain ? std::string{} : out;
}

// `more` to choose from after what is offered already.
inline void OfferToo(const std::vector<FoundGame>& more, std::vector<FoundGame>* offered) {
    for (const FoundGame& game : more)
        if (offered->size() < kMaxGameChoices &&
            std::none_of(offered->begin(), offered->end(), [&](const FoundGame& had) { return had.id == game.id; }))
            offered->push_back(game);
}

// The name the game was found by: the art server gives a game's pictures only with a name that finds it.
inline std::string FoundBy(std::string_view name, std::string_view game_name) {
    const std::string spaced = SpacedName(name);
    return !spaced.empty() && NormalName(name) != NormalName(game_name) && NormalName(spaced) == NormalName(game_name) ? spaced : std::string{name};
}

inline GameMatch MatchGame(const std::vector<FoundGame>& games, std::string_view name, int year = 0, int from_year = 0) {
    GameMatch match;
    const std::string wanted = NormalName(name);
    std::vector<const FoundGame*> same;
    for (const FoundGame& game : games)
        if (NormalName(game.name) == wanted) same.push_back(&game);
    const auto offer = [&](const std::vector<const FoundGame*>& from) {
        for (const FoundGame* game : from)
            if (match.choices.size() < kMaxGameChoices) match.choices.push_back(*game);
    };
    if (same.size() == 1) {
        match.id = same.front()->id;
        match.name = same.front()->name;
        match.why = "one game of this name";
        return match;
    }
    if (same.size() > 1 && year > 0) {
        std::vector<const FoundGame*> that_year;
        for (const FoundGame* game : same)
            if (game->year == year || TrailingYear(game->name) == year) that_year.push_back(game);
        if (that_year.size() == 1) {
            match.id = that_year.front()->id;
            match.name = that_year.front()->name;
            match.why = std::to_string(same.size()) + " games of this name, one from " + std::to_string(year);
            return match;
        }
    }
    if (same.size() > 1 && from_year > 0) {
        std::vector<const FoundGame*> new_enough;
        for (const FoundGame* game : same)
            if (std::max(game->year, TrailingYear(game->name)) >= from_year) new_enough.push_back(game);
        if (new_enough.size() == 1) {
            match.id = new_enough.front()->id;
            match.name = new_enough.front()->name;
            match.why = std::to_string(same.size()) + " games of this name, one from " + std::to_string(from_year) + " or later";
            return match;
        }
    }
    if (same.size() > 1) {
        std::vector<const FoundGame*> verified;
        for (const FoundGame* game : same)
            if (game->verified) verified.push_back(game);
        if (verified.size() == 1) {
            match.id = verified.front()->id;
            match.name = verified.front()->name;
            match.why = std::to_string(same.size()) + " games of this name, one verified";
            return match;
        }
        offer(same);
        match.why = std::to_string(same.size()) + " games of this name, " + std::to_string(verified.size()) +
                    " verified: not sure which";
        return match;
    }
    // No game of this very name: those whose names hold it, or it theirs, are offered.
    std::vector<const FoundGame*> close;
    for (const FoundGame& game : games) {
        const std::string theirs = NormalName(game.name);
        if (!theirs.empty() && !wanted.empty() &&
            (theirs.find(wanted) != std::string::npos || wanted.find(theirs) != std::string::npos))
            close.push_back(&game);
    }
    offer(close);
    match.why = games.empty() ? "no game of this name" :
                close.empty() ? "no game of this name (" + std::to_string(games.size()) + " others found)" :
                                "no game of exactly this name, " + std::to_string(close.size()) + " close";
    return match;
}

// ---- Pictures: the candidates scored, then checked ----

// A picture SteamGridDB lists for a game, with what it says about it.
struct Candidate {
    std::string url;
    std::string style;
    std::string language;
    int width = 0;
    int height = 0;
    int votes = 0;  // up votes less down votes (else its score)
    int score = 0;  // ours: votes and what fits Home (ScoreCandidate)
    std::string author; // who made it, as SteamGridDB names them; "" when not said
    std::string small;  // where its small copy is, for one of iiDB's; SteamGridDB's: SmallCopyUrl
};

// Ours: the votes, then
//   style       "alternate" +5; "blurred", "material", "white_logo" -30; a card or a square
//               "no_logo" -100 (they show the game's name);
//   full size   a hero of at least 3840x1240 +15, of 1920x620 +10, a smaller one -10 (under 1280 wide -40); a
//               grid of 920x430 +10, a smaller one -5 (a square: 512x512);
//   language    English or none 0, another -40.
inline int ScoreCandidate(const Candidate& candidate, Kind kind) {
    int score = candidate.votes;
    const std::string& style = candidate.style;
    if (style == "alternate") score += 5;
    else if (style == "blurred" || style == "material" || style == "white_logo") score -= 30;
    else if (style == "no_logo" && kind != kBackground) score -= 100;
    if (kind == kBackground) {
        // (A hero is cut to 16:9: one of 1920x620 has only 1102 of its columns left, one of 3840x1240 fills the screen.)
        if (candidate.width >= 3840 && candidate.height >= 1240) score += 15;
        else if (candidate.width >= 1920 && candidate.height >= 620) score += 10;
        else score -= candidate.width < 1280 ? 40 : 10;
    } else {
        const bool square = kind == kSquare;
        if (candidate.width >= (square ? 512 : 920) && candidate.height >= (square ? 512 : 430)) score += 10;
        else score -= 5;
    }
    if (!candidate.language.empty() && candidate.language != "en") score -= 40;
    return score;
}

// The only place pictures are downloaded from, whoever listed them (SteamGridDB, or the art server).
inline constexpr std::string_view kSteamGridDbCdn = "https://cdn2.steamgriddb.com/";
// The small copy of a grid or a hero of that CDN; "" for another address. `older`: where some of the heroes' are.
inline std::string SmallCopyUrl(const std::string& url, bool older = false) {
    const std::size_t dot = url.rfind('.');
    for (const char* kind : {"grid/", "hero/"}) {
        const std::string all = std::string{kSteamGridDbCdn} + kind;
        if (!url.starts_with(all) || dot == std::string::npos || dot <= all.size()) continue;
        return std::string{kSteamGridDbCdn} + (kind[0] == 'h' && !older ? "hero_thumb/" : "thumb/") + url.substr(all.size(), dot - all.size()) + ".jpg";
    }
    return {};
}

// The heroes (a background) or grids (a card) listed, best scored first (the API's order among
// equals); only pictures of SteamGridDB's CDN.
inline std::vector<Candidate> SteamGridDbCandidates(std::string_view answer, Kind kind) {
    std::vector<Candidate> found;
    const auto document = nlohmann::json::parse(answer, nullptr, false);
    if (document.is_discarded() || !document.is_object() || !document.value("success", false)) return found;
    const auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return found;
    const auto number = [](const nlohmann::json& item, const char* key) {
        const auto it = item.find(key);
        return it != item.end() && it->is_number() ? it->get<int>() : 0;
    };
    const auto text = [](const nlohmann::json& item, const char* key) {
        const auto it = item.find(key);
        return it != item.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    for (const auto& item : *data) {
        if (!item.is_object()) continue;
        Candidate candidate;
        candidate.url = text(item, "url");
        if (!candidate.url.starts_with(kSteamGridDbCdn)) continue;
        candidate.style = text(item, "style");
        candidate.language = text(item, "language");
        candidate.width = number(item, "width");
        candidate.height = number(item, "height");
        candidate.votes = item.contains("upvotes") || item.contains("downvotes") ?
                              number(item, "upvotes") - number(item, "downvotes") : number(item, "score");
        candidate.score = ScoreCandidate(candidate, kind);
        // SteamGridDB says {"author": {"name": ..}}, the art server the name.
        if (const auto author = item.find("author"); author != item.end())
            candidate.author = author->is_object() ? text(*author, "name") : author->is_string() ? author->get<std::string>() : std::string{};
        found.push_back(std::move(candidate));
    }
    std::stable_sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
    return found;
}

// Two pictures scored within this of each other are too close to call: the first is used, and
// Game settings > Art asks the player (Try another, Keep this one).
inline constexpr int kCloseScore = 3;

// Whether a picture of that size may be used: "" when it is large enough for its kind and of the kind's shape, else why not.
inline std::string CheckShape(int width, int height, Kind kind) {
    if (width <= 0 || height <= 0) return "not a picture";
    const double aspect = static_cast<double>(width) / height;
    if (kind == kBackground) {
        if (width < 1280 || height < 400) return "too small (" + std::to_string(width) + "x" + std::to_string(height) + ")";
        if (aspect < 1.6 || aspect > 3.8) return "not wide art (aspect " + std::to_string(aspect).substr(0, 4) + ")";
    } else if (kind == kSquare) {
        if (width < 256 || height < 256) return "too small (" + std::to_string(width) + "x" + std::to_string(height) + ")";
        if (aspect < 0.95 || aspect > 1.05) return "not a square (aspect " + std::to_string(aspect).substr(0, 4) + ")";
    } else {
        if (width < 460 || height < 215) return "too small (" + std::to_string(width) + "x" + std::to_string(height) + ")";
        if (aspect < 1.6 || aspect > 2.4) return "not a wide card (aspect " + std::to_string(aspect).substr(0, 4) + ")";
    }
    return {};
}

// Our own look at a picture downloaded: "" when it may be used, else why not. As CheckShape has it, and not mostly
// black or one flat colour (a placeholder).
inline std::string CheckPicture(const unsigned char* rgba, int width, int height, Kind kind) {
    if (!rgba) return "not a picture";
    if (std::string why = CheckShape(width, height, kind); !why.empty()) return why;
    // A sample of the picture: its share of near-black and how much its brightness varies.
    std::uint64_t dark = 0, count = 0;
    double sum = 0.0, squares = 0.0;
    const int step_x = std::max(1, width / 96), step_y = std::max(1, height / 54);
    for (int y = 0; y < height; y += step_y)
        for (int x = 0; x < width; x += step_x) {
            const unsigned char* p = rgba + (static_cast<std::size_t>(y) * width + x) * 4;
            const double light = 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
            dark += light < 16.0;
            sum += light;
            squares += light * light;
            ++count;
        }
    const double mean = sum / count;
    const double spread = std::sqrt(std::max(0.0, squares / count - mean * mean));
    if (dark * 100 > count * 85) return "mostly black";
    if (spread < 8.0) return "one flat colour";
    // A small drawing on a plain ground ("minimalist" art) says little of a game: most of it is one colour, with what is near.
    std::vector<int> shades(4096);
    const auto shade = [](const unsigned char* p) { return (p[0] >> 4) << 8 | (p[1] >> 4) << 4 | p[2] >> 4; };
    const auto each = [&](const auto& look) {
        for (int y = 0; y < height; y += step_y)
            for (int x = 0; x < width; x += step_x) look(rgba + (static_cast<std::size_t>(y) * width + x) * 4);
    };
    each([&](const unsigned char* p) { ++shades[static_cast<std::size_t>(shade(p))]; });
    const auto top = std::max_element(shades.begin(), shades.end());
    double ground[3]{};
    each([&](const unsigned char* p) {
        for (int i = 0; i < 3; ++i) ground[i] += shade(p) == top - shades.begin() ? static_cast<double>(p[i]) / *top : 0.0;
    });
    std::uint64_t plain = 0;
    each([&](const unsigned char* p) {
        plain += std::abs(p[0] - ground[0]) <= 24.0 && std::abs(p[1] - ground[1]) <= 24.0 && std::abs(p[2] - ground[2]) <= 24.0;
    });
    // The red strip of a game's box down the left edge, with the console's name on it: no tag of the site says so. (Measured on
    // 18 banners: 86 and 88 % red with one, at most 1 % without.)
    if (kind != kBackground) {
        std::uint64_t red = 0, edge = 0;
        for (int y = 0; y < height; y += step_y)
            for (int x = 2; x < std::max(4, width / 25); ++x, ++edge) {
                const unsigned char* p = rgba + (static_cast<std::size_t>(y) * width + x) * 4;
                red += p[0] > 170 && p[1] < 70 && p[2] < 75;
            }
        if (red * 100 > edge * 60) return "a console's box strip at the left";
        // Or its logo as a red box in the upper left corner (75 % red with one, at most 4 % without).
        red = edge = 0;
        for (int y = 2; y < height / 6; y += 2)
            for (int x = 2; x < width / 11; x += 2, ++edge) {
                const unsigned char* p = rgba + (static_cast<std::size_t>(y) * width + x) * 4;
                red += p[0] > 170 && p[1] < 70 && p[2] < 75;
            }
        if (red * 100 > edge * 50) return "a console's logo in the corner";
    }
    if (kind != kSquare && plain * 100 > count * 80) return "mostly one colour (" + std::to_string(plain * 100 / count) + " %)";
    return {};
}

// ---- What was decided for a game: <title ID>-art.json ----

// Per kind: which SteamGridDB candidate is shown (its index in the scored list), whether the
// player chose it (it is then never replaced), and whether the scores were too close to call.
inline constexpr int kOrder = 3; // 1: a background by the game's icon too (art_rank.h); 2: and those that tie are asked about; 3: not the same one cut another way
// Pictures downloaded earlier are kept when the app is updated. For an update that should fetch them again (the app makes
// another file of them, or chooses better), raise kMade by one and set the kinds meant to it here. Each is fetched once more then,
// a game's old one staying until the new one is there. What the player chose stays chosen; the player's own pictures are not touched.
// 1: backgrounds, as flat ones go out of focus little by little (behind_home.h).
inline constexpr int kMade = 1;
inline constexpr int kFetchAgainBelow[kKinds] = {0, 1, 0}; // by Kind: card, background, square
static_assert(kFetchAgainBelow[kCard] <= kMade && kFetchAgainBelow[kBackground] <= kMade && kFetchAgainBelow[kSquare] <= kMade);
struct ArtPick {
    int pick = 0;
    int picks = 0; // candidates that passed the checks, as far as known
    bool pinned = false;
    bool unsure = false;
    std::string url;
    std::time_t at = 0;
    std::string author; // of the picture at `url`
    std::vector<std::string> tied; // pictures as good as each other (the one shown first), until the player was asked
    int order = 0;      // the way it was chosen: kOrder, or an older one (its question is not asked any more)
    int made = 0;       // kMade of the app that fetched it
};
inline constexpr int kMatchRule = 1; // 1: without what is in brackets after the name, and a name of one word in its words too
struct ArtState {
    std::uint64_t game = 0;     // the SteamGridDB game, 0 while none is known
    std::string game_name;
    bool game_chosen = false;   // by the player (from the choices)
    std::vector<FoundGame> choices; // an unclear match: the games to choose from
    std::string match_why;
    std::time_t matched_at = 0; // when the name was last searched
    int match_rule = 0;         // the way it was (kMatchRule); by an older one without a game: searched again
    ArtPick kinds[kKinds];      // by Kind
};

inline std::string StatePath(const std::string& covers, std::uint64_t title_id) {
    return Folder(covers) + "/" + TitleKey(title_id) + "-art.json";
}
// A picture the player uploaded (Game settings > Art), converted: it comes before SteamGridDB's.
inline std::string UploadPath(const std::string& covers, std::uint64_t title_id, Kind kind) {
    return Kept(covers, title_id, std::string(kKindNames[kind]) + "-upload");
}

// The small pictures the player is shown to choose from, while ArtPick::tied has them.
inline std::string AskPath(const std::string& covers, std::uint64_t title_id, Kind kind, std::size_t at) {
    return Kept(covers, title_id, std::string(kKindNames[kind]) + "-ask-" + std::to_string(at));
}

// Takes the question back: its small pictures go.
inline void ForgetAsked(const std::string& covers, std::uint64_t title_id, Kind kind, ArtPick& pick) {
    for (std::size_t i = 0; i < pick.tied.size(); ++i) (void)std::remove(AskPath(covers, title_id, kind, i).c_str());
    pick.tied.clear();
}

inline ArtState LoadState(const std::string& covers, std::uint64_t title_id) {
    ArtState state;
    std::FILE* file = std::fopen(StatePath(covers, title_id).c_str(), "rb");
    if (!file) return state;
    std::string text;
    char buffer[4096];
    for (std::size_t got; (got = std::fread(buffer, 1, sizeof(buffer), file)) > 0 && text.size() < (1u << 20);)
        text.append(buffer, got);
    std::fclose(file);
    const auto document = nlohmann::json::parse(text, nullptr, false);
    if (document.is_discarded() || !document.is_object()) return state;
    state.game = document.value("game", std::uint64_t{0});
    state.game_name = document.value("game_name", std::string{});
    state.game_chosen = document.value("game_chosen", false);
    state.match_why = document.value("match_why", std::string{});
    state.matched_at = document.value("matched_at", std::int64_t{0});
    state.match_rule = document.value("match_rule", 0);
    if (const auto choices = document.find("choices"); choices != document.end() && choices->is_array())
        for (const auto& item : *choices)
            if (item.is_object())
                state.choices.push_back({item.value("id", std::uint64_t{0}), item.value("name", std::string{}),
                                         item.value("verified", false), item.value("year", 0)});
    for (const Kind kind : {kBackground, kCard, kSquare}) {
        const auto it = document.find(kKindNames[kind]);
        if (it == document.end() || !it->is_object()) continue;
        ArtPick& pick = state.kinds[kind];
        pick.pick = it->value("pick", 0);
        pick.picks = it->value("picks", 0);
        pick.pinned = it->value("pinned", false);
        pick.order = it->value("order", 0);
        pick.made = it->value("made", 0);
        pick.unsure = it->value("unsure", false);
        pick.url = it->value("url", std::string{});
        pick.author = it->value("author", std::string{});
        pick.at = it->value("at", std::int64_t{0});
        if (const auto tied = it->find("tied"); tied != it->end() && tied->is_array())
            for (const auto& url : *tied)
                if (url.is_string()) pick.tied.push_back(url.get<std::string>());
    }
    return state;
}

inline bool SaveState(const std::string& covers, std::uint64_t title_id, const ArtState& state) {
    nlohmann::json document = nlohmann::json::object();
    document["game"] = state.game;
    document["game_name"] = state.game_name;
    document["game_chosen"] = state.game_chosen;
    document["match_why"] = state.match_why;
    document["matched_at"] = static_cast<std::int64_t>(state.matched_at);
    document["match_rule"] = state.match_rule;
    document["choices"] = nlohmann::json::array();
    for (const FoundGame& game : state.choices)
        document["choices"].push_back({{"id", game.id}, {"name", game.name}, {"verified", game.verified}, {"year", game.year}});
    for (const Kind kind : {kBackground, kCard, kSquare}) {
        const ArtPick& pick = state.kinds[kind];
        document[kKindNames[kind]] = {{"pick", pick.pick},     {"picks", pick.picks}, {"pinned", pick.pinned}, {"order", pick.order}, {"made", pick.made},
                                      {"unsure", pick.unsure}, {"url", pick.url},     {"at", static_cast<std::int64_t>(pick.at)},
                                      {"author", pick.author}, {"tied", pick.tied}};
    }
    const std::string path = StatePath(covers, title_id), staged = path + ".new";
    std::FILE* file = std::fopen(staged.c_str(), "wb");
    if (!file) return false;
    const std::string text = document.dump(1);
    const bool ok = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    if (std::fclose(file) != 0 || !ok || std::rename(staged.c_str(), path.c_str()) != 0) {
        (void)std::remove(staged.c_str());
        return false;
    }
    return true;
}

// Whether an update asks for the game's downloaded picture of this kind once more (kFetchAgainBelow).
inline bool FetchAgain(const std::string& covers, std::uint64_t title_id, Kind kind, const ArtPick& pick) {
    if (pick.made >= kFetchAgainBelow[kind] || !UserPicture(covers, title_id, kind).empty() || Exists(UploadPath(covers, title_id, kind))) return false;
    return Exists(DownloadPath(covers, title_id, kind, kSteamGridDb)) || Exists(DownloadPath(covers, title_id, kind, kIiDb));
}

// Whether the automatic choice is not sure for the game: its SteamGridDB game is unclear, or the
// pictures of a kind it shows scored too close to call (and the player did not choose).
inline bool NeedsChoice(const ArtState& state) {
    if (state.game == 0 && !state.choices.empty()) return true;
    for (const Kind kind : {kBackground, kCard})
        if (state.kinds[kind].unsure && !state.kinds[kind].pinned) return true;
    return false;
}

// An API key as SteamGridDB gives them (32 hex digits); kept to letters and digits, at most 64.
inline bool ValidKey(std::string_view key) {
    if (key.size() > 64) return false;
    return std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isalnum(c) != 0; });
}

// Whether something pasted has a key's shape: long enough too (they are 32 today).
inline bool LooksLikeKey(std::string_view key) { return key.size() >= 32 && ValidKey(key); }

// A square is kept at the size of a tile's icon.
inline constexpr int kSquareSide = 512;

// The size a picture is kept at: the output's (the menu's 1920x1080 times its scale), no larger
// than the picture (cut to 16:9) itself.
inline void KeptSize(int width, int height, int output_width, int* out_width, int* out_height) {
    int crop_width = width;
    if (static_cast<long long>(width) * 9 > static_cast<long long>(height) * 16) crop_width = height * 16 / 9;
    *out_width = std::max(16, std::min(crop_width, output_width));
    *out_height = std::max(9, *out_width * 9 / 16);
}

// A card keeps its own shape (a banner is 16:9 or 2:1: cutting it would cut into the logo), at
// most the output's width and never larger than the picture.
inline void KeptCardSize(int width, int height, int output_width, int* out_width, int* out_height) {
    *out_width = std::max(16, std::min(width, output_width));
    *out_height = std::max(9, static_cast<int>(static_cast<long long>(height) * *out_width / std::max(1, width)));
}

} // namespace Eden::BackgroundArt
