// SPDX-License-Identifier: GPL-3.0-or-later
#include "behind_home.h"
#include "../nfs/nfs.h"
#include "../ntfs/ntfsfs.h"
#include "eden_services.h"
#include "character_folder.h"
#include "../home_art.h"
#include "../tile_art.h"
#include "../achievements/places.h"
#include "pe/gfx/image.hpp"

#include "assets_dir.h"
#include "files_copy.h"
#include "drive_move.h"
#include "game_move.h"
#include "save_copy.h"
#include "share_logs.h"
#include "background_art.h"
#include "joined_games.h"
#include "art_server.h"
#include "art_server_config.h"
#include "art_fetch.h"
#include "art_iidb.h"
#include "art_keep.h"
#include "art_order.h"
#include "art_upload.h"
#include "boot_watch.h"
#include "crash_report.h"
#include "diagnostics.h"
#include "multiplayer_logging.h"
#include "network/room.h"
#include "metadata_bridge.h"
#include "memory_size.h"
#include "mods.h"
#include "cheats_files.h"
#include "../leftovers.h"
#include "package_kind.h"
#include "app_user.h"
#include "profiles.h"
#include "update_notice.h"
#include "game_rates.h"
#include "video_presets.h"
#include "game_name.h"
#include "native_directory.h"
#include "extracted_game.h"
#include "pe/core/strings.hpp"
#include "radio_input.h"
#include "remote/backends.h"
#include "remote/http.h"
#include "remote/remote.h"
#include "remote/save_sync.h"
#include "save_sync_config.h"
#include "version.h"
#include "../system_keyboard.h"
#include "common/string_util.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <thread>
#include <stdexcept>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {

using pe::fill;
using pe::tr;

bool IsFile(const std::string& path) {
    struct stat info {};
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

// A game's update and DLC: "Update 1.2.0, 2 DLC"; brief leaves the word out ("v1.2.0, 2 DLC") for
// places with little room.
std::string AddOnSummary(uint64_t title_id, bool brief = false) {
    char update[64]{};
    unsigned dlc = 0;
    eden_game_addons(title_id, update, sizeof(update), &dlc);
    std::string text;
    if (update[0]) text = brief ? (update[0] == 'v' ? std::string{update} : "v" + std::string{update}) :
                                  fill(tr("Update {0}"), {update});
    if (dlc) text += (text.empty() ? "" : ", ") + fill(tr("{0} DLC"), {std::to_string(dlc)});
    return text;
}

// The language a game will use for the chosen one (Settings > Language), and a note when the game
// does not offer the choice and falls back to another language.
struct GameLanguage {
    std::string label;
    std::string note;
};
GameLanguage LanguageFor(const std::string& path, uint64_t title_id, int choice) {
    const int chosen = Eden::kLanguageSettings[choice];
    const int used = eden_game_language(path.c_str(), Eden::AssetsPath("keys").c_str(), title_id, chosen);
    GameLanguage result{tr(Eden::kLanguageLabels[choice]), {}};
    if (used == chosen) return result;
    result.label = tr("Another language");
    for (std::size_t i = 0; i < std::size(Eden::kLanguageSettings); ++i)
        if (Eden::kLanguageSettings[i] == used) result.label = tr(Eden::kLanguageLabels[i]);
    result.note = fill(tr("{0} not available"), {tr(Eden::kLanguageLabels[choice])});
    return result;
}

// Why a game did not start, as headless/main.cpp reports it. The reasons that are whole sentences
// are shown in the player's language; the others carry codes and file names and stay as they are.
// (tools/launcher/strings.py checks that main.cpp or crash_report.h still says these.)
constexpr const char* kLaunchErrors[] = {
    TR("The game's file is no longer there."),
    TR("The controller could not be set up. Start the game again."),
    TR("The graphics could not start. Try the other renderer in Settings, Video."),
    TR("There was not enough graphics memory. Lower the resolution in Settings, Video, then start the game again."),
    TR("The game's graphics stopped. Try the other renderer in Settings, Video, then start the game again."),
    TR("The game stopped unexpectedly. Start it again from the library."),
    // A crash on a guest core while the game started (crash_report.h, StartFailedNotice).
    TR("The game couldn't start because " EDEN_APP_NAME " crashed while running the game's code. A crash report was saved."),
    TR("The game couldn't start because " EDEN_APP_NAME " crashed while running the game's code with its mods. Try it with "
       "its mods switched off. A crash report was saved."),
};
std::string LaunchError(const std::string& reason) {
    std::string text = reason;
    for (const char* known : kLaunchErrors)
        if (reason == known) text = tr(known);
    // A reason without its own full stop gets one.
    if (!text.empty() && text.back() != '.' && text.back() != '!' && text.back() != '?') text += '.';
    return text;
}

// Names of the subfolders (folders = true) or regular files in path, sorted without regard
// to case. Unlike ReadNativeDirectory, an odd entry is skipped rather than failing the
// folder: the Game files browser walks the whole console filesystem.
std::vector<std::string> ListEntries(const std::string& path, bool folders, bool& ok) {
    ok = false;
    std::vector<std::string> names;
    const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) return names;
    std::vector<char> buffer(65536);
    for (;;) {
        const int count = sceKernelGetdents(fd, buffer.data(), static_cast<int>(buffer.size()));
        if (count == 0) { ok = true; break; }
        if (count < 0 || count > static_cast<int>(buffer.size())) break;
        for (std::size_t offset = 0; offset + offsetof(dirent, d_name) < static_cast<std::size_t>(count);) {
            uint16_t length;
            uint8_t type;
            std::memcpy(&length, buffer.data() + offset + offsetof(dirent, d_reclen), sizeof(length));
            std::memcpy(&type, buffer.data() + offset + offsetof(dirent, d_type), sizeof(type));
            if (length <= offsetof(dirent, d_name) || offset + length > static_cast<std::size_t>(count)) break;
            const char* name = buffer.data() + offset + offsetof(dirent, d_name);
            const std::string entry(name, strnlen(name, length - offsetof(dirent, d_name)));
            decltype(dirent::d_fileno) file_number; // 0: the gap a removed file leaves (native_directory.h)
            std::memcpy(&file_number, buffer.data() + offset + offsetof(dirent, d_fileno), sizeof(file_number));
            offset += length;
            if (file_number == 0 || entry.empty() || entry == "." || entry == "..") continue;
            bool is_folder = type == DT_DIR, is_file = type == DT_REG;
            if (type == DT_UNKNOWN || type == DT_LNK) {
                struct stat info {};
                const std::string full = path == "/" ? "/" + entry : path + "/" + entry;
                if (stat(full.c_str(), &info) != 0) continue;
                is_folder = S_ISDIR(info.st_mode);
                is_file = S_ISREG(info.st_mode);
            }
            if (folders ? is_folder : is_file) names.push_back(entry);
        }
    }
    close(fd);
    const auto lower = [](std::string text) {
        for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    };
    std::sort(names.begin(), names.end(), [&](const std::string& a, const std::string& b) {
        return lower(a) < lower(b);
    });
    return names;
}

std::string JoinPath(const std::string& directory, const std::string& name) {
    return directory == "/" ? "/" + name : directory + "/" + name;
}

// Files in directory with one of the (lower-case) extensions; -1 when it cannot be read.
int CountFiles(const std::string& directory, std::initializer_list<const char*> extensions) {
    bool ok = false;
    int count = 0;
    for (const auto& name : ListEntries(directory, false, ok)) {
        std::string lower = name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const char* extension : extensions)
            if (lower.size() > std::strlen(extension) && lower.ends_with(extension)) { ++count; break; }
    }
    return ok ? count : -1;
}

unsigned int HashPath(const std::string& path) {
    unsigned int hash = 2166136261u;
    for (const unsigned char byte : path) hash = (hash ^ byte) * 16777619u;
    return hash;
}

// A title from the file's name: without its extension and the tags dumps carry
// ("Name [0100...][v0]", "Name (USA)").
std::string CleanTitle(const std::string& filename) {
    std::string title = std::filesystem::path(filename).stem().string();
    if (title.rfind("[Game] ", 0) == 0) title.erase(0, 7);
    if (const auto tag = title.find_first_of("[("); tag != std::string::npos && tag > 0) title.erase(tag);
    while (!title.empty() && (title.back() == ' ' || title.back() == '_' || title.back() == '-')) title.pop_back();
    return title.empty() ? std::filesystem::path(filename).stem().string() : title;
}

// Covers are keyed by the ROM's file name, not its full path, so they survive a new game
// files folder.
std::string CoverPath(const std::string& filename) {
    char name[16]{};
    std::snprintf(name, sizeof(name), "/%08x.tga", HashPath(filename));
    return Eden::CoversDir() + name;
}

// The game's own name is kept beside its cover once the ROM has been read, so the home screen
// can name its games without opening them.
std::string NamePath(const std::string& filename) {
    char name[16]{};
    std::snprintf(name, sizeof(name), "/%08x.name", HashPath(filename));
    return Eden::CoversDir() + name;
}

std::string SavedTitle(const std::string& filename) {
    char text[513]{};
    if (std::FILE* file = std::fopen(NamePath(filename).c_str(), "rb")) {
        const std::size_t size = std::fread(text, 1, sizeof(text) - 1, file);
        std::fclose(file);
        text[size] = '\0';
    }
    return text;
}

void SaveTitle(const std::string& filename, const std::string& title) {
    if (title.empty() || SavedTitle(filename) == title) return;
    const std::string path = NamePath(filename);
    const std::string staged = path + ".new";
    std::FILE* file = std::fopen(staged.c_str(), "wb");
    if (!file) return;
    const bool written = std::fwrite(title.data(), 1, title.size(), file) == title.size();
    if (std::fclose(file) != 0 || !written || std::rename(staged.c_str(), path.c_str()) != 0)
        (void)std::remove(staged.c_str());
}

// The name kept for a game, when it is one that can be shown (game_name.h: an earlier version
// kept whatever the game's first name held), else the name its file gives.
std::string GameTitle(const std::string& filename) {
    const std::string saved = SavedTitle(filename);
    return Eden::UsableName(saved) ? Eden::PlainName(saved) : CleanTitle(filename);
}

// A game's file in roms/. A game that is a folder (exefs/ and romfs/, extracted) is listed as "<folder>.dir" and
// is started from its exefs/main: Eden then loads the folder, and finds romfs/ next to exefs/. The folder is
// in roms/ or on an NFS share (nfs_alias_target).
// The games on USB and NTFS disks: a file name in the library -> the path of the game (its file, or the exefs/main of
// a folder), found by UsbGames. They are shown with the games of roms/, and RomPath gives their real path.
static std::mutex g_shelf_mutex;
static std::map<std::string, std::string> g_shelf;
static bool ShelfPath(const std::string& file, std::string& path) {
    const std::lock_guard lock(g_shelf_mutex);
    const auto found = g_shelf.find(file);
    if (found == g_shelf.end()) return false;
    path = found->second;
    return true;
}

static bool IsFolderGame(const std::string& file) { return file.size() > 4 && file.ends_with(".dir"); }
// A game whose files are encrypted (.nsp, .xci): it needs prod.keys, and the firmware they are
// checked with. NUP containers and extracted game folders (.dir) hold unencrypted ExeFS and
// RomFS, which start without either.
static bool IsEncryptedGame(const std::string& file) {
    std::string extension = file.size() > 4 ? file.substr(file.size() - 4) : std::string{};
    for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return extension != ".nup" && extension != ".dir";
}
static std::string RomPath(const std::string& file) {
    if (std::string shelf; ShelfPath(file, shelf)) return shelf;
    if (IsFolderGame(file)) {
        const std::string local = Eden::ExtractedGameMain(Eden::AssetsPath("roms/" + file.substr(0, file.size() - 4)));
        if (!local.empty()) return local;
        char shared[NFS_PATH_MAX];
        if (nfs_alias_target(file.c_str(), shared, sizeof(shared))) return shared;
    }
    return Eden::AssetsPath("roms/" + Eden::JoinedGames::Mine().Now(file));
}

// A game file of the Library: its name says so (ValidRomFilename), and one without an extension is
// an NSP or XCI by its first bytes (package_kind.h).
static bool IsGameFile(const std::string& name, const std::string& path) {
    if (!Eden::ValidRomFilename(name)) return false;
    if (name.find('.') != std::string::npos) return true;
    const auto kind = Eden::Package::Sniff(path);
    return kind == Eden::Package::Kind::nsp || kind == Eden::Package::Kind::xci;
}

bool WriteCover(const std::string& encoded, const std::string& path);

// The first of these pictures that can be read, written as a cover to `path`.
bool CoverOfFiles(const std::vector<std::string>& pictures, const std::string& path) {
    for (const std::string& picture : pictures) {
        if (!Eden::FileExists(picture)) continue;
        std::string encoded;
        if (std::FILE* file = std::fopen(picture.c_str(), "rb")) {
            char buffer[65536];
            for (std::size_t got; (got = std::fread(buffer, 1, sizeof(buffer), file)) > 0;)
                encoded.append(buffer, got);
            std::fclose(file);
        }
        if (!encoded.empty() && WriteCover(encoded, path)) return true;
    }
    return false;
}

// A game's cover after its metadata was read into `staged` (`metadata`: what that read found), as
// every screen shows it: the player's own picture beside it (tile_art.h, OwnSquares), else the game's own
// icon, else the cover kept from before (an earlier read, with keys that are gone now). The kept cover is replaced in one step:
// the menu may be loading the old one right now. Empty when the game has none.
std::string SettleCover(const std::string& filename, const std::string& rom, const std::string& staged, int metadata) {
    const std::string cover = CoverPath(filename);
    const std::string folder = IsFolderGame(filename) ? Eden::TileArt::FolderOf(rom) : std::string{};
    const bool found = CoverOfFiles(Eden::TileArt::OwnSquares(folder.empty() ? rom : folder, !folder.empty()), staged) ||
                       (metadata & EDEN_METADATA_COVER) ||
                       (!folder.empty() && CoverOfFiles(Eden::TileArt::FolderIcons(folder), staged));
    if (staged != cover) {
        if (found && std::rename(staged.c_str(), cover.c_str()) == 0) return cover;
        (void)std::remove(staged.c_str());
    } else if (found) {
        return cover;
    }
    if (!Eden::FileExists(cover)) {
        Eden::Report("cover", ("No cover extracted from " + Eden::NamelessFile(filename)).c_str());
        return {};
    }
    return cover;
}

// The cached cover of a ROM, extracted from it when missing; empty when it has none. The home
// screen's covers; the Library's list reads its games the same way (games(), SettleCover).
std::string EnsureCover(const std::string& filename, std::string* title = nullptr) {
    const std::string cover = CoverPath(filename);
    if (Eden::FileExists(cover) && !title) return cover;
    const std::string rom = RomPath(filename);
    if (!Eden::FileExists(rom)) return {};
    (void)mkdir(Eden::CoversDir().c_str(), 0777);
    char extracted[513]{};
    const int metadata = eden_extract_game_metadata(rom.c_str(), Eden::AssetsPath("keys").c_str(), cover.c_str(),
                                                    extracted, sizeof(extracted));
    if (metadata & EDEN_METADATA_TITLE) {
        SaveTitle(filename, extracted);
        if (title) *title = extracted;
    }
    return SettleCover(filename, rom, cover, metadata);
}

// The names of the download sources, by their keys.
std::map<std::string, std::string> SourceNames() {
    std::map<std::string, std::string> names;
    if (Eden::FilesystemAccess())
        for (const Eden::Remote::SourceStatus& source : Eden::Remote::Current().sources) names[source.key] = source.name;
    return names;
}

// "6.4 GB", "512.0 MB".
std::string SizeLabel(double bytes) {
    char size[32];
    if (bytes >= 1073741824.0) std::snprintf(size, sizeof(size), "%.1f GB", bytes / 1073741824.0);
    else std::snprintf(size, sizeof(size), "%.1f MB", bytes / 1048576.0);
    return size;
}

// The folders and files in a folder, read the console's way (ListEntries).
std::vector<std::string> ListFolder(const std::string& folder) {
    bool ok = false;
    std::vector<std::string> names = ListEntries(folder, true, ok);
    for (std::string& name : ListEntries(folder, false, ok)) names.push_back(std::move(name));
    return names;
}

bool WriteCover(const std::string& encoded, const std::string& path) {
    return eden_write_cover_tga(reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size(), path.c_str()) != 0;
}

// libSceSystemService: opens the console's browser at an address; the second argument may be null (as
// the PS5 payload SDK's samples/browser calls it). 0 when it did.
extern "C" int sceSystemServiceLaunchWebBrowser(const char* uri, void* options);
int CountInstalledGames() {
    std::error_code error;
    const auto entries = Eden::ReadNativeDirectory(Eden::AssetsPath("roms"), error);
    if (error) return 0;
    int count = 0;
    for (const auto& entry : entries) {
        const std::string filename = entry.path().filename().string();
        if ((IsGameFile(filename, RomPath(filename)) && IsFile(RomPath(filename))) ||
            !Eden::ExtractedGameMain(entry.path().string()).empty()) ++count;
    }
    return count;
}

// The labels of a setting, in the player's language (tools/launcher/strings.py lists them).
template <std::size_t N>
std::vector<std::string> Labels(const char* const (&values)[N]) {
    std::vector<std::string> labels;
    for (const char* value : values) labels.emplace_back(tr(value));
    return labels;
}

// What is missing from the setup, as metadata_bridge.cpp words it, in the player's language. Each
// message is one of these texts, with a folder or a code where it says {0}.
std::string SetupMessage(const std::string& english) {
    static constexpr const char* kMessages[] = {
        TR("Missing or empty keys/prod.keys in {0}."),
        TR("prod.keys lacks a key that every game needs. Dump your keys again."),
        TR("Cannot read firmware/ in {0}. Copy the unpacked firmware files (.nca) there."),
        TR("A firmware file cannot be read. Dump your firmware again and copy it over."),
        TR("The firmware could not be checked (code {0}). Your prod.keys may be older than your firmware."),
        TR("No firmware NCAs found in {0}."),
        TR("The firmware is incomplete: its version cannot be read. Copy the whole firmware dump."),
        TR("Your keys or firmware could not be read. Check that both were copied whole."),
    };
    for (const std::string_view pattern : kMessages) {
        const std::size_t hole = pattern.find("{0}");
        if (hole == std::string_view::npos) {
            if (english == pattern) return tr(english);
            continue;
        }
        const std::string_view before = pattern.substr(0, hole);
        const std::string_view after = pattern.substr(hole + 3);
        if (english.size() >= before.size() + after.size() && english.starts_with(before) &&
            english.ends_with(after))
            return fill(tr(std::string(pattern)),
                        {std::string_view{english}.substr(before.size(),
                                                           english.size() - before.size() - after.size())});
    }
    return english;
}

} // namespace

namespace {
// The PS5's users who are signed in (app_user.h: who started the app).
struct LoginUsers {
    int id[4];
};
extern "C" int sceUserServiceGetLoginUserIdList(LoginUsers* list);

// The names a profile can take: the signed-in PS5 users', then "User 1" to "User 8".
std::vector<std::string> ProfileNames() {
    std::vector<std::string> names;
    LoginUsers users{{-1, -1, -1, -1}};
    if (sceUserServiceGetLoginUserIdList(&users) >= 0) {
        for (const int user : users.id) {
            char name[17]{};
            if (user < 0 || sceUserServiceGetUserName(user, name, sizeof(name)) < 0 || name[0] == '\0') continue;
            if (std::find(names.begin(), names.end(), name) == names.end()) names.emplace_back(name);
        }
    }
    for (int number = 1; number <= static_cast<int>(Eden::Profiles::kMax); ++number) {
        const std::string name = "User " + std::to_string(number);
        if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
    }
    return names;
}

// save-sync.json follows the profiles: an entry for each, in their order, with their names
// (save_sync_config.h). Only with filesystem access, where the remote config folder is.
void KeepSaveSyncFile(const std::vector<Eden::Profiles::Profile>& profiles) {
    if (!Eden::FilesystemAccess() || profiles.empty()) return;
    std::vector<Eden::SaveSync::Owner> owners;
    for (const auto& profile : profiles) owners.push_back({profile.Key(), profile.name});
    if (!Eden::SaveSync::Reconcile(owners))
        Eden::Report("save sync", "save-sync.json is not readable as JSON: it is left as it is");
}

// ---- save sync ----

std::string SyncFolder() { return Eden::ConfigFile("remote") + "/save-sync"; }
// The games whose save data is still to be synced after they were played, by profile.
std::string PendingFile() { return SyncFolder() + "/pending.json"; }

// A field of a JSON object as text; empty when it is not there or no text (save-sync.json and
// sources.json are edited by hand).
std::string TextOf(const nlohmann::json& object, const char* key) {
    if (!object.is_object()) return {};
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string{};
}
std::string TextOf(const Eden::SaveSync::Json& object, const char* key) {
    if (!object.is_object()) return {};
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string{};
}

// A profile's entry in save-sync.json when it names a backend: what syncs its save data.
struct SyncSetup {
    std::string type;
    nlohmann::json settings;
    bool automatic = true;
};
bool SyncSetupOf(const std::string& profile, SyncSetup* setup) {
    if (!Eden::FilesystemAccess() || profile.empty()) return false;
    const Eden::SaveSync::Config config = Eden::SaveSync::Read();
    const Eden::SaveSync::Entry* entry = config.readable ? Eden::SaveSync::Find(config, profile) : nullptr;
    if (entry == nullptr || entry->type.empty()) return false;
    setup->type = entry->type;
    setup->settings = nlohmann::json::parse(entry->settings.dump(), nullptr, false);
    setup->automatic = config.automatic;
    return true;
}

// The names in a save folder (SaveArchive::Lister): false when it cannot be read whole.
bool ListSaveFolder(const std::string& folder, std::vector<std::string>* names) {
    bool ok = false;
    *names = ListEntries(folder, true, ok);
    if (!ok) return false;
    std::vector<std::string> files = ListEntries(folder, false, ok);
    names->insert(names->end(), files.begin(), files.end());
    return ok;
}

std::vector<std::pair<std::string, std::string>> ReadPending() {
    std::vector<std::pair<std::string, std::string>> pending;
    std::string text;
    if (!Eden::Settings::ReadFile(PendingFile(), text)) return pending;
    const nlohmann::json list = nlohmann::json::parse(text, nullptr, false);
    if (!list.is_array()) return pending;
    for (const nlohmann::json& item : list)
        if (!TextOf(item, "profile").empty() && !TextOf(item, "file").empty())
            pending.emplace_back(TextOf(item, "profile"), TextOf(item, "file"));
    return pending;
}

void WritePending(const std::vector<std::pair<std::string, std::string>>& pending) {
    if (pending.empty()) {
        (void)std::remove(PendingFile().c_str());
        return;
    }
    nlohmann::json list = nlohmann::json::array();
    for (const auto& [profile, file] : pending) list.push_back({{"profile", profile}, {"file", file}});
    std::error_code ignored;
    std::filesystem::create_directories(SyncFolder(), ignored);
    (void)Eden::Settings::WriteFile(PendingFile(), list.dump(2) + "\n");
}

// The servers a profile can be paired with: the download sources whose kind of server can pair,
// with what their entry in save-sync.json starts from (the type, the address, the platform).
struct PairSource {
    std::string name;
    std::string address;
    nlohmann::json settings;
    const Eden::Remote::Pairing* pairing = nullptr;
};
std::vector<PairSource> PairSources() {
    std::vector<PairSource> list;
    std::string text;
    if (!Eden::FilesystemAccess() || !Eden::Settings::ReadFile(Eden::ConfigFile("remote") + "/sources.json", text))
        return list;
    const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
    if (!document.is_object() || !document.contains("sources") || !document["sources"].is_array()) return list;
    for (const nlohmann::json& source : document["sources"]) {
        if (!source.is_object()) continue;
        // sources.json is written by hand: a field that is no text is not there.
        const std::string type = TextOf(source, "type");
        const std::string url = TextOf(source, "url");
        const Eden::Remote::Backend* backend = Eden::Remote::FindBackend(type);
        if (url.empty() || backend == nullptr || backend->saves == nullptr || backend->pairing == nullptr) continue;
        PairSource item;
        item.name = TextOf(source, "name").empty() ? type : TextOf(source, "name");
        item.address = url;
        item.settings = {{"type", type}, {"url", url}};
        if (source.contains("platform")) item.settings["platform"] = source["platform"];
        item.pairing = backend->pairing;
        list.push_back(std::move(item));
    }
    return list;
}

std::string CurrentProfile(int user) {
    const auto who = Eden::Profiles::Resolve(user);
    return who.profiles.empty() ? std::string{} : who.profiles[static_cast<std::size_t>(who.current)].Key();
}

std::string ProfileName(const std::string& key) {
    for (const auto& profile : Eden::Profiles::Read())
        if (profile.Key() == key) return profile.name;
    return {};
}
} // namespace

Eden::Multiplayer::Snapshot EdenServices::room_status() { return rooms_.GetSnapshot(); }
Eden::Multiplayer::RoomDirectory EdenServices::public_rooms(const std::atomic<bool>& stop) {
    return Eden::Multiplayer::FetchRoomDirectory(Network::network_version, stop);
}
Eden::Multiplayer::Connection EdenServices::room_connection() {
    auto result = Eden::LoadRoomConnection();
    if (result.nickname.empty()) result.nickname = "PlayerPS5";
    return result;
}
bool EdenServices::connect_room(const Eden::Multiplayer::Connection& connection) {
    if (!Eden::SaveRoomConnection(connection)) return false;
    return rooms_.Connect(connection);
}
void EdenServices::remember_room(const Eden::Multiplayer::Connection& connection, bool private_room) {
    if (private_room) {
        (void)Eden::SaveRoomConnection(connection);
        return;
    }
    auto saved = Eden::LoadRoomConnection();
    if (saved.nickname == connection.nickname) return;
    saved.nickname = connection.nickname;
    (void)Eden::SaveRoomConnection(saved);
}
bool EdenServices::connect_public_room(const Eden::Multiplayer::Connection& connection) {
    remember_room(connection, false);
    return rooms_.Connect(connection);
}
void EdenServices::leave_room() { rooms_.Leave(); }
bool EdenServices::can_launch_game() {
    const auto phase = rooms_.GetSnapshot().phase;
    return phase == Eden::Multiplayer::Phase::Idle || phase == Eden::Multiplayer::Phase::Connected;
}
std::optional<std::string> EdenServices::room_text(int field, const std::string& initial,
                                                const std::atomic<bool>& stop) {
    if (field < 0 || field > 3) return std::nullopt;
    const char16_t* titles[]{u"Room address", u"UDP port", u"Nickname", u"Room password"};
    const std::size_t limits[]{253, 5, 20, 128};
    Eden::TextRequest request;
    request.title = titles[field];
    request.initial = Common::UTF8ToUTF16(initial);
    request.max_length = limits[field];
    request.numbers = field == 1;
    request.password = field == 3;
    const auto answer = Eden::AskSystemKeyboard(request, stop);
    if (answer.outcome == Eden::TextOutcome::unavailable)
        throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != Eden::TextOutcome::accepted) return std::nullopt;
    return Common::UTF16ToUTF8(answer.text);
}

std::optional<std::string> EdenServices::ask_search(const std::string& initial, const std::atomic<bool>& stop) {
    Eden::TextRequest request;
    request.title = u"Search by name";
    request.initial = Common::UTF8ToUTF16(initial);
    request.max_length = 40;
    const auto answer = Eden::AskSystemKeyboard(request, stop);
    if (answer.outcome == Eden::TextOutcome::unavailable)
        throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != Eden::TextOutcome::accepted) return std::nullopt;
    return Common::UTF16ToUTF8(answer.text);
}

std::optional<std::int64_t> EdenServices::ask_seed(std::int64_t current, const std::atomic<bool>& stop) {
    Eden::TextRequest request;
    request.title = u"RNG seed";
    request.initial = Common::UTF8ToUTF16(current >= 0 ? std::to_string(current) : std::string{});
    request.max_length = 10;  // 4294967295
    request.numbers = true;
    const auto answer = Eden::AskSystemKeyboard(request, stop);
    if (answer.outcome == Eden::TextOutcome::unavailable)
        throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != Eden::TextOutcome::accepted) return std::nullopt;
    return Eden::RngSeedFromText(Common::UTF16ToUTF8(answer.text));
}

bool EdenServices::game_needs_prepare(const std::string& file) {
    // Only a game on an NFS share is read first: a USB or NTFS disk answers at once.
    return IsFolderGame(file) && RomPath(file).rfind("/nfs/", 0) == 0;
}

// A game folder on a share is listed from its root, folder by folder: each answer is kept (nfs.cpp), so the emulator's
// own walk of it afterwards asks the server for nothing. The files seen in the end are written down: the next reading
// of this game knows how far it has to go (`expected`, 0 when it does not know).
static std::string TotalFile(const std::string& root) {
    std::uint64_t hash = 1469598103934665603ull;
    for (const unsigned char c : root) hash = (hash ^ c) * 1099511628211ull;
    char name[40];
    std::snprintf(name, sizeof(name), "/%016llx.total", static_cast<unsigned long long>(hash));
    return Eden::ConfigDir() + "/nfs-index" + name;
}

bool EdenServices::prepare_game(const std::string& file, const std::atomic<bool>& stop, std::atomic<unsigned>& folders,
                                std::atomic<unsigned>& files, std::atomic<unsigned>& expected) {
    std::string root = RomPath(file); // <game>/exefs/main
    for (int up = 0; up < 2; ++up) {
        const auto slash = root.rfind('/');
        if (slash == std::string::npos) return true;
        root.resize(slash);
    }
    if (std::filesystem::path(root).filename() == "base")
        root = std::filesystem::path(root).parent_path().string();
    // A game that brings its index (made on the PC) needs no reading at all.
    if (const int indexed = nfs_load_index(root.c_str()); indexed >= 0) {
        files = static_cast<unsigned>(indexed);
        expected = files.load();
        ++folders;
        return !stop;
    }
    if (FILE* known = std::fopen(TotalFile(root).c_str(), "r")) {
        unsigned total = 0;
        if (std::fscanf(known, "%u", &total) == 1) expected = total;
        std::fclose(known);
    }
    struct Walk {
        std::vector<std::string> subfolders;
        std::atomic<unsigned>* files;
    };
    // While a folder is being read (one call, which for a folder of tens of thousands of files is minutes) the count
    // follows the entries as they arrive.
    std::atomic<unsigned> counted{0};
    std::atomic<unsigned long long> since{nfs_entries_seen()};
    std::atomic<bool> reading{true};
    std::thread live([&] {
        while (reading) {
            files = counted + static_cast<unsigned>(nfs_entries_seen() - since);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
    });
    struct StopLive {
        std::atomic<bool>& reading;
        std::thread& live;
        ~StopLive() { reading = false; live.join(); }
    } stop_live{reading, live};
    std::vector<std::string> pending{root};
    bool whole = true;
    while (!pending.empty() && !stop) {
        const std::string folder = pending.back();
        pending.pop_back();
        std::atomic<unsigned> listed{0};
        Walk walk{{}, &listed};
        since = nfs_entries_seen();
        const int count = nfs_list_each(folder.c_str(), [](void* user, const char* name, unsigned long long, int dir) {
            Walk* walk = static_cast<Walk*>(user);
            if (dir) walk->subfolders.emplace_back(name);
            else ++*walk->files;
        }, &walk);
        counted += listed;
        since = nfs_entries_seen();
        files = counted.load();
        ++folders;
        if (count < 0) {
            Eden::Report("nfs", ("Could not list " + folder).c_str());
            whole = false;
            break; // the game is started anyway: what is wrong shows there
        }
        for (const std::string& name : walk.subfolders) pending.push_back(folder + "/" + name);
    }
    if (whole && !stop && pending.empty()) {
        (void)mkdir((Eden::ConfigDir() + "/nfs-index").c_str(), 0777);
        if (FILE* total = std::fopen(TotalFile(root).c_str(), "w")) {
            std::fprintf(total, "%u\n", counted.load());
            std::fclose(total);
        }
    }
    return !stop;
}

static std::string ReadNfsText();

std::string EdenServices::nfs_shares() { return ReadNfsText(); }

// The keyboard for the addresses (several go separated by ';'), then the connection: the shares are kept, mounted and
// the player is told how it went.
std::optional<pe::ui::Services::NfsResult> EdenServices::edit_nfs_shares(const std::atomic<bool>& stop) {
    std::string current = ReadNfsText();
    std::replace(current.begin(), current.end(), '\n', ';');
    Eden::TextRequest request;
    request.title = u"NFS shares";
    request.placeholder = u"nfs://192.168.1.20/roms";
    // Nothing kept yet: the keyboard starts from an address to edit.
    request.initial = Common::UTF8ToUTF16(current.empty() ? std::string{"nfs://192.168.1.20/games"} : current);
    request.max_length = 400;
    const auto answer = Eden::AskSystemKeyboard(request, stop);
    if (answer.outcome == Eden::TextOutcome::unavailable)
        throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != Eden::TextOutcome::accepted) return std::nullopt;
    const std::string text = Common::UTF16ToUTF8(answer.text);
    NfsResult result;
    // A connection from an earlier start may still be going: the new list waits for it.
    for (int waited = 0; nfs_mount_running() && waited < 200 && !stop; ++waited)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    char error[512]{};
    if (!nfs_set_shares(text.c_str(), error, sizeof(error))) {
        const char* reason = std::strchr(error, '\t');
        result.shares = ReadNfsText();
        result.message = std::string{tr("NFS share not saved:")} + " " + (reason ? reason + 1 : error);
        return result;
    }
    // Kept as lines, as the file is read.
    std::string lines = text;
    std::replace(lines.begin(), lines.end(), ';', '\n');
    std::string kept;
    for (std::size_t start = 0; start <= lines.size();) {
        const std::size_t end = std::min(lines.find('\n', start), lines.size());
        std::string line = lines.substr(start, end - start);
        start = end + 1;
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos) continue;
        line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
        kept += (kept.empty() ? "" : "\n") + line;
    }
    (void)mkdir(Eden::ConfigDir().c_str(), 0777);
    const std::string path = Eden::ConfigFile("nfs.txt");
    if (kept.empty()) {
        (void)std::remove(path.c_str());
    } else if (FILE* file = std::fopen(path.c_str(), "w")) {
        std::fputs((kept + "\n").c_str(), file);
        std::fclose(file);
    } else {
        result.message = tr("Could not save. Please try again.");
        return result;
    }
    result.shares = kept;
    if (kept.empty()) {
        result.ok = true;
        result.message = tr("NFS shares removed.");
        return result;
    }
    nfs_mount_begin(8000);
    for (int waited = 0; (waited < 5 || nfs_mount_running()) && waited < 200 && !stop; ++waited)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    char detail[512]{};
    const int why = nfs_first_failure(detail, sizeof(detail));
    switch (why) {
    case NFS_FAIL_NONE: result.ok = true; result.message = tr("NFS share connected."); break;
    case NFS_FAIL_NO_ANSWER: result.message = tr("NFS share not connected: the server did not answer."); break;
    case NFS_FAIL_REFUSED: result.message = tr("NFS share not connected: the server refused to open the folder."); break;
    case NFS_FAIL_NO_FOLDER: result.message = tr("NFS share not connected: the folder is not on the server."); break;
    case NFS_FAIL_CONNECT:
        result.message = tr("NFS share not connected: the connection was refused or could not be made.");
        break;
    case NFS_FAIL_CLOSED: result.message = tr("NFS share not connected: the server closed the connection."); break;
    case NFS_FAIL_NAME: result.message = tr("NFS share not connected: the server's name could not be found."); break;
    case NFS_FAIL_DENIED:
        result.message = tr("NFS share not connected: the server denies access to this console.");
        break;
    case NFS_FAIL_NOT_EXPORTED:
        result.message = std::string{tr("NFS share not connected: the server does not share that folder. It shares:")} +
                         " " + detail;
        break;
    default: result.message = std::string{tr("NFS share not connected:")} + " " + detail; break;
    }
    return result;
}

static void StartNfs();

EdenServices::EdenServices(std::string launch_error, Eden::Multiplayer::RoomClient& rooms)
    : rooms_(rooms), launch_error_(std::move(launch_error)) {
    (void)mkdir(Eden::ConfigDir().c_str(), 0777);
    // Who is playing (profiles.h): the profile this PS5 user chose last, else the one chosen last.
    const Eden::AppUser& started_by = Eden::SettleAppUser();
    user_ = started_by.id;
    using Arrival = Eden::Profiles::Arrival;
    if (static bool said = false; !std::exchange(said, true) && !started_by.carried &&
                                  (started_by.arrival == Arrival::made || started_by.arrival == Arrival::full))
        arrival_ = {started_by.arrival == Arrival::made ? pe::ui::ProfileArrival::What::made
                                                        : pe::ui::ProfileArrival::What::full, started_by.name};
    const auto who = Eden::Profiles::Resolve(user_);
    if (!who.profiles.empty())
        Eden::Report("profile", (std::to_string(who.current + 1) + " of " + std::to_string(who.profiles.size())).c_str());
    KeepSaveSyncFile(who.profiles);
    Eden::Leftovers::Watch(true); // a drive that appears is swept (leftovers.h)
    art_upload_.SetHelper(Eden::AppFile("page-helper.elf"), 9021);
    StartNfs();
    setup_ = eden_startup_error();
    Eden::Report("setup", setup_.empty() ? "Keys and firmware startup checks passed" : setup_.c_str());
    // The download sources' games and the download queue (remote/remote.h): only with filesystem access,
    // where the game files folder can be written.
    if (Eden::FilesystemAccess())
        Eden::Remote::Start({Eden::ConfigFile("remote"), Eden::CoversDir(), Eden::AssetsPath("roms"),
                             Eden::AssetsPath("updates"), Eden::AssetsPath(".remote-downloads")},
                            WriteCover, ListFolder);
    LoadHomeTiles();
    StartSpace();
    // The games played since their save data was last synced after them.
    if (Eden::FilesystemAccess()) {
        std::vector<SyncJob> jobs;
        for (const auto& [profile, file] : ReadPending()) jobs.push_back({profile, file});
        if (!jobs.empty()) StartSync(std::move(jobs), false);
    }
    // The PS5 home screen's pictures as Settings has the app's background and look (home_art.h).
    HomeArt(HomePictureNow(false), preferences().surfaces);
}

// Which picture the PS5 home screen is to show: one for the console, the App background somebody chose last.
std::string EdenServices::HomePictureNow(bool chosen) {
    auto app = Eden::Settings::LoadAppWide(Eden::SettingsFile());
    const std::string picture = Eden::Settings::HomePicture(app, Eden::LoadPreferences().background, chosen);
    (void)Eden::Settings::SaveAppWide(app, Eden::SettingsFile());
    return picture;
}

// The console's copies of the app's home screen pictures, made to match on a thread of its own
// (the latest choice wins; a change while it runs is done after).
void EdenServices::HomeArt(const std::string& picture, const std::string& look) {
    const std::lock_guard lock(home_art_lock_);
    const std::pair wanted{picture, look};
    if (wanted == home_art_wanted_) return; // asked for already: its line is in the log
    if (!Eden::FilesystemAccess()) {
        home_art_wanted_ = wanted;
        Eden::Report("home art", "No filesystem access: the home screen's pictures stay as they are");
        return;
    }
    home_art_wanted_ = wanted;
    if (home_art_running_) return;
    if (home_art_thread_) {
        pthread_join(*home_art_thread_, nullptr);
        home_art_thread_.reset();
    }
    pthread_attr_t attributes;
    pthread_t thread{};
    bool made = pthread_attr_init(&attributes) == 0;
    if (made) {
        made = pthread_attr_setstacksize(&attributes, 1u << 20) == 0 &&
               pthread_create(&thread, &attributes, [](void* self) -> void* {
                   static_cast<EdenServices*>(self)->HomeArtSync();
                   return nullptr;
               }, this) == 0;
        pthread_attr_destroy(&attributes);
    }
    if (made) {
        home_art_thread_ = thread;
        home_art_running_ = true;
    } else {
        Eden::Report("home art", "The thread could not start");
        home_art_wanted_ = {};
    }
}

void EdenServices::HomeArtSync() try {
#if defined(PS5_NATIVE)
    // Below everything else the console runs.
    int policy = 0;
    sched_param param{};
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
        param.sched_priority = 767;
        pthread_setschedparam(pthread_self(), policy, &param);
    }
#endif
    const Eden::HomeArt::Paths paths{Eden::AppDir(), "/user", Eden::HomeTiles::kAppTitleId,
                                     Eden::ConfigFile("home-art.txt"), Eden::DataDir() + "/home-art"};
    const Eden::HomeArt::Decode decode = [](const std::string& path, Eden::HomeArt::Picture* out) {
        pe::gfx::Image image;
        if (!pe::gfx::load_jpeg(path, &image)) return false;
        *out = {image.width, image.height, std::move(image.rgba)};
        return true;
    };
    const Eden::HomeArt::Log log = [](const std::string& line) {
        Eden::Report("home art", line.c_str());
        std::fflush(stderr);
    };
    // What runs outside the app's sandbox, where /user is (home_art_helper.h). It is sent only when
    // there is something to copy.
    const std::string program = Eden::AppFile("page-helper.elf");
    Eden::HomeArt::Helper helper;
    helper.stopping = [this] { return home_art_stop_.load(); };
    helper.ask = [&](const std::string& staging) {
        return Eden::HomeArt::AskHelper(program, 9021, staging, helper.stopping);
    };
    helper.unreachable = home_art_no_helper_;
    for (std::pair<std::string, std::string> done;;) {
        std::pair<std::string, std::string> wanted;
        {
            const std::lock_guard lock(home_art_lock_);
            if (home_art_wanted_ == done || home_art_stop_) {
                home_art_running_ = false;
                return;
            }
            wanted = home_art_wanted_;
        }
        Eden::HomeArt::Sync(paths, wanted.first, wanted.second, decode, log, [] { sched_yield(); }, helper);
        home_art_no_helper_ = helper.unreachable;
        done = wanted;
    }
} catch (const std::exception& error) {
    Eden::Report("home art", error.what());
    const std::lock_guard lock(home_art_lock_);
    home_art_running_ = false;
}

EdenServices::~EdenServices() {
    {
        const std::lock_guard lock(home_art_lock_);
        home_art_stop_ = true;
    }
    if (home_art_thread_) pthread_join(*home_art_thread_, nullptr); // it stops at its next step
    art_upload_.Stop(); // its picture would be kept by this object
    browser_.reset(); // its threads stop
    checker_.reset();
    if (jobs_) jobs_->Stop(); // no long job while a game runs
    space_.reset();
    jobs_.reset();
    Eden::Leftovers::Watch(false); // a game may start
    if (Eden::FilesystemAccess()) Eden::Remote::Stop();
    {
        const std::lock_guard lock(sync_lock_);
        sync_stop_ = true;
    }
    sync_changed_.notify_all();
    if (sync_thread_.joinable()) sync_thread_.join();
    pair_stop_ = true;
    if (pair_thread_.joinable()) pair_thread_.join();
    // The tiles: what is not done yet is done the next time the library is read.
    home_stop_ = true;
    {
        std::unique_lock lock(home_lock_);
        home_done_.wait(lock, [this] { return !home_running_; });
    }
    // The background art: a download under way stops (http.h's stop); what is missing is fetched
    // the next time the library is read.
    art_stop_ = true;
    {
        std::unique_lock lock(art_lock_);
        art_done_.wait(lock, [this] { return !art_running_; });
    }
}

pe::ui::Home EdenServices::home() {
    const std::lock_guard lock(bridge_);
    play_times_read_ = false; // the play time is read again with the home screen
    pe::ui::Home home;
    // Keys and firmware are only needed by encrypted games (IsEncryptedGame): without them the
    // library still lists every game and the unencrypted ones start.
    home.setup_ready = Eden::FilesystemAccess();
    home.keys_ready = setup_.empty();
    if (!Eden::FilesystemAccess()) {
        // No data is kept anywhere else (storage_paths.h): say so, and start nothing.
        home.status = fill(tr(EDEN_APP_NAME " could not get access to the console's storage, so it cannot read your settings, saves and games. Nothing was changed. Close " EDEN_APP_NAME " and open it again. (Code {0})"),
                           {std::to_string(Eden::FilesystemAccessStatus())});
    } else if (launch_error_.starts_with(Eden::Crash::kNoticeWithoutLogs)) {
        // The same, from a run with Settings > Diagnostics > Logs off: the report alone.
        home.status = tr(EDEN_APP_NAME " closed unexpectedly. A crash report was saved. Logs were off: turn them on "
                         "in Settings > Diagnostics for more detail if it happens again.");
        home.launch_failed = true;
    } else if (launch_error_.starts_with(Eden::Crash::kNotice)) {
        // The previous run ended with a crash report (headless/crash_report.h).
        // The report's file is named in the log, not here (Settings, Diagnostics keeps the logs).
        home.status = tr(EDEN_APP_NAME " closed unexpectedly. A crash report was saved with its logs.");
        home.launch_failed = true;
    } else if (const int gib = Eden::MemorySize::NoticeSize(launch_error_); gib > 0) {
        // The last game ran out of memory on Auto and started again with more (memory_size.h).
        static_assert(std::string_view(Eden::MemorySize::kNotice) ==
                      "This game needed more memory. It now starts with {0} GB.");
        home.status = fill(tr("This game needed more memory. It now starts with {0} GB."), {std::to_string(gib)});
    } else if (launch_error_.starts_with(Eden::BootWatch::kStartFailed)) {
        // A start that failed before the game's first picture (boot_monitor.h): already a whole
        // sentence, "The game couldn't start because ...".
        home.status = LaunchError(launch_error_);
        home.launch_failed = true;
    } else if (!launch_error_.empty()) {
        home.status = fill(tr("The game could not start. {0}"), {LaunchError(launch_error_)});
        home.launch_failed = true;
    }

    home.last_file = Eden::LoadLastGame();
    // A game no longer in the game files folder is not offered: the most recent one that is
    // takes its place (or none).
    if (!home.last_file.empty() && !IsFile(RomPath(home.last_file))) {
        home.last_file.clear();
        for (const auto& name : Eden::LoadRecentGames()) {
            if (IsFile(RomPath(name))) {
                home.last_file = name;
                break;
            }
        }
    }
    const std::string last_path = RomPath(home.last_file);
    home.last_exists = !home.last_file.empty() && IsFile(last_path);
    if (!home.last_file.empty()) {
        std::string title = GameTitle(home.last_file);
        std::string cover = CoverPath(home.last_file);
        bool has_cover = Eden::FileExists(cover);
        if (home.last_exists && home.setup_ready && !has_cover &&
            (home.keys_ready || !IsEncryptedGame(home.last_file))) {
            cover = EnsureCover(home.last_file, &title);
            has_cover = !cover.empty();
        }
        home.last_title = title;
        home.last_caption = home.last_exists ? tr("Last game opened") :
                                               tr("ROM missing from the game files folder");
        home.last_caption_warning = !home.last_exists;
        if (home.last_exists && !home.keys_ready && IsEncryptedGame(home.last_file)) {
            home.last_caption = tr("Encrypted game: needs keys and firmware");
            home.last_caption_warning = true;
        }
        if (has_cover) home.last_cover = cover;
    }
    // The last game's update and DLC and the language it will use; when it does not offer the
    // chosen one, the caption says so.
    if (home.setup_ready && home.last_exists && (home.keys_ready || !IsEncryptedGame(home.last_file))) {
        eden_scan_addons(Eden::AssetsPath("updates").c_str(), Eden::AssetsPath("keys").c_str());
        const uint64_t title_id = eden_game_title_id(last_path.c_str());
        const GameLanguage language = LanguageFor(last_path, title_id, Eden::PreferencesFor(title_id).language);
        home.last_title_id = title_id;
        home.last_addons = AddOnSummary(title_id);
        home.last_language = language.label;
        if (!language.note.empty() && !home.last_caption_warning) {
            home.last_caption = language.note;
            home.last_caption_warning = true;
        }
    }

    auto history = Eden::LoadRecentGames();
    if (history.empty() && home.last_exists) {
        if (!Eden::SaveRecentGame(home.last_file))
            Eden::Report("history", "Could not seed recent games from last played game");
        history.push_back(home.last_file);
    }
    for (const auto& name : history) {
        if (!IsFile(RomPath(name))) continue;
        std::string cover = EnsureCover(name);
        if (cover.empty()) // the square kept, as in the Library
            cover = Eden::BackgroundArt::KeptSquare(Eden::CoversDir(), TitleOf(name));
        home.recents.push_back({name, GameTitle(name), std::move(cover)});
    }
    // Missing keys or firmware is said once no other problem is, and only before any game was
    // played: the recent games take this place afterwards, and the encrypted ones say it on
    // their own when chosen (launch_blocked).
    if (home.status.empty() && Eden::FilesystemAccess() && !home.keys_ready && home.recents.empty())
        home.status = tr("Keys and firmware were not found. Unencrypted games start without them; for "
                         ".nsp and .xci games, choose the folder with your keys in Settings, Game files.");
    if (home.setup_ready) AddKnownGames(home);
    const int installed = CountInstalledGames();
    home.system_status = fill(installed == 1 ? tr("{0} game installed") : tr("{0} games installed"),
                              {std::to_string(installed)}) +
        "  /  " + (!home.setup_ready ? tr("No storage access") :
                   home.keys_ready ? tr("Firmware ready") : tr("Unencrypted games only"));
    return home;
}

pe::ui::PlayRecord EdenServices::play_time(std::uint64_t title_id) {
    if (!play_times_read_) {
        play_times_ = Eden::PlayTime::Load(
            Eden::PlayTime::FilesOf(Eden::ConfigDir(), Eden::Settings::OwnProfile(Eden::SettingsFile())).times);
        play_times_read_ = true;
    }
    const Eden::PlayTime::Entry* entry = Eden::PlayTime::Find(play_times_, title_id);
    return entry ? pe::ui::PlayRecord{entry->seconds, entry->last, entry->sessions} : pe::ui::PlayRecord{};
}

std::string EdenServices::clock() {
    const std::time_t now = std::time(nullptr);
    char label[32]{};
    if (const std::tm* local = std::localtime(&now))
        (void)std::strftime(label, sizeof(label), "%H:%M", local);
    return label;
}

unsigned EdenServices::controllers() { return radio_input_controllers(); }

std::string EdenServices::version() {
    // "01.000.040" is shown as v1.0.40: each number without its leading zeros.
    std::string shown = "v";
    std::string number;
    for (const char* c = Eden::kAppVersion;; ++c) {
        if (*c == '.' || *c == '\0') {
            const auto first = number.find_first_not_of('0');
            shown += first == std::string::npos ? "0" : number.substr(first);
            number.clear();
            if (*c == '\0') break;
            shown += '.';
        } else {
            number += *c;
        }
    }
    return shown;
}

// Games on NFS servers (nfs/nfs.h): the addresses are the lines of config/nfs.txt, mounted in the background
// at start. Each .nsp and .xci in a share's folder (or one folder down) is listed with the local games, under
// roms/ by its file name: nfs_alias makes that path be the file on the share. A name the console already has
// is left to the console's file.
// The addresses kept in config/nfs.txt, one per line (what the keyboard of Settings > NFS shares writes).
static std::string ReadNfsText() {
    std::string text;
    if (!Eden::FilesystemAccess() || !Eden::FileExists(Eden::ConfigFile("nfs.txt"))) return text;
    if (FILE* file = std::fopen(Eden::ConfigFile("nfs.txt").c_str(), "r")) {
        char buffer[512];
        while (std::fgets(buffer, sizeof(buffer), file)) {
            std::string line(buffer);
            const auto hash = line.find('#');
            if (hash != std::string::npos) line.resize(hash);
            while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
            if (!line.empty()) text += (text.empty() ? "" : "\n") + line;
        }
        std::fclose(file);
    }
    return text;
}

static void StartNfs() {
    nfs_set_index_dir((Eden::ConfigDir() + "/nfs-index").c_str());
    const std::string text = ReadNfsText();
    if (text.empty()) return;
    char error[512]{};
    if (!nfs_set_shares(text.c_str(), error, sizeof(error))) Eden::Report("nfs", error);
    nfs_mount_begin(8000);
}

static std::vector<std::string> NfsGames(const std::set<std::string>& local) {
    for (int waited = 0; nfs_mount_running() && waited < 300; ++waited)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::vector<std::string> names;
    nfs_alias_begin(Eden::AssetsPath("roms").c_str());
    static char points[NFS_MAX_SHARES][NFS_PATH_MAX];
    struct Entry { std::string name; bool is_dir; };
    const int shares = nfs_mount_points(points, NFS_MAX_SHARES);
    for (int s = 0; s < shares; ++s) {
        std::vector<std::string> folders{points[s]};
        for (std::size_t f = 0; f < folders.size(); ++f) {
            std::vector<Entry> entries;
            const int count = nfs_list_each(folders[f].c_str(), [](void* user, const char* name, unsigned long long, int dir) {
                static_cast<std::vector<Entry>*>(user)->push_back({name, dir != 0});
            }, &entries);
            if (count < 0) continue;
            for (const Entry& entry : entries) {
                const std::string& name = entry.name;
                const std::string path = folders[f] + "/" + name;
                if (entry.is_dir) {
                    const std::string folder_game = name + ".dir";
                    if (const auto main = Eden::ExtractedGameMain(path); !main.empty()) {
                        if (!local.contains(folder_game) &&
                            std::find(names.begin(), names.end(), folder_game) == names.end()) {
                            names.push_back(folder_game);
                            nfs_alias_add(folder_game.c_str(), main.c_str());
                        }
                    } else if (f == 0 && folders.size() < 64) {
                        folders.push_back(path);
                    }
                } else if (IsGameFile(name, path) && !IsFolderGame(name) && !local.contains(name) &&
                           std::find(names.begin(), names.end(), name) == names.end()) {
                    names.push_back(name);
                    nfs_alias_add(name.c_str(), path.c_str());
                }
            }
        }
    }
    nfs_alias_commit();
    return names;
}

// Games in a folder called "games" at the root of a USB drive (/mnt/usb0 to /mnt/usb7, which the console mounts when it
// can read the disk) or of an NTFS disk (read by ntfs/ntfsfs.h: the console does not mount NTFS). One folder down is read
// too. A game that is in roms/ or on a share keeps its place; the rest is found once, the first drive first.
static std::vector<std::string> UsbGames(const std::set<std::string>& taken, std::map<std::string, std::string>& labels) {
    std::vector<std::pair<std::string, const char*>> roots;
    for (int drive = 0; drive < 8; ++drive) {
        const std::string root = "/mnt/usb" + std::to_string(drive) + "/games";
        if (Eden::DirectoryExists(root)) roots.emplace_back(root, "USB");
    }
    // The NTFS disks: looked for each time (a disk may have been plugged in), and read through the app's own reader.
    (void)ntfsfs_scan();
    static char volumes[NTFSFS_MAX_VOLUMES][NTFSFS_PATH_MAX];
    const int count = ntfsfs_mount_points(volumes, NTFSFS_MAX_VOLUMES);
    for (int i = 0; i < count; ++i) {
        const std::string root = std::string{volumes[i]} + "/games";
        if (Eden::DirectoryExists(root)) roots.emplace_back(root, "NTFS");
    }
    std::map<std::string, std::string> found;
    std::vector<std::string> names;
    const auto add = [&](const std::string& key, const std::string& path, const char* label) {
        if (taken.contains(key) || found.contains(key)) return;
        found[key] = path;
        labels[key] = label;
        names.push_back(key);
    };
    for (const auto& [root, label] : roots) {
        std::vector<std::string> folders{root};
        for (std::size_t f = 0; f < folders.size(); ++f) {
            std::error_code error;
            for (const auto& entry : Eden::ReadNativeDirectory(folders[f], error)) {
                const std::string name = entry.path().filename().string();
                const std::string path = folders[f] + "/" + name;
                if (name.ends_with(Eden::DriveMove::kPart) || name.ends_with(Eden::DriveMove::kOld)) continue; // (half moved)
                struct stat info {};
                if (stat(path.c_str(), &info) != 0) continue;
                if (S_ISDIR(info.st_mode)) {
                    if (const auto main = Eden::ExtractedGameMain(path); !main.empty())
                        add(name + ".dir", main, label);
                    else if (f == 0 && folders.size() < 64)
                        folders.push_back(path);
                } else if (S_ISREG(info.st_mode) && IsGameFile(name, path) && !IsFolderGame(name)) {
                    add(name, path, label);
                }
            }
        }
    }
    const std::lock_guard lock(g_shelf_mutex);
    g_shelf = std::move(found);
    return names;
}

namespace {
// ---- mods (mods.h): every layout, read at most every two seconds for the launcher's lists and
// its version picker (reading mods/ is a few folders per mod, never their files' trees)
constexpr auto kModsAge = std::chrono::milliseconds(2000);
void UseModGames(const std::map<std::string, Eden::ModGame>& games) {
    std::map<std::string, Eden::Mods::Assignment> assigned;
    for (const auto& [name, game] : games) assigned[name] = {game.title_id, game.by_player};
    Eden::Mods::SetAssigned(std::move(assigned));
}
std::shared_ptr<const Eden::Mods::Index> ModsIndex(bool fresh = false) {
    // The games of the mods that name none, as kept, until the Library's read matches them again.
    static std::once_flag loaded;
    std::call_once(loaded, [] { UseModGames(Eden::LoadModGames()); });
    return Eden::Mods::Indexed(Eden::AssetsPath("mods"), fresh ? std::chrono::milliseconds(0) : kModsAge);
}
std::vector<Eden::Mods::Mod> GameMods(std::uint64_t title_id, bool fresh = false) {
    return Eden::Mods::List(*ModsIndex(fresh), title_id, Eden::Mods::Assigned());
}
// What a mod is made of, as the Mods list says it: "Patch, Files".
std::string KindText(unsigned kinds) {
    std::string kind;
    const auto add = [&kind](const char* text) {
        if (!kind.empty()) kind += ", ";
        kind += tr(text);
    };
    if (kinds & Eden::Mods::kCode) add(TR("Patch"));
    if (kinds & Eden::Mods::kFiles) add(TR("Files"));
    if (kinds & Eden::Mods::kCheats) add(TR("Cheats"));
    return kind;
}
} // namespace

namespace {
// What game files hold (metadata_bridge.h eden_list_contents), for game versions.
struct FoundContent {
    std::string path;
    int kind = 0;
    std::uint64_t title_id = 0;
    std::uint32_t version = 0;
    std::string text;
    std::vector<std::string> build_ids; // a base game's or update's code (content_compat.h)
    std::uint32_t required = 0;         // the application version a DLC needs
};
std::vector<FoundContent> ListContentsRead(const std::string& path) {
    std::vector<FoundContent> found;
    eden_list_contents(
        path.c_str(), Eden::AssetsPath("keys").c_str(),
        [](void* user, const char* where, int kind, uint64_t title_id, uint32_t version, const char* text,
           const char* build_ids, uint32_t required) {
            FoundContent item{where ? where : "", kind, title_id, version, text ? text : "", {}, required};
            for (std::string_view ids = build_ids ? build_ids : ""; !ids.empty();) {
                const std::size_t space = std::min(ids.find(' '), ids.size());
                if (std::string id = Eden::Compat::BuildId(ids.substr(0, space)); !id.empty())
                    item.build_ids.push_back(std::move(id));
                ids.remove_prefix(std::min(space + 1, ids.size()));
            }
            static_cast<std::vector<FoundContent>*>(user)->push_back(std::move(item));
        },
        &found);
    return found;
}

// What each NSP/XCI holds, kept between scans in config/contents-cache.txt, keyed by the file's path,
// size and modification time: reading a big game file's contents (its updates, DLC and code build
// IDs) takes seconds, and the Library read every file on every scan ("No games found" for a minute
// and more with 19 games). A file that changed is read again. Lines: "F\t<path>\t<size>\t<mtime>",
// then one "C\t<kind>\t<title id>\t<version>\t<required>\t<build ids>\t<text>" per content.
// The F line is "F2": entries written before locked updates and DLC were listed are read again. It
// ends with the key files' time: a file with something locked is read again when the keys changed.
struct ContentsCache {
    struct Entry {
        long long size = 0, mtime = 0, keys = 0;
        std::vector<FoundContent> found;
    };
    std::mutex mutex;
    bool loaded = false, changed = false;
    std::map<std::string, Entry> files;
};
ContentsCache& Cache() {
    static ContentsCache cache;
    return cache;
}
void LoadContentsCache(ContentsCache& cache) {
    if (cache.loaded) return;
    cache.loaded = true;
    std::FILE* in = std::fopen(Eden::ConfigFile("contents-cache.txt").c_str(), "rb");
    if (!in) return;
    std::string line;
    ContentsCache::Entry* current = nullptr;
    std::string current_path;
    const auto fields = [](const std::string& text) {
        std::vector<std::string> out;
        std::size_t start = 0;
        for (;;) {
            const std::size_t tab = text.find('\t', start);
            out.push_back(text.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        return out;
    };
    for (int c; ;) {
        line.clear();
        while ((c = std::fgetc(in)) != EOF && c != '\n') line.push_back(static_cast<char>(c));
        if (line.empty() && c == EOF) break;
        const std::vector<std::string> f = fields(line);
        if (f.size() == 4 && f[0] == "F") current = nullptr; // an earlier app's: read the file again
        if (f.size() == 5 && f[0] == "F2") {
            current = &cache.files[f[1]];
            current->size = std::atoll(f[2].c_str());
            current->mtime = std::atoll(f[3].c_str());
            current->keys = std::atoll(f[4].c_str());
            current->found.clear();
            current_path = f[1];
        } else if (f.size() == 7 && f[0] == "C" && current) {
            FoundContent item;
            item.path = current_path;
            item.kind = std::atoi(f[1].c_str());
            item.title_id = std::strtoull(f[2].c_str(), nullptr, 16);
            item.version = static_cast<std::uint32_t>(std::strtoul(f[3].c_str(), nullptr, 10));
            item.required = static_cast<std::uint32_t>(std::strtoul(f[4].c_str(), nullptr, 10));
            for (std::string_view ids = f[5]; !ids.empty();) {
                const std::size_t space = std::min(ids.find(' '), ids.size());
                if (space > 0) item.build_ids.emplace_back(ids.substr(0, space));
                ids.remove_prefix(std::min(space + 1, ids.size()));
            }
            item.text = f[6];
            current->found.push_back(std::move(item));
        }
        if (c == EOF) break;
    }
    std::fclose(in);
}
void SaveContentsCache(ContentsCache& cache) {
    if (!cache.changed) return;
    const std::string target = Eden::ConfigFile("contents-cache.txt"), staged = target + ".new";
    std::FILE* out = std::fopen(staged.c_str(), "wb");
    if (!out) return;
    bool ok = true;
    // (A file that was deleted or renamed goes. Not one whose folder is gone too: a drive that is not plugged in.)
    std::erase_if(cache.files, [](const auto& one) {
        return Eden::Disk::NotThere(one.first) && ::access(one.first.substr(0, one.first.find_last_of('/')).c_str(), F_OK) == 0;
    });
    for (const auto& [path, entry] : cache.files) {
        ok = std::fprintf(out, "F2\t%s\t%lld\t%lld\t%lld\n", path.c_str(), entry.size, entry.mtime, entry.keys) > 0 && ok;
        for (const FoundContent& item : entry.found) {
            std::string ids;
            for (const std::string& id : item.build_ids) ids += (ids.empty() ? "" : " ") + id;
            std::string text = item.text;
            std::replace(text.begin(), text.end(), '\t', ' ');
            std::replace(text.begin(), text.end(), '\n', ' ');
            ok = std::fprintf(out, "C\t%d\t%016llx\t%u\t%u\t%s\t%s\n", item.kind,
                              static_cast<unsigned long long>(item.title_id), item.version, item.required, ids.c_str(),
                              text.c_str()) > 0 && ok;
        }
    }
    ok = std::fclose(out) == 0 && ok;
    if (ok && std::rename(staged.c_str(), target.c_str()) == 0) cache.changed = false;
}
// When the player's key files last changed.
long long KeysTime() {
    long long latest = 0;
    for (const char* name : {"prod.keys", "title.keys"}) {
        struct stat info {};
        if (stat((Eden::AssetsPath("keys") + "/" + name).c_str(), &info) == 0)
            latest = std::max(latest, static_cast<long long>(info.st_mtime));
    }
    return latest;
}
bool AnyLocked(const std::vector<FoundContent>& found) {
    return std::any_of(found.begin(), found.end(), [](const FoundContent& item) {
        return item.kind == EDEN_CONTENT_LOCKED_UPDATE || item.kind == EDEN_CONTENT_LOCKED_DLC;
    });
}
// One file, from the cache when it is unchanged; a folder: its NSP/XCI files, each so.
void ListContentsCached(const std::string& path, std::vector<FoundContent>& found, std::set<std::string>& seen, int depth) {
    struct stat info {};
    if (depth > 8 || stat(path.c_str(), &info) != 0) return;
    if (S_ISDIR(info.st_mode)) {
        DIR* dir = opendir(path.c_str());
        if (!dir) return;
        std::vector<std::string> names;
        while (const dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name != "." && name != "..") names.push_back(name);
        }
        closedir(dir);
        std::sort(names.begin(), names.end());
        for (const std::string& name : names) ListContentsCached(path + "/" + name, found, seen, depth + 1);
        return;
    }
    // An NSP or XCI by its extension, else by its first bytes: a package whose name lost its
    // extension ("KC8D DLC unlocker") holds its DLC all the same (package_kind.h).
    if (!S_ISREG(info.st_mode)) return;
    // A .nup only by itself, as a game's own file: nothing is applied from one in the updates folder.
    if (const auto kind = Eden::Package::Of(path); kind != Eden::Package::Kind::nsp && kind != Eden::Package::Kind::xci &&
                                                   (kind != Eden::Package::Kind::nup || depth != 0)) return;
    seen.insert(path);
    const long long keys = KeysTime();
    ContentsCache& cache = Cache();
    {
        const std::lock_guard lock(cache.mutex);
        LoadContentsCache(cache);
        const auto hit = cache.files.find(path);
        if (hit != cache.files.end() && hit->second.size == static_cast<long long>(info.st_size) &&
            hit->second.mtime == static_cast<long long>(info.st_mtime) &&
            (hit->second.keys == keys || !AnyLocked(hit->second.found))) {
            for (const FoundContent& item : hit->second.found) found.push_back(item);
            return;
        }
    }
    std::vector<FoundContent> read = ListContentsRead(path);
    const std::lock_guard lock(cache.mutex);
    ContentsCache::Entry& entry = cache.files[path];
    entry.size = static_cast<long long>(info.st_size);
    entry.mtime = static_cast<long long>(info.st_mtime);
    entry.keys = keys;
    entry.found = read;
    cache.changed = true;
    for (FoundContent& item : read) found.push_back(std::move(item));
}
std::vector<FoundContent> ListContents(const std::string& path) {
    std::vector<FoundContent> found;
    std::set<std::string> seen;
    ListContentsCached(path, found, seen, 0);
    ContentsCache& cache = Cache();
    const std::lock_guard lock(cache.mutex);
    SaveContentsCache(cache);
    return found;
}
// What the updates folder holds, and those on USB drives.
std::vector<FoundContent> ListUpdates() {
    std::vector<FoundContent> found;
    for (const std::string& folder : Eden::DriveFolders::All(Eden::AssetsPath("updates"), "updates"))
        for (FoundContent& item : ListContents(folder)) found.push_back(std::move(item));
    return found;
}
constexpr std::uint64_t kBaseTitleMask = ~std::uint64_t{0x1FFF};
// What a found base game, update or DLC adds to the facts the compatibility rules look at
// (content_compat.h): a build of the game's code, or the version a DLC needs. A build read twice
// (an update in the folder and in a file) keeps the build IDs it was read with first.
void AddFacts(const FoundContent& item, std::vector<Eden::Compat::Build>& builds, std::vector<Eden::Compat::Dlc>& dlc) {
    // What cannot be opened is no build of the game and no DLC it has.
    if (item.kind == EDEN_CONTENT_LOCKED_UPDATE || item.kind == EDEN_CONTENT_LOCKED_DLC) return;
    if (item.kind == EDEN_CONTENT_DLC) {
        if (std::none_of(dlc.begin(), dlc.end(), [&](const Eden::Compat::Dlc& known) { return known.title_id == item.title_id; }))
            dlc.push_back({item.title_id, item.required});
        return;
    }
    const std::uint32_t update = item.kind == EDEN_CONTENT_UPDATE ? item.version : 0;
    if (item.kind == EDEN_CONTENT_UPDATE && update == 0) return;
    // A collection's programs are titles of their own right after the game's ID.
    const int program = static_cast<int>(item.title_id & 0x7FF);
    for (Eden::Compat::Build& build : builds)
        if (build.update == update) {
            Eden::Compat::AddProgram(build, program, item.build_ids);
            return;
        }
    Eden::Compat::Build build;
    build.update = update;
    build.version = item.version;
    build.label = item.kind == EDEN_CONTENT_UPDATE ? (item.text.empty() ? Eden::GameVersions::Label(item.version) : item.text) : std::string{};
    if (build.label.size() > 1 && (build.label[0] == 'v' || build.label[0] == 'V')) build.label.erase(0, 1);
    Eden::Compat::AddProgram(build, program, item.build_ids);
    builds.push_back(std::move(build));
}
std::string Stem(const std::string& path) {
    std::string name = std::filesystem::path(path).filename().string();
    if (const auto dot = name.find_last_of('.'); dot != std::string::npos && dot > 0) name.erase(dot);
    return name;
}
// A locked update or DLC (metadata_bridge.h) kept for the game's version page.
void AddLockedFound(const FoundContent& item, const std::string& path, std::vector<FileSys::LockedContent>& locked,
                    std::vector<std::string>& files) {
    if (item.kind != EDEN_CONTENT_LOCKED_UPDATE && item.kind != EDEN_CONTENT_LOCKED_DLC) return;
    locked.push_back({item.title_id, item.kind == EDEN_CONTENT_LOCKED_UPDATE, item.version, item.required != 0});
    files.push_back(Stem(path));
}
// Both of the above for a game's contents (EdenServices::TitleContents).
template <class Contents>
void AddFound(const FoundContent& item, const std::string& path, Contents& title) {
    AddFacts(item, title.builds, title.dlc_needs);
    AddLockedFound(item, path, title.locked, title.locked_files);
}
// The game's updates (game_versions.h SettleUpdates), and only their code among the builds a mod can be for.
void SettleUpdates(std::vector<Eden::GameVersions::Installed>& updates, std::vector<Eden::Compat::Build>& builds, const std::string& game) {
    const std::size_t before = updates.size();
    Eden::GameVersions::SettleUpdates(updates, game);
    if (updates.size() == before) return;
    std::erase_if(builds, [&](const Eden::Compat::Build& build) {
        return build.update != 0 && std::none_of(updates.begin(), updates.end(), [&](const auto& update) { return update.version == build.update; });
    });
}
// A version as the launcher names it when the player did not: its update, then its mods.
std::string SuggestedName(Eden::GameVersions::Version version) {
    version.name.clear();
    return Eden::GameVersions::ShownName(version, tr("No update"));
}
} // namespace

// The games on this console, for the thread that fetches their achievement lists.
static std::vector<pe::ui::Game> TellReading(Eden::AchievementReading& reading, std::vector<pe::ui::Game> games) {
    std::vector<std::uint64_t> here;
    for (const pe::ui::Game& game : games)
        if (!game.remote) here.push_back(game.title_id);
    reading.Games(here);
    return games;
}

std::vector<pe::ui::Game> EdenServices::games() {
    // The launcher reads the list beside its menu (pe/ui/library.cpp), so the metadata reader
    // is used by one thread at a time.
    const std::lock_guard lock(bridge_);
    std::vector<pe::ui::Game> games;
    std::set<std::uint64_t> blank, pictured; // the titles read whole that have no square picture, and those that have one
    (void)mkdir(Eden::ConfigDir().c_str(), 0777);
    (void)mkdir(Eden::CoversDir().c_str(), 0777);
    std::error_code directory_error;
    auto entries = Eden::ReadNativeDirectory(Eden::AssetsPath("roms"), directory_error);
    // Without a roms folder there are still the download sources' games.
    if (directory_error) entries.clear();
    eden_scan_addons(Eden::AssetsPath("updates").c_str(), Eden::AssetsPath("keys").c_str());
    // What the updates folder and each game file hold, for the games' versions (game_versions.h).
    std::map<std::uint64_t, TitleContents> contents;
    std::map<std::string, std::uint32_t> own_update; // a game file's newest update inside it
    const auto add_found = [&](const std::vector<FoundContent>& found, const std::string& file) {
        for (const FoundContent& item : found) {
            TitleContents& title = contents[item.title_id & kBaseTitleMask];
            AddFound(item, item.path, title);
            if (item.kind == EDEN_CONTENT_UPDATE) {
                std::string label = item.text.empty() ? Eden::GameVersions::Label(item.version) : item.text;
                if (label.size() > 1 && (label[0] == 'v' || label[0] == 'V')) label.erase(0, 1);
                title.updates.push_back({item.version, label, file});
                if (!file.empty()) own_update[file] = std::max(own_update[file], item.version);
            } else if (item.kind == EDEN_CONTENT_DLC &&
                       std::none_of(title.dlc.begin(), title.dlc.end(),
                                    [&](const pe::ui::VersionDlc& dlc) { return dlc.title_id == item.title_id; })) {
                title.dlc.push_back({item.title_id, Stem(item.path)});
            }
        }
    };
    if (!directory_error) add_found(ListUpdates(), {});
    // The download sources' games, each title once: one that is on the console can be downloaded
    // again, and is deleted from the console in its settings.
    const std::vector<Eden::Remote::Title> titles = Titles();
    const std::map<std::string, std::string> names = SourceNames();
    std::vector<bool> local(titles.size(), false);
    const auto sources_of = [&](const Eden::Remote::Title& title) {
        std::vector<std::string> sources;
        for (const Eden::Remote::Game& game : title.games)
            sources.push_back(names.contains(game.source) ? names.at(game.source) : game.source);
        return sources;
    };
    std::vector<std::string> files;
    for (const auto& entry : entries) {
        const std::string name = entry.path().filename().string();
        if (name.ends_with(Eden::DriveMove::kPart) || name.ends_with(Eden::DriveMove::kOld)) continue; // (half moved)
        std::error_code folder_error;
        if (entry.is_directory(folder_error) && !Eden::ExtractedGameMain(entry.path().string()).empty())
            files.push_back(name + ".dir");
        else
            files.push_back(name);
    }
    std::map<std::string, std::string> source; // where the games that are not in roms/ are, marked in the library
    {
        std::set<std::string> taken(files.begin(), files.end());
        for (std::string& name : NfsGames(taken)) {
            source[name] = "NFS";
            taken.insert(name);
            files.push_back(std::move(name));
        }
        for (std::string& name : UsbGames(taken, source)) files.push_back(std::move(name));
    }
    for (const std::string& file : files) {
        if (file == "." || file == "..") continue;
        const std::size_t dot = file.find_last_of('.');
        std::string format = dot == std::string::npos ? std::string{} : file.substr(dot + 1);
        std::transform(format.begin(), format.end(), format.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        if (dot == std::string::npos) {
            // A package whose name lost its extension: what its first bytes say (package_kind.h).
            const auto kind = IsGameFile(file, RomPath(file)) ? Eden::Package::Sniff(RomPath(file)) : Eden::Package::Kind::none;
            format = kind == Eden::Package::Kind::nsp ? "NSP" : kind == Eden::Package::Kind::xci ? "XCI" : "";
        }
        if (format != "NSP" && format != "XCI" && format != "NUP" && format != "DIR") continue;
        const std::string path = RomPath(file);
        struct stat info {};
        if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
        pe::ui::Game game;
        game.name = CleanTitle(file);
        game.format = source.contains(file) ? source.at(file) + " " + format : format;
        game.size = IsFolderGame(file) ? std::string{"-"} : SizeLabel(static_cast<double>(info.st_size));
        game.file = file;
        // A game whose data cannot be read is still listed, by its file name.
        try {
            char title[513]{};
            // The cover is replaced in one step: the menu may be loading the old one right now.
            const std::string cover = CoverPath(file);
            const std::string staged = cover + ".new";
            // A folder has no control data to read (no title, no cover): it keeps its folder's name.
            const int metadata = IsFolderGame(file) ? 0 : eden_extract_game_metadata(path.c_str(), Eden::AssetsPath("keys").c_str(),
                                                            staged.c_str(), title, sizeof(title));
            if (metadata & EDEN_METADATA_TITLE) {
                game.name = title;
                SaveTitle(file, game.name);
            }
            // The same cover as the home screen's (EnsureCover).
            game.cover = SettleCover(file, path, staged, metadata);
            game.title_id = eden_game_title_id(path.c_str());
            if (game.title_id != 0) {
                // A game whose data could not be read may have an icon all the same; a NUP or a folder needs no keys.
                if (!game.cover.empty()) pictured.insert(game.title_id);
                else if (metadata != 0 || !IsEncryptedGame(file)) blank.insert(game.title_id);
                // (A .nup with several updates lists them; any other lists nothing.)
                if (format == "NSP" || format == "XCI" || format == "NUP") add_found(ListContents(path), file);
                contents[game.title_id].files.push_back(file);
            }
            // The game's own language (Library > Game settings > Language) or Settings > Language.
            const GameLanguage language = LanguageFor(path, game.title_id, Eden::PreferencesFor(game.title_id).language);
            game.addons = AddOnSummary(game.title_id);
            game.addons_short = AddOnSummary(game.title_id, true);
            // The version it runs as: an update in the updates folder, else the file's own (a NUP's
            // newest update's).
            char version[64]{};
            unsigned dlc = 0;
            eden_game_addons(game.title_id, version, sizeof(version), &dlc);
            if (!version[0]) eden_game_version(path.c_str(), Eden::AssetsPath("keys").c_str(), version, sizeof(version));
            game.version = version[0] == 'v' && std::strchr(version, '.') ? version + 1 : version;
            // EglantinePS5: which games still show no version or cover, and what their data held
            if (game.version.empty() || !(metadata & EDEN_METADATA_COVER))
                std::fprintf(stderr, "[Tengu] library: a game: version '%s', title id %016llx, metadata %d (title %d, cover %d)\n",
                             game.version.c_str(), static_cast<unsigned long long>(game.title_id), metadata,
                             (metadata & EDEN_METADATA_TITLE) != 0, (metadata & EDEN_METADATA_COVER) != 0);
            game.language = language.label;
            game.language_note = language.note;
        } catch (const std::exception& error) {
            Eden::Report("library", (Eden::NamelessFile(file) + ": " + error.what()).c_str());
        }
        games.push_back(std::move(game));
    }
    // Several files of one game (one title ID: its base game, another with an update inside, ...)
    // are one game in the list: its file is the one with the oldest update inside (the base game),
    // and its versions say which of them starts (game_versions.h).
    {
        std::map<std::uint64_t, std::vector<std::size_t>> groups;
        for (std::size_t i = 0; i < games.size(); ++i)
            if (games[i].title_id != 0) groups[games[i].title_id].push_back(i);
        std::vector<bool> dropped(games.size(), false);
        std::map<std::string, std::uint64_t> file_titles;
        for (auto& [title_id, members] : groups) {
            // (One file made of the others and their updates stands for all of them: joined_games.h.)
            const std::string whole = WholeFile(title_id, members, games, contents);
            const std::size_t primary = *std::min_element(members.begin(), members.end(), [&](std::size_t a, std::size_t b) {
                if (!whole.empty()) return games[a].file == whole && games[b].file != whole;
                const std::uint32_t left = own_update.contains(games[a].file) ? own_update[games[a].file] : 0;
                const std::uint32_t right = own_update.contains(games[b].file) ? own_update[games[b].file] : 0;
                return left != right ? left < right : games[a].file < games[b].file;
            });
            TitleContents& title = contents[title_id];
            title.primary = games[primary].file;
            title.name = games[primary].name;
            for (const std::size_t member : members)
                if (games[primary].cover.empty()) games[primary].cover = games[member].cover;
            title.cover = games[primary].cover;
            if (!whole.empty()) title.files = {whole};
            std::stable_partition(title.files.begin(), title.files.end(),
                                  [&](const std::string& file) { return file == title.primary; });
            SettleUpdates(title.updates, title.builds, title.primary);
            // DLC that share a file are told apart by their ID's end.
            for (pe::ui::VersionDlc& dlc : title.dlc)
                if (std::count_if(title.dlc.begin(), title.dlc.end(),
                                  [&](const pe::ui::VersionDlc& other) { return other.label == dlc.label; }) > 1)
                    dlc.label += " (" + Eden::GameVersions::TitleKey(dlc.title_id).substr(12) + ")";
            for (const std::size_t member : members) {
                file_titles[games[member].file] = title_id;
                if (member != primary) dropped[member] = true;
            }
            games[primary].files = static_cast<int>(title.files.size());
            try {
                const Eden::GameVersions::Title now = CurrentVersions(title_id, title);
                games[primary].versions = static_cast<int>(now.versions.size());
                Eden::GameVersions::ShowUpdate(now, title.updates, &games[primary].version);
            } catch (const std::exception& error) {
                Eden::Report("versions", error.what());
            }
        }
        std::size_t kept = 0;
        // (never moved onto itself: libc++'s self-move-assignment empties strings and vectors, which blanked every game)
        for (std::size_t i = 0; i < games.size(); ++i)
            if (!dropped[i]) {
                if (kept != i) games[kept] = std::move(games[i]);
                ++kept;
            }
        games.resize(kept);
        for (const auto& [title_id, title] : contents) KeepCompatFacts(title_id, title);
        {
            const std::lock_guard state(state_lock_);
            file_titles_ = std::move(file_titles);
            contents_ = std::move(contents);
        }
        // Mods that name no game: the game whose builds their code patches name (content_compat.h).
        MatchModGames();
    }
    // Which games of the console a title is: by title ID, by name or by file (Remote::SameAsLocal).
    for (pe::ui::Game& game : games) {
        const std::string normal_name = Eden::Remote::NormalName(game.name);
        for (std::size_t i = 0; i < titles.size(); ++i)
            if (std::any_of(titles[i].games.begin(), titles[i].games.end(), [&](const Eden::Remote::Game& entry) {
                    return Eden::Remote::SameAsLocal(entry, game.title_id, normal_name, game.file);
                })) {
                game.sources = sources_of(titles[i]);
                game.key = titles[i].key;
                local[i] = true;
                break;
            }
    }
    // The titles that are not on the console (yet); one that is shows as above.
    for (std::size_t i = 0; i < titles.size(); ++i) {
        if (local[i]) continue;
        const Eden::Remote::Game& entry = titles[i].games.front();
        pe::ui::Game game;
        game.name = entry.name.empty() ? CleanTitle(entry.file) : entry.name;
        game.format = entry.file.size() > 4 ? entry.file.substr(entry.file.size() - 3) : std::string{};
        std::transform(game.format.begin(), game.format.end(), game.format.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        game.size = entry.size > 0 ? SizeLabel(static_cast<double>(entry.size)) : std::string{"-"};
        game.file = entry.file;
        // The first source's cover, or another one's when it has none.
        for (const Eden::Remote::Game& other : titles[i].games)
            if (game.cover.empty()) game.cover = other.cover;
        game.sources = sources_of(titles[i]);
        game.key = titles[i].key;
        game.remote = true;
        games.push_back(std::move(game));
    }
    std::sort(games.begin(), games.end(),
              [](const pe::ui::Game& a, const pe::ui::Game& b) { return a.name < b.name; });
    // Each game's art for Home (background_art.h): what is ready now; the rest is found, made or
    // downloaded on the art thread, and card() and background() hand it out once it is.
    {
        namespace Art = Eden::BackgroundArt;
        std::vector<ArtGame> wanted;
        const std::string covers = Eden::CoversDir();
        // Art of a source this version no longer asks (the console maker's website, before) goes first, so
        // Home never shows it again.
        if (const std::size_t gone = Art::PurgeRetired(covers); gone != 0)
            std::fprintf(stderr, "[Tengu] background art: %zu files of retired sources removed\n", gone);
        // Every title in the library, for what is kept to follow it: the games on the console, and
        // those of the download sources whose title ID they say.
        std::set<std::uint64_t> library;
        for (const pe::ui::Game& game : games)
            if (game.title_id != 0) library.insert(game.title_id);
        for (const Eden::Remote::Title& title : titles)
            for (const Eden::Remote::Game& entry : title.games)
                if (entry.title_id.size() == 16)
                    if (const std::uint64_t id = std::strtoull(entry.title_id.c_str(), nullptr, 16); id != 0)
                        library.insert(id & kBaseTitleMask);
        const std::lock_guard art(art_lock_);
        art_titles_ = std::move(library);
        // A games folder that could not be read leaves its games out: nothing is taken away then.
        art_complete_ = !directory_error;
        for (pe::ui::Game& game : games) {
            if (game.remote || game.title_id == 0) continue;
            wanted.push_back({game.title_id, game.name, game.cover});
            // Kept from an earlier run (the thread checks them again).
            const std::uint64_t id = game.title_id;
            if (!art_cards_.contains(id)) {
                if (Art::Exists(Art::UserCardPath(covers, id))) art_cards_[id] = Art::UserCardPath(covers, id);
                else if (const std::string kept = Art::KeptCard(covers, id); !kept.empty()) art_cards_[id] = kept;
            }
            if (!art_ready_.contains(id)) {
                std::string kept = Art::Exists(Art::UserArtPath(covers, id)) ? Art::UserArtPath(covers, id)
                                                                             : Art::KeptArt(covers, id);
                if (kept.empty() && Art::Exists(Art::CardBlurPath(covers, id))) kept = Art::CardBlurPath(covers, id);
                if (!kept.empty()) art_ready_[id] = kept;
            }
            if (!game.cover.empty() && !art_blur_.contains(game.cover))
                if (const std::string blur = Art::FallbackPath(covers, game.cover); Art::Exists(blur))
                    art_blur_[game.cover] = blur;
            game.background = ReadyBackground(id, game.cover);
            if (const auto card = art_cards_.find(id); card != art_cards_.end()) game.card = card->second;
        }
        art_games_ = std::move(wanted);
    }
    std::erase_if(blank, [&](std::uint64_t id) { return pictured.contains(id); });
    const std::set<std::uint64_t> without = blank;
    FollowLibrary(games, !directory_error, std::move(blank));
    // A game with no picture of its own: the square kept, in the menu as on its tile.
    for (pe::ui::Game& game : games)
        if (game.cover.empty() && without.contains(game.title_id))
            game.cover = Eden::BackgroundArt::KeptSquare(Eden::CoversDir(), game.title_id);
    if (!directory_error) NoteGames(games);
    StartArt(); // (it asks the tiles which squares are missing)
    if (space_) { // the .nup files in roms/ and on USB drives (those on shares and NTFS disks are left as they are)
        std::vector<std::string> containers;
        for (const pe::ui::Game& game : games)
            if (!game.remote && game.format == "NUP") containers.push_back(game.file);
        space_->Look(std::move(containers));
    }
    if (checker_ && !held_check_) checker_->Look();
    return TellReading(achievement_reading_, std::move(games));
}

std::string EdenServices::game_path(const std::string& file) { return RomPath(file); }

// ---------------------------------------------------------------- game versions (game_versions.h)

std::uint64_t EdenServices::TitleOf(const std::string& file) {
    {
        const std::lock_guard state(state_lock_);
        if (const auto found = file_titles_.find(file); found != file_titles_.end()) return found->second;
    }
    const std::string path = RomPath(file);
    return IsFile(path) ? eden_game_title_id(path.c_str()) : 0;
}

EdenServices::TitleContents EdenServices::ContentsOf(std::uint64_t title_id, const std::string& file) {
    {
        const std::lock_guard state(state_lock_);
        if (const auto found = contents_.find(title_id); found != contents_.end() && !found->second.primary.empty())
            return found->second;
    }
    // Not read with the library yet (a game started from Home right after the app opened).
    TitleContents title;
    title.primary = file;
    title.files = {file};
    title.name = GameTitle(file);
    title.cover = CoverPath(file);
    std::vector<FoundContent> found = ListUpdates();
    for (FoundContent& item : found) item.path.insert(0, "\x01"); // the updates folder's: no file
    for (FoundContent& item : ListContents(RomPath(file))) found.push_back(std::move(item));
    for (const FoundContent& item : found) {
        if ((item.title_id & kBaseTitleMask) != title_id) continue;
        const bool in_folder = !item.path.empty() && item.path[0] == '\x01';
        AddFound(item, in_folder ? item.path.substr(1) : item.path, title);
        if (item.kind == EDEN_CONTENT_UPDATE) {
            std::string label = item.text.empty() ? Eden::GameVersions::Label(item.version) : item.text;
            if (label.size() > 1 && (label[0] == 'v' || label[0] == 'V')) label.erase(0, 1);
            title.updates.push_back({item.version, label, in_folder ? std::string{} : file});
        } else if (item.kind == EDEN_CONTENT_DLC &&
                   std::none_of(title.dlc.begin(), title.dlc.end(),
                                [&](const pe::ui::VersionDlc& dlc) { return dlc.title_id == item.title_id; })) {
            title.dlc.push_back({item.title_id, Stem(in_folder ? item.path.substr(1) : item.path)});
        }
    }
    SettleUpdates(title.updates, title.builds, title.primary);
    KeepCompatFacts(title_id, title);
    return title;
}

void EdenServices::KeepCompatFacts(std::uint64_t title_id, const TitleContents& contents) {
    CompatFacts facts{contents.builds, contents.dlc_needs, contents.updates.empty() ? 0u : contents.updates.front().version};
    const std::lock_guard lock(compat_lock_);
    compat_[title_id] = std::move(facts);
}

bool EdenServices::Lookup(const std::string& file, std::uint64_t& title_id, TitleContents& contents) {
    {
        const std::lock_guard state(state_lock_);
        if (const auto title = file_titles_.find(file); title != file_titles_.end())
            if (const auto found = contents_.find(title->second); found != contents_.end() && !found->second.primary.empty()) {
                title_id = title->second;
                contents = found->second;
                return true;
            }
    }
    // Not read with the Library yet (a game started from Home right after the app opened).
    const std::lock_guard lock(bridge_);
    title_id = TitleOf(file);
    if (!title_id) return false;
    contents = ContentsOf(title_id, file);
    return true;
}

Eden::Compat::Facts EdenServices::FactsOf(std::uint64_t title_id, const TitleContents& contents) {
    Eden::Compat::Facts facts;
    facts.builds = contents.builds;
    facts.dlc = contents.dlc_needs;
    facts.mods = Eden::GameVersions::ModFacts(GameMods(title_id), title_id);
    return facts;
}

void EdenServices::MatchModGames() {
    try {
        const std::string root = Eden::AssetsPath("mods");
        const auto index = ModsIndex(true);
        std::map<std::uint64_t, std::vector<Eden::Compat::Build>> builds;
        {
            const std::lock_guard state(state_lock_);
            for (const auto& [title_id, title] : contents_) builds[title_id] = title.builds;
        }
        const std::map<std::string, Eden::ModGame> stored = Eden::LoadModGames();
        std::map<std::string, Eden::ModGame> next;
        // The player's choices stay, unless mods/ was read and the mod is gone from it.
        const bool read = Eden::DirectoryExists(root);
        for (const auto& [name, game] : stored)
            if (game.by_player && (!read || std::any_of(index->loose.begin(), index->loose.end(),
                                                        [&](const Eden::Mods::Mod& mod) { return mod.name == name; })))
                next[name] = game;
        for (const auto& [name, title_id] : Eden::Compat::MatchLoose(index->loose, builds))
            if (!next.contains(name)) next[name] = {title_id, false};
        // A match of a game not read this time (its file is away) stays until the game is back.
        for (const auto& [name, game] : stored)
            if (!game.by_player && !next.contains(name) && !builds.contains(game.title_id) &&
                std::any_of(index->loose.begin(), index->loose.end(), [&](const Eden::Mods::Mod& mod) { return mod.name == name; }))
                next[name] = game;
        if (next != stored && !Eden::SaveModGames(next)) Eden::Report("mods", "Could not save which game the mods without one are for");
        UseModGames(next);
    } catch (const std::exception& error) {
        Eden::Report("mods", error.what());
    }
}

namespace {
// Where a version starts from, and why it cannot start (empty: it can). Sets its boot file.
std::string ResolveVersion(Eden::GameVersions::Version& version, const std::vector<std::string>& files,
                           const std::string& primary, const std::vector<Eden::GameVersions::Installed>& updates,
                           const std::vector<std::string>& mods) {
    std::string problem;
    std::string boot = version.base.empty() ? primary : version.base;
    if (!version.base.empty() && std::find(files.begin(), files.end(), version.base) == files.end())
        problem = fill(tr("Game file {0} not found"), {version.base});
    if (version.update != 0) {
        const auto update = std::find_if(updates.begin(), updates.end(),
                                         [&](const auto& installed) { return installed.version == version.update; });
        if (update == updates.end()) {
            if (problem.empty()) problem = fill(tr("Update {0} not found"), {version.update_label});
        } else if (!update->file.empty()) {
            // An update inside a game file applies when that file starts.
            if (version.base.empty() || version.base == update->file)
                boot = update->file;
            else if (problem.empty())
                problem = fill(tr("Update {0} is inside another game file"), {version.update_label});
        }
    }
    if (version.own_mods)
        for (const std::string& mod : version.mods)
            if (problem.empty() && std::find(mods.begin(), mods.end(), mod) == mods.end())
                problem = fill(tr("Mod {0} not found"), {mod});
    version.boot = boot.empty() ? std::string{} : RomPath(boot);
    return problem;
}
// ---- how mods and DLC go with an update (content_compat.h), as the launcher says it
std::string UpdatesShown(const Eden::Compat::Facts& facts, const std::vector<std::uint32_t>& updates) {
    return Eden::Compat::UpdatesText(facts, updates, tr("No update"), ", ");
}
pe::ui::Fit FitShown(Eden::Compat::Fit fit) {
    return fit == Eden::Compat::Fit::yes ? pe::ui::Fit::yes : fit == Eden::Compat::Fit::no ? pe::ui::Fit::no : pe::ui::Fit::unknown;
}
// Which updates a mod works with, or that nobody knows.
std::string ModNote(const Eden::Compat::Facts& facts, const Eden::Compat::ModFacts& mod, const Eden::Compat::ModFit& fit) {
    if (fit.detected)
        return fit.fits.empty() ? std::string{tr("Built for a version of the game that is not installed")}
                                : fill(tr("Made for {0}"), {UpdatesShown(facts, fit.fits)});
    if (mod.stated.any) return tr("Works with any version");
    if (mod.stated.Set())
        return fit.fits.empty() ? std::string{tr("Works with a version that is not installed")}
                                : fill(tr("Works with {0}"), {UpdatesShown(facts, fit.fits)});
    if (mod.Keyed()) return tr("Version unknown: the game's code could not be read");
    return tr("Version not set");
}
std::string DlcNote(std::uint32_t required) {
    return fill(tr("Needs update {0} or newer"), {Eden::GameVersions::Label(required)});
}
// What keeps a start from happening: the first of the version's own mods that does not fit.
std::string BlockingProblem(const Eden::Compat::Facts& facts, const Eden::Compat::Plan& plan, std::uint32_t update) {
    if (plan.blocking.empty()) return {};
    const Eden::Compat::Item& item = plan.blocking.front();
    const Eden::Compat::ModFacts* mod = facts.FindMod(item.mod);
    if (!mod) return {};
    return fill(tr("{0}: {1}"), {item.mod, ModNote(facts, *mod, Eden::Compat::FitOf(facts, *mod, update))});
}
// A version as the rules see it.
Eden::GameVersions::Version RulesVersion(const pe::ui::GameVersion& shown) {
    Eden::GameVersions::Version version;
    version.update = shown.update;
    version.own_mods = shown.own_mods;
    version.mods = shown.mods;
    version.dlc_off = shown.dlc_off;
    return version;
}
pe::ui::VersionCheck CheckVersion(std::uint64_t title_id, const Eden::Compat::Facts& facts,
                                  const std::vector<std::string>& mod_names, const std::vector<pe::ui::VersionDlc>& dlc,
                                  const pe::ui::GameVersion& shown) {
    pe::ui::VersionCheck check;
    const Eden::GameVersions::Version version = RulesVersion(shown);
    const Eden::Compat::Choice choice = Eden::GameVersions::ChoiceFor(title_id, facts, &version, 0, true);
    const Eden::Compat::Plan plan = Eden::Compat::Resolve(facts, choice);
    for (const std::string& name : mod_names) {
        pe::ui::ItemCheck item;
        const Eden::Compat::Use use = Eden::Compat::ModUse(plan, name);
        item.used = use == Eden::Compat::Use::used;
        item.left_out = use == Eden::Compat::Use::left_out;
        item.blocking = use == Eden::Compat::Use::blocking;
        if (!choice.own_mods) {
            check.mods_used += item.used ? 1 : 0;
            check.mods_left_out += item.left_out ? 1 : 0;
        }
        if (const Eden::Compat::ModFacts* mod = facts.FindMod(name)) {
            const Eden::Compat::ModFit fit = Eden::Compat::FitOf(facts, *mod, shown.update);
            item.fit = FitShown(fit.fit);
            item.detected = fit.detected;
            item.note = ModNote(facts, *mod, fit);
            for (const Eden::Compat::Item& left : plan.left)
                if (left.dlc == 0 && left.mod == name && left.why == Eden::Compat::Why::version_not_set)
                    item.note = tr("Version not set, so the game's versions don't use it");
        }
        check.mods.push_back(std::move(item));
    }
    for (const pe::ui::VersionDlc& shown_dlc : dlc) {
        pe::ui::ItemCheck item;
        const Eden::Compat::Use use = Eden::Compat::DlcUse(plan, shown_dlc.title_id);
        item.used = use == Eden::Compat::Use::used;
        item.left_out = use == Eden::Compat::Use::left_out;
        if (const Eden::Compat::Dlc* known = facts.FindDlc(shown_dlc.title_id);
            known && !Eden::Compat::DlcFits(facts, *known, shown.update)) {
            item.fit = pe::ui::Fit::no;
            item.note = DlcNote(known->required);
        }
        check.dlc.push_back(std::move(item));
    }
    for (const Eden::Compat::Item& item : Eden::Compat::Conflicts(facts, choice, shown.update)) {
        std::string name = item.mod;
        if (item.dlc != 0) {
            check.conflict_dlc.push_back(item.dlc);
            for (const pe::ui::VersionDlc& known : dlc)
                if (known.title_id == item.dlc) name = known.label;
        } else {
            check.conflict_mods.push_back(item.mod);
        }
        check.conflicts += (check.conflicts.empty() ? "" : ", ") + name;
    }
    check.problem = BlockingProblem(facts, plan, shown.update);
    return check;
}
std::vector<std::string> ModNames(std::uint64_t title_id) {
    std::vector<std::string> names;
    for (const Eden::Mods::Mod& mod : GameMods(title_id))
        names.push_back(mod.name);
    return names;
}
} // namespace

Eden::GameVersions::Title EdenServices::CurrentVersions(std::uint64_t title_id, const TitleContents& contents) {
    const std::lock_guard versions(versions_lock_);
    const Eden::GameVersions::Title stored = Eden::GameVersions::Load(title_id);
    bool changed = false;
    Eden::GameVersions::Title now = Eden::GameVersions::Current(stored, contents.updates, &changed);
    const std::vector<std::string> mods = ModNames(title_id);
    for (Eden::GameVersions::Version& version : now.versions) {
        const std::string before = version.boot;
        // (Its file is in the one the game is now.)
        if (!version.base.empty() && std::find(contents.files.begin(), contents.files.end(), version.base) == contents.files.end())
            for (const Eden::JoinedGames::File& file : Eden::JoinedGames::Mine().Find(contents.primary).files)
                if (Eden::JoinedGames::Mine().Is(file, version.base)) {
                    version.base.clear();
                    changed = true;
                    break;
                }
        (void)ResolveVersion(version, contents.files, contents.primary, contents.updates, mods);
        changed = changed || version.boot != before;
    }
    if (changed && !Eden::GameVersions::Store(title_id, now)) Eden::Report("versions", "Could not save a game's versions");
    return now;
}

std::vector<Eden::HomeTiles::Game> EdenServices::VersionTiles() {
    std::vector<Eden::HomeTiles::Game> tiles;
    std::map<std::uint64_t, TitleContents> read;
    {
        const std::lock_guard state(state_lock_);
        read = contents_;
    }
    for (const auto& [title_id, contents] : read) {
        if (contents.primary.empty() || RomPath(contents.primary).rfind("/nfs/", 0) == 0) continue;
        for (const Eden::GameVersions::Version& version : Eden::GameVersions::Load(title_id).versions) {
            if (!version.tile) continue;
            tiles.push_back({Eden::JoinedGames::Mine().TileKey(contents.primary) + std::string{Eden::GameVersions::kTileMark} + version.id,
                             version.name.empty() ? SuggestedName(version) : version.name,
                             Eden::GameVersions::TileRom(RomPath(contents.primary), version.id), contents.cover, title_id});
        }
    }
    return tiles;
}

pe::ui::GameVersions EdenServices::game_versions(const std::string& file) {
    // Not behind bridge_: the picker opens when a game is pressed, also while the Library is read
    // again in the background (Lookup).
    pe::ui::GameVersions result;
    try {
        std::uint64_t title_id = 0;
        TitleContents contents;
        if (!Lookup(file, title_id, contents)) return result;
        const Eden::GameVersions::Title now = CurrentVersions(title_id, contents);
        const std::vector<std::string> mods = ModNames(title_id);
        result.title_id = title_id;
        result.last = now.last;
        result.automatic = now.automatic;
        result.files = contents.files;
        for (const auto& update : contents.updates) result.updates.push_back({update.version, update.label, update.file});
        result.dlc = contents.dlc;
        {
            std::vector<std::uint32_t> updates;
            for (const auto& update : contents.updates) updates.push_back(update.version);
            std::vector<std::uint64_t> dlc;
            for (const auto& one : contents.dlc) dlc.push_back(one.title_id);
            const FileSys::LockedSummary summary = FileSys::SummarizeLocked(contents.locked, updates, dlc);
            result.locked_update = summary.update;
            result.locked_dlc = summary.dlc;
            result.locked_ticket = summary.unusable_ticket;
            // The file named holds the update when one is locked, else a DLC.
            for (std::size_t i = 0; i < contents.locked.size(); ++i)
                if (contents.locked[i].update == summary.update) {
                    result.locked_file = contents.locked_files[i];
                    break;
                }
        }
        result.mods = mods;
        const Eden::Compat::Facts facts = FactsOf(title_id, contents);
        for (Eden::GameVersions::Version version : now.versions) {
            pe::ui::GameVersion shown;
            shown.problem = ResolveVersion(version, contents.files, contents.primary, contents.updates, mods);
            // A version whose own mods do not fit its update does not start (content_compat.h).
            const Eden::Compat::Plan plan =
                Eden::Compat::Resolve(facts, Eden::GameVersions::ChoiceFor(title_id, facts, &version, 0, true));
            if (shown.problem.empty()) shown.problem = BlockingProblem(facts, plan, version.update);
            shown.mods_used = static_cast<int>(plan.mods.size());
            shown.dlc_used = static_cast<int>(plan.dlc.size());
            shown.id = version.id;
            shown.named = !version.name.empty();
            shown.name = shown.named ? version.name : SuggestedName(version);
            shown.base = version.base;
            shown.update = version.update;
            shown.update_label = version.update_label;
            shown.dlc_off = version.dlc_off;
            shown.own_mods = version.own_mods;
            shown.mods = version.mods;
            shown.save = version.save;
            shown.tile = version.tile;
            result.list.push_back(std::move(shown));
        }
    } catch (const std::exception& error) {
        Eden::Report("versions", error.what());
    }
    return result;
}

bool EdenServices::set_game_versions(const std::string& file, const std::vector<pe::ui::GameVersion>& list) {
    std::vector<Eden::HomeTiles::Game> tiles;
    std::string primary;
    {
        std::uint64_t title_id = 0;
        TitleContents contents;
        if (!Lookup(file, title_id, contents)) return false;
        const std::lock_guard versions(versions_lock_);
        const Eden::GameVersions::Title stored = Eden::GameVersions::Load(title_id);
        const std::vector<std::string> mods = ModNames(title_id);
        Eden::GameVersions::Title next;
        next.own = true;
        next.next = stored.next;
        for (const pe::ui::GameVersion& shown : list) {
            Eden::GameVersions::Version version;
            version.id = shown.id;
            // A new one gets the next number, never given before: its save folder is nobody's yet.
            if (!Eden::GameVersions::ValidKey(version.id) || next.Find(version.id)) {
                do version.id = std::to_string(next.next++);
                while (next.Find(version.id) || stored.Find(version.id));
            }
            version.name = shown.named ? shown.name.substr(0, 128) : std::string{};
            if (std::find(contents.files.begin(), contents.files.end(), shown.base) != contents.files.end() &&
                shown.base != contents.primary)
                version.base = shown.base;
            version.update = shown.update;
            version.update_label = shown.update ? shown.update_label : std::string{};
            version.dlc_off = shown.dlc_off;
            version.own_mods = shown.own_mods;
            if (version.own_mods) version.mods = shown.mods;
            version.save = shown.save == Eden::GameVersions::kMainSave ? std::string{Eden::GameVersions::kMainSave} :
                           Eden::GameVersions::ValidKey(shown.save) ? shown.save : version.id;
            version.tile = shown.tile && home_available_;
            (void)ResolveVersion(version, contents.files, contents.primary, contents.updates, mods);
            next.versions.push_back(std::move(version));
        }
        next.last = next.Find(stored.last) ? stored.last : next.versions.empty() ? std::string{} : next.versions.front().id;
        if (!Eden::GameVersions::Store(title_id, next)) return false;
        primary = contents.primary;
        bool read = false;
        {
            const std::lock_guard state(state_lock_);
            read = contents_.contains(title_id);
        }
        if (read) tiles = VersionTiles();
    }
    // The tiles of single versions follow at once (home_tiles.h takes away the ones no longer asked for).
    if (home_available_ && !primary.empty()) {
        {
            const std::lock_guard home(home_lock_);
            const std::string mark = Eden::JoinedGames::Mine().TileKey(primary) + std::string{Eden::GameVersions::kTileMark};
            std::erase_if(home_games_, [&](const Eden::HomeTiles::Game& game) { return game.file.rfind(mark, 0) == 0; });
            for (Eden::HomeTiles::Game& tile : tiles)
                if (tile.file.rfind(mark, 0) == 0) home_games_.push_back(std::move(tile));
        }
        StartHomeSync();
    }
    return true;
}

bool EdenServices::choose_version(const std::string& file, const std::string& id) {
    try {
        std::uint64_t title_id = 0;
        TitleContents contents;
        if (!Lookup(file, title_id, contents)) return false;
        const std::lock_guard versions(versions_lock_);
        Eden::GameVersions::Title now = CurrentVersions(title_id, contents);
        if (!now.Find(id)) return now.versions.empty();
        now.last = id;
        return Eden::GameVersions::Store(title_id, now);
    } catch (const std::exception& error) {
        Eden::Report("versions", error.what());
        return false;
    }
}

pe::ui::VersionCheck EdenServices::check_version(const std::string& file, const pe::ui::GameVersion& version) {
    try {
        std::uint64_t title_id = 0;
        TitleContents contents;
        if (!Lookup(file, title_id, contents)) return {};
        return CheckVersion(title_id, FactsOf(title_id, contents), ModNames(title_id), contents.dlc, version);
    } catch (const std::exception& error) {
        Eden::Report("versions", error.what());
        return {};
    }
}

bool EdenServices::set_mod_works_with(std::uint64_t title_id, const std::string& name, const pe::ui::WorksWith& works) {
    Eden::Compat::WorksWith said;
    said.any = works.any;
    said.updates = works.updates;
    const bool saved = Eden::SaveModWorksWith(title_id, name, Eden::Compat::WorksWithTokens(said));
    if (!saved) Eden::Report("settings", "Could not write a mod's Works with");
    return saved;
}

std::optional<std::string> EdenServices::ask_version_name(const std::string& initial, const std::atomic<bool>& stop) {
    Eden::TextRequest request;
    request.title = u"Version name";
    request.initial = Common::UTF8ToUTF16(initial);
    request.max_length = 64;
    const auto answer = Eden::AskSystemKeyboard(request, stop);
    if (answer.outcome == Eden::TextOutcome::unavailable)
        throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != Eden::TextOutcome::accepted) return std::nullopt;
    return Common::UTF16ToUTF8(answer.text);
}

pe::ui::UpdateCheck EdenServices::update_check() {
    const Eden::UpdateNotice::Status status = Eden::UpdateNotice::LastCheck();
    pe::ui::UpdateCheck check;
    check.state = static_cast<pe::ui::UpdateCheck::State>(status.state);  // the same order
    check.version = status.version;
    const std::time_t checked = static_cast<std::time_t>(status.checked);
    char label[32]{};
    if (checked != 0)
        if (const std::tm* local = std::localtime(&checked))
            (void)std::strftime(label, sizeof(label), "%Y-%m-%d %H:%M", local);
    check.when = label;
    check.stable_available = Eden::UpdateNotice::StableAvailable();
    return check;
}

void EdenServices::check_for_update() {
    Eden::UpdateNotice::CheckNow(Eden::Settings::LoadAppWide(Eden::SettingsFile()).update_channel);
}

bool EdenServices::take_stable_note() { return Eden::UpdateNotice::TakeStableNote(); }

bool EdenServices::take_update(pe::ui::UpdateOffer* offer) {
    Eden::UpdateNotice::Offer found;
    if (!Eden::UpdateNotice::Take(&found)) return false;
    offer->version = found.version;
    offer->size = found.size;
    offer->installable = found.installable;
    offer->notes = found.notes;
    offer->notes_truncated = found.notes_truncated;
    offer->asked = found.asked;
    return true;
}

bool EdenServices::start_update() { return Eden::UpdateNotice::Begin(); }

pe::ui::UpdateStatus EdenServices::update_status() {
    const Eden::UpdateNotice::Progress progress = Eden::UpdateNotice::Poll();
    pe::ui::UpdateStatus status;
    status.phase = static_cast<pe::ui::UpdatePhase>(progress.phase);  // the same order
    status.done = progress.done;
    status.total = progress.total;
    status.error = progress.error;
    return status;
}

void EdenServices::cancel_update() { Eden::UpdateNotice::Cancel(); }

bool EdenServices::apply_update() { return Eden::UpdateNotice::Apply(); }

void EdenServices::finish_update() { Eden::UpdateNotice::Finish(); }

std::string EdenServices::figure_file(const std::string& character) { return CharacterFile(character, "figure.glb"); }
std::string EdenServices::character_picture(const std::string& character, const std::string& name) { return CharacterFile(character, name + ".png"); }

std::vector<pe::ui::Profile> EdenServices::profiles() {
    const auto who = Eden::Profiles::Resolve(user_);
    const auto hidden = Eden::Profiles::Hidden(who.profiles);
    std::vector<pe::ui::Profile> list;
    for (std::size_t index = 0; index < who.profiles.size(); ++index)
    {
        const auto& profile = who.profiles[index];
        const auto pictures = Eden::Profiles::LoadPictures(profile, CharacterFolder());
        list.push_back({profile.name, static_cast<int>(index) == who.current,
                        Eden::Profiles::LoadCharacter(profile.Key()).name, pictures.files, pictures.chosen, pictures.own,
                        hidden[index], {}});
        const auto out = Eden::Profiles::NotInGames(who.profiles, profile.Key());
        for (std::size_t other = 0; other < out.size(); ++other)
            if (out[other]) list.back().left_out.push_back(static_cast<int>(other));
    }
    return list;
}

std::optional<std::string> EdenServices::ask_profile_name(const std::string& initial, bool character,
                                                          const std::atomic<bool>& stop) {
    Eden::TextRequest request;
    request.title = character ? u"The character's name" : u"User name";
    request.initial = Common::UTF8ToUTF16(initial);
    request.max_length = Eden::Profiles::kNameBytes - 1;
    const auto answer = Eden::AskSystemKeyboard(request, stop);
    if (answer.outcome == Eden::TextOutcome::unavailable)
        throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != Eden::TextOutcome::accepted) return std::nullopt;
    return Common::UTF16ToUTF8(answer.text);
}

pe::ui::NameResult EdenServices::name_profile(int index, const std::string& name) {
    using pe::ui::NameResult;
    auto list = Eden::Profiles::Read();
    if (index < 0 || index >= static_cast<int>(list.size())) return NameResult::failed;
    const auto named = Eden::Profiles::SetName(list, static_cast<std::size_t>(index), name);
    if (named == Eden::Profiles::Named::empty) return NameResult::empty;
    if (!Eden::Profiles::Write(list)) return NameResult::failed;
    KeepSaveSyncFile(list);
    return named == Eden::Profiles::Named::cut        ? NameResult::cut
           : named == Eden::Profiles::Named::numbered ? NameResult::numbered
                                                      : NameResult::saved;
}

pe::ui::NameResult EdenServices::name_character(int index, const std::string& name) {
    using pe::ui::NameResult;
    const auto list = Eden::Profiles::Read();
    if (index < 0 || index >= static_cast<int>(list.size())) return NameResult::failed;
    const std::string key = list[static_cast<std::size_t>(index)].Key();
    auto character = Eden::Profiles::LoadCharacter(key);
    character.name = name;
    if (!Eden::Profiles::SaveCharacter(key, character)) return NameResult::failed;
    const std::string wanted = Eden::Profiles::CleanName(name);
    return Eden::Profiles::FitName(wanted) != wanted ? NameResult::cut : NameResult::saved;
}

bool EdenServices::choose_profile_picture(int index, int picture) {
    const auto list = Eden::Profiles::Read();
    if (index < 0 || index >= static_cast<int>(list.size())) return false;
    return Eden::Profiles::ChoosePicture(list[static_cast<std::size_t>(index)], picture, CharacterFolder());
}

pe::ui::ProfileArrival EdenServices::take_profile_arrival() { return std::exchange(arrival_, {}); }

bool EdenServices::choose_profile(int index) {
    if (rooms_.GetSnapshot().phase != Eden::Multiplayer::Phase::Idle) return false;
    const auto who = Eden::Profiles::Resolve(user_);
    if (index < 0 || index >= static_cast<int>(who.profiles.size())) return false;
    const auto& profile = who.profiles[static_cast<std::size_t>(index)];
    if (!Eden::Profiles::Choose(profile, user_)) return false;
    play_times_read_ = false; // each profile has its own (play_time.h)
    HomeArt(HomePictureNow(false), preferences().surfaces);
    Eden::Report("profile", "Another user plays now");
    return true;
}

int EdenServices::add_profile() {
    auto list = Eden::Profiles::Read();
    if (list.empty() || list.size() >= Eden::Profiles::kMax) return -1;
    // A signed-in PS5 user's name when no profile has it yet, else the next "User" name.
    std::string name = Eden::Profiles::FreeName(list);
    for (const std::string& candidate : ProfileNames()) {
        if (std::none_of(list.begin(), list.end(), [&](const auto& p) { return p.name == candidate; })) {
            name = candidate;
            break;
        }
    }
    list.push_back(Eden::Profiles::Make(name));
    if (!Eden::Profiles::Write(list)) return -1;
    // It starts with the settings of whoever made it; from then on they are its own.
    (void)Eden::Profiles::Seed(list.back());
    KeepSaveSyncFile(list);
    Eden::Report("profile", "A user was added");
    return static_cast<int>(list.size()) - 1;
}

bool EdenServices::rename_profile(int index, int step) {
    auto list = Eden::Profiles::Read();
    if (index < 0 || index >= static_cast<int>(list.size())) return false;
    auto& profile = list[static_cast<std::size_t>(index)];
    // The names nobody else has; this profile's own name keeps its place among them.
    std::vector<std::string> names;
    for (const std::string& name : ProfileNames()) {
        const bool taken = std::any_of(list.begin(), list.end(), [&](const auto& other) {
            return &other != &profile && other.name == name;
        });
        if (!taken) names.push_back(name);
    }
    if (names.empty()) return false;
    const auto at = std::find(names.begin(), names.end(), profile.name);
    const int count = static_cast<int>(names.size());
    const int from = at == names.end() ? (step > 0 ? -1 : 0) : static_cast<int>(at - names.begin());
    profile.name = names[static_cast<std::size_t>(((from + step) % count + count) % count)];
    if (!Eden::Profiles::Write(list)) return false;
    KeepSaveSyncFile(list);
    return true;
}

bool EdenServices::hide_profile(int index, bool hidden) {
    return index >= 0 && Eden::Profiles::SetHidden(Eden::Profiles::Read(), static_cast<std::size_t>(index), hidden);
}

bool EdenServices::leave_out_profile(int index, int other, bool out) {
    return index >= 0 && other >= 0 &&
           Eden::Profiles::SetNotInGames(Eden::Profiles::Read(), static_cast<std::size_t>(index), static_cast<std::size_t>(other), out);
}

bool EdenServices::remove_profile(int index) {
    const auto who = Eden::Profiles::Resolve(user_);
    auto list = who.profiles;
    if (list.size() < 2 || index < 0 || index >= static_cast<int>(list.size()) || index == who.current) return false;
    const std::string name = list[static_cast<std::size_t>(index)].name;
    const auto gone = list[static_cast<std::size_t>(index)];
    list.erase(list.begin() + index);
    if (!Eden::Profiles::Write(list)) return false;
    (void)Eden::Profiles::Forget(gone);
    KeepSaveSyncFile(list);
    // Its save data stays where it is (nand/user/save/.../<ID>): removing a name destroys nothing.
    Eden::Report("profile", "A user was removed from the list (its save data stays on the console)");
    return true;
}

bool EdenServices::game_exists(const std::string& file) {
    return IsGameFile(file, RomPath(file)) && IsFile(RomPath(file));
}

bool EdenServices::docked(std::uint64_t title_id) { return Eden::LoadGameDocked(title_id); }

bool EdenServices::set_docked(std::uint64_t title_id, bool docked) {
    return Eden::SaveGameDocked(title_id, docked);
}

static_assert(pe::ui::kGameButtons == Eden::kGameButtons && pe::ui::kPadButtons == Eden::kPadButtons &&
              pe::ui::kDefaultMapping == Eden::kDefaultMapping, "the launcher's button mapping differs");
static_assert(std::tuple_size_v<decltype(pe::ui::GameSettings::performance)> == Eden::kPerformanceSwitches);
// The launcher's overlay rows walk the field bits in order and its sizes and corners by index.
static_assert(pe::ui::kDefaultHudFields == static_cast<int>(Eden::kHudFieldDefault) &&
              Eden::kHudFieldCount == 12 && Eden::kHudSizes == 3 && Eden::kHudCorners == 4,
              "the launcher's FPS overlay options differ");

pe::ui::GameSettings EdenServices::game_settings(std::uint64_t title_id) {
    const Eden::GameSettings saved = Eden::LoadGameSettings(title_id);
    pe::ui::GameSettings result;
    result.renderer = saved.renderer;
    result.resolution = saved.resolution;
    result.filter = saved.upscaling_filter;
    result.refresh = saved.refresh;
    result.hud = saved.hud;
    result.frame_gen = saved.frame_gen;
    result.frame_gen_type = saved.frame_gen_type;
    result.frame_gen_target = saved.frame_gen_target;
    result.volume = saved.volume;
    result.mute = saved.mute;
    result.vibration = saved.vibration;
    result.language = saved.language;
    result.controller = saved.controller;
    result.own_mapping = saved.own_mapping;
    result.mapping = saved.mapping;
    result.performance = saved.performance;
    result.rng_seed = saved.rng_seed;
    // The console memory size (memory_size.h): kept apart from the settings above.
    result.memory_size = Eden::MemorySize::LoadChoice(title_id);
    const Eden::MemorySize::Learned learned = Eden::MemorySize::LoadLearned(title_id);
    result.memory_auto = learned.last;
    result.memory_auto_for_mods = learned.for_mods;
    result.anti_aliasing = saved.anti_aliasing;
    result.anisotropy = saved.anisotropy;
    return result;
}

bool EdenServices::set_game_settings(std::uint64_t title_id, const pe::ui::GameSettings& settings) {
    Eden::GameSettings value;
    value.renderer = settings.renderer;
    value.resolution = settings.resolution;
    value.upscaling_filter = settings.filter;
    value.refresh = settings.refresh;
    value.hud = settings.hud;
    value.frame_gen = settings.frame_gen;
    value.frame_gen_type = settings.frame_gen_type;
    value.frame_gen_target = settings.frame_gen_target;
    value.volume = settings.volume;
    value.mute = settings.mute;
    value.vibration = settings.vibration;
    value.language = settings.language;
    value.controller = settings.controller;
    value.own_mapping = settings.own_mapping;
    value.mapping = settings.mapping;
    value.performance = settings.performance;
    value.rng_seed = settings.rng_seed;
    value.anti_aliasing = settings.anti_aliasing;
    value.anisotropy = settings.anisotropy;
    const bool saved = Eden::SaveGameSettings(title_id, value) &&
                       Eden::MemorySize::SaveChoice(title_id, settings.memory_size);
    if (!saved) Eden::Report("settings", "Could not write game settings");
    return saved;
}

pe::ui::Preferences EdenServices::preferences() {
    const Eden::Preferences saved = Eden::LoadPreferences();
    pe::ui::Preferences result;
    result.hud = saved.hud;
    result.hud_fields = saved.hud_fields;
    result.hud_size = saved.hud_size;
    result.hud_corner = saved.hud_corner;
    result.volume = saved.volume;
    result.mute = saved.mute;
    result.detailed_logging = saved.detailed_logging;
    result.immediate_logs = saved.immediate_logs;
    result.logs = saved.logs;
    result.renderer = saved.backend == Eden::GraphicsBackend::OpenGL ? 0 : 1;
    result.resolution = saved.resolution;
    result.filter = saved.upscaling_filter;
    result.refresh = saved.refresh;
    result.output = saved.output;
    result.frame_gen = saved.frame_gen;
    result.anti_aliasing = saved.anti_aliasing;
    result.anisotropy = saved.anisotropy;
    result.fsr_sharpness = saved.fsr_sharpness;
    result.amd_fsr31 = saved.amd_fsr31;
    result.frame_gen_type = saved.frame_gen_type;
    result.frame_gen_target = saved.frame_gen_target;
    result.vibration = saved.vibration;
    result.vibration_strength = saved.vibration_strength;
    result.rumble_feel = saved.rumble_feel;
    result.menu_rumble = saved.menu_rumble;
    result.language = saved.language;
    result.menu_volume = saved.menu_volume;
    result.large_text = saved.large_text;
    result.high_contrast = saved.high_contrast;
    result.reduce_motion = saved.reduce_motion;
    result.achievements = saved.achievements;
    result.achievement_popup = saved.achievement_popup, result.achievement_sound = saved.achievement_sound;
    result.achievement_sharing = saved.achievement_sharing, result.achievement_groups = saved.achievement_groups;
    result.theme = saved.theme;
    result.accent = saved.accent;
    result.app_background = saved.background;
    const auto app = Eden::Settings::LoadAppWide(Eden::SettingsFile());
    result.ask_player_app = app.ask_app;
    result.ask_player_tile = app.ask_tile;
    result.update_channel = app.update_channel;
    result.surfaces = saved.surfaces;
    result.darker_colors = saved.darker_colors;
    result.focus_motion = saved.focus_motion;
    result.background_art = saved.background_art;
    result.art_key = saved.art_key;
    result.interface_sounds = saved.interface_sounds;
    Eden::ParseMusic(Eden::kMenuMusicKeys, saved.menu_music, result.menu_pieces, result.menu_music);
    Eden::ParseMusic(Eden::kHomeMusicKeys, saved.home_music, result.home_pieces, result.home_music);
    result.music_volume = saved.music_volume;
    result.sound_output = saved.sound_output;
    result.home_pictures = saved.home_pictures;
    result.home_name_side = saved.home_name_side;
    result.home_figure = saved.home_figure;
    result.home_last_game = saved.home_last_game;
    result.art_questions = saved.art_questions;
    result.home_look_figure = saved.home_look_figure;
    result.focus_glint = saved.focus_glint;
    result.introduced = saved.introduced;
    result.shown_choices = saved.shown_choices;
    result.new_install = saved.new_install;
    // Settings > Performance: the general values (settings_store.h).
    const Eden::PerformanceSettings speed = Eden::LoadPerformance(0);
    result.block_list = speed.block_list;
    result.async_shaders = speed.async_shaders;
    result.fast_gpu = speed.fast_gpu;
    result.unsafe_cpu = speed.unsafe_cpu;
    result.unsafe_dma = speed.unsafe_dma;
    result.reactive_flushing = speed.reactive_flushing;
    result.skip_invalidation = speed.skip_invalidation;
    const Eden::FixSettings fixes = Eden::LoadFixes();
    result.heap_scratch = fixes.heap_scratch;
    result.gpu_zero_skip = fixes.gpu_zero_skip;
    result.free_hooks = fixes.free_hooks;
    result.asset_store = fixes.asset_store;
    result.guest_cores = fixes.guest_cores;
    result.texture_cache = fixes.texture_cache;
    result.direct_renderer = fixes.direct_renderer;
    result.mapping = saved.mapping;
    return result;
}

bool EdenServices::set_preferences(const pe::ui::Preferences& preferences) {
    Eden::Preferences value;
    value.achievements = preferences.achievements;
    value.achievement_popup = preferences.achievement_popup, value.achievement_sound = preferences.achievement_sound;
    value.achievement_sharing = preferences.achievement_sharing, value.achievement_groups = preferences.achievement_groups;
    value.hud = preferences.hud;
    value.hud_fields = preferences.hud_fields;
    value.hud_size = preferences.hud_size;
    value.hud_corner = preferences.hud_corner;
    value.volume = preferences.volume;
    value.mute = preferences.mute;
    value.detailed_logging = preferences.detailed_logging;
    value.immediate_logs = preferences.immediate_logs;
    value.logs = preferences.logs;
    value.backend = preferences.renderer == 0 ? Eden::GraphicsBackend::OpenGL : Eden::GraphicsBackend::Vulkan;
    value.resolution = preferences.resolution;
    value.upscaling_filter = preferences.filter;
    value.refresh = preferences.refresh;
    value.output = preferences.output;
    value.frame_gen = preferences.frame_gen;
    value.anti_aliasing = preferences.anti_aliasing;
    value.anisotropy = preferences.anisotropy;
    value.fsr_sharpness = preferences.fsr_sharpness;
    value.amd_fsr31 = preferences.amd_fsr31;
    value.frame_gen_type = preferences.frame_gen_type;
    value.frame_gen_target = preferences.frame_gen_target;
    value.vibration = preferences.vibration;
    value.vibration_strength = preferences.vibration_strength;
    value.rumble_feel = preferences.rumble_feel;
    value.menu_rumble = preferences.menu_rumble;
    value.language = preferences.language;
    value.menu_volume = preferences.menu_volume;
    value.large_text = preferences.large_text;
    value.high_contrast = preferences.high_contrast;
    value.reduce_motion = preferences.reduce_motion;
    value.theme = preferences.theme;
    value.accent = preferences.accent;
    value.background = preferences.app_background;
    value.surfaces = preferences.surfaces;
    value.darker_colors = preferences.darker_colors;
    value.focus_motion = preferences.focus_motion;
    value.background_art = preferences.background_art;
    value.art_key = preferences.art_key;
    value.interface_sounds = preferences.interface_sounds;
    value.menu_music = Eden::MusicId(Eden::kMenuMusicKeys, preferences.menu_pieces, preferences.menu_music);
    value.home_music = Eden::MusicId(Eden::kHomeMusicKeys, preferences.home_pieces, preferences.home_music);
    value.music_volume = preferences.music_volume;
    value.sound_output = preferences.sound_output;
    value.home_pictures = preferences.home_pictures;
    value.home_name_side = preferences.home_name_side;
    value.home_figure = preferences.home_figure;
    value.home_last_game = preferences.home_last_game;
    value.art_questions = preferences.art_questions;
    value.home_look_figure = preferences.home_look_figure;
    value.focus_glint = preferences.focus_glint;
    value.introduced = preferences.introduced;
    value.shown_choices = preferences.shown_choices;
    value.mapping = preferences.mapping;
    Eden::PerformanceSettings speed = Eden::LoadPerformance(0);
    speed.block_list = preferences.block_list;
    speed.async_shaders = preferences.async_shaders;
    speed.fast_gpu = preferences.fast_gpu;
    speed.unsafe_cpu = preferences.unsafe_cpu;
    speed.unsafe_dma = preferences.unsafe_dma;
    speed.reactive_flushing = preferences.reactive_flushing;
    speed.skip_invalidation = preferences.skip_invalidation;
    Eden::FixSettings fixes;
    fixes.heap_scratch = preferences.heap_scratch;
    fixes.gpu_zero_skip = preferences.gpu_zero_skip;
    fixes.free_hooks = preferences.free_hooks;
    fixes.asset_store = preferences.asset_store;
    fixes.guest_cores = preferences.guest_cores;
    fixes.texture_cache = preferences.texture_cache;
    fixes.direct_renderer = preferences.direct_renderer;
    const Eden::Preferences before = Eden::LoadPreferences();
    bool saved = Eden::SavePreferences(value) && Eden::SavePerformance(0, speed) && Eden::SaveFixes(fixes);
    if (!saved) Eden::Report("settings", "Could not write preferences");
    if (saved) Eden::Multiplayer::SetDetailedLogging(value.detailed_logging && Eden::Logs::On());
    // Background art switched on, or from another source: fetched now, not at the next library read.
    if (saved && value.background_art &&
        (!before.background_art || before.art_key != value.art_key))
        StartArt();
    if (saved) {
        auto app = Eden::Settings::LoadAppWide(Eden::SettingsFile());
        app.ask_app = preferences.ask_player_app;
        app.ask_tile = preferences.ask_player_tile;
        const bool channel_changed = app.update_channel != preferences.update_channel;
        app.update_channel = preferences.update_channel;
        saved = Eden::Settings::SaveAppWide(app, Eden::SettingsFile());
        if (saved && channel_changed) Eden::UpdateNotice::ChannelChanged(app.update_channel);
        HomeArt(HomePictureNow(before.background != value.background), preferences.surfaces); // (the square follows the look)
    }
    return saved;
}

const std::vector<std::string>& EdenServices::resolution_labels() {
    static const std::vector<std::string> labels = Labels(Eden::kResolutionLabels);
    return labels;
}

const std::vector<std::string>& EdenServices::resolution_keys() {
    static const std::vector<std::string> labels = Labels(Eden::kResolutionKeys);
    return labels;
}

// The launcher's indices are settings_store.h's (resolution_labels, filter_labels and the
// anti-aliasing and texture filtering choices are its tables in its order).
const std::vector<pe::ui::VideoPreset>& EdenServices::video_presets() {
    static const std::vector<pe::ui::VideoPreset> presets = [] {
        static constexpr const char* kNames[] = {TR("Low"), TR("Balanced"), TR("High"), TR("Ultra")};
        static_assert(std::size(kNames) == Eden::VideoPresets::kCount);
        std::vector<pe::ui::VideoPreset> list;
        for (int i = 0; i < Eden::VideoPresets::kCount; ++i) {
            const auto& values = Eden::VideoPresets::kValues[i];
            list.push_back({kNames[i], values.resolution, values.upscaling_filter, values.anti_aliasing,
                            values.anisotropy});
        }
        return list;
    }();
    return presets;
}

pe::ui::VideoRecommendation EdenServices::video_recommendation(std::uint64_t title_id) {
    const auto recommended = Eden::VideoPresets::Recommend(title_id, Eden::VideoPresets::LoadMeasurement(title_id));
    pe::ui::VideoRecommendation result;
    result.at_60 = Eden::GameRates::Load(title_id) >= Eden::kRunsAt60;
    result.preset = recommended.preset;
    result.source = recommended.source == Eden::VideoPresets::Source::tested   ? pe::ui::VideoRecommendation::Source::tested :
                    recommended.source == Eden::VideoPresets::Source::measured ? pe::ui::VideoRecommendation::Source::measured :
                                                                                 pe::ui::VideoRecommendation::Source::none;
    return result;
}

// The library is the user's own copy from Lossless Scaling: <user folder>/lossless/Lossless.dll.
int EdenServices::frame_gen_state() {
#ifdef EDEN_PS5_FRAMEGEN
    return Eden::FileExists(Eden::UserDir() + "/lossless/Lossless.dll") ? 2 : 1;
#else
    return 0;
#endif
}

const std::vector<std::string>& EdenServices::filter_labels() {
    static const std::vector<std::string> labels = Labels(Eden::kUpscalingFilterLabels);
    return labels;
}

const std::vector<std::string>& EdenServices::language_labels() {
    static const std::vector<std::string> labels = Labels(Eden::kLanguageLabels);
    return labels;
}

std::string EdenServices::language_region(int language) {
    static constexpr const char* kRegions[] = {TR("Japan"), TR("USA"), TR("Europe"), TR("Australia"), TR("China"),
                                               TR("Korea"), TR("Taiwan")};
    if (language < 0 || language >= int(std::size(Eden::kLanguageRegions))) return {};
    return tr(kRegions[Eden::kLanguageRegions[language]]);
}

std::string EdenServices::setup_details() {
    return setup_.empty() ?
        tr("Your keys and firmware work.") :
        SetupMessage(setup_) + " " +
            tr("Unencrypted games (.nup files, extracted game folders) start without keys and firmware.");
}

pe::ui::Services::Report EdenServices::make_report(const std::vector<std::string>& games, std::string* file) {
    Eden::ShareLogs::Cleaner cleaner;
    for (const std::string& name : games) cleaner.Game(name);
    for (const pe::ui::Profile& profile : profiles()) {
        cleaner.User(profile.name);
        cleaner.User(profile.character);
    }
    std::fflush(stderr); // (this session's last lines)
    const Eden::ShareLogs::Made made =
        Eden::ShareLogs::Make(Eden::LogsDir(), Eden::UserDir() + "/log", std::string{EDEN_APP_NAME} + " " + version(), cleaner);
    *file = made.file;
    return !made.logs ? Report::no_logs : made.file.empty() ? Report::failed : Report::made;
}

std::string EdenServices::launch_blocked(const std::string& file) {
    if (setup_.empty() || !IsEncryptedGame(file)) return {};
    return fill(tr("This game is encrypted and needs keys and firmware: {0}"), {SetupMessage(setup_)});
}

bool EdenServices::folders(const std::string& directory, std::vector<std::string>* names) {
    bool ok = false;
    *names = ListEntries(directory, true, ok);
    return ok;
}

pe::ui::FolderInfo EdenServices::folder_info(const std::string& directory) {
    pe::ui::FolderInfo info;
    info.keys = Eden::FileExists(JoinPath(directory, "keys/prod.keys"));
    info.firmware = CountFiles(JoinPath(directory, "firmware"), {".nca"});
    info.games = CountFiles(JoinPath(directory, "roms"), {".nsp", ".xci", ".nup"});
    return info;
}

std::string EdenServices::files_folder() { return Eden::AssetsDir(); }
std::string EdenServices::saved_files_folder() { return Eden::LoadSavedAssetsDir(); }
std::string EdenServices::default_files_folder() { return Eden::DataDir(); }

bool EdenServices::set_files_folder(const std::string& directory) {
    const bool saved = Eden::SaveAssetsDir(directory);
    if (!saved) Eden::Report("settings", "Could not write the game files folder");
    return saved;
}

// Two data folders, not chosen yet (data_dir.h).
std::vector<pe::ui::DataFolder> EdenServices::data_folders() {
    std::vector<pe::ui::DataFolder> both;
    const std::string now = Eden::DataDir();
    if (!Eden::FilesystemAccess() || Eden::DataDirState() != EDEN_DATA_OPEN) return both;
    for (const char* path : {EDEN_DATA_DIR_A, EDEN_DATA_DIR_B}) {
        pe::ui::DataFolder folder{path, 0, Eden::SaveCopy::Games(std::string{path} + "/user"), now == path};
        std::error_code error;
        for (std::filesystem::directory_iterator at{std::string{path} + "/roms", error}, end; !error && at != end; at.increment(error))
            ++folder.games;
        both.push_back(std::move(folder));
    }
    return both;
}
bool EdenServices::choose_data_folder(const std::string& path) {
    bool written = true;
    for (const char* folder : {EDEN_DATA_DIR_A, EDEN_DATA_DIR_B}) {
        (void)mkdir((std::string{folder} + "/config").c_str(), 0777);
        std::ofstream out(std::string{folder} + EDEN_DATA_DIR_CHOICE, std::ios::binary | std::ios::trunc);
        out << path << '\n';
        out.close();
        written = written && !out.fail();
    }
    return written;
}

// Folders with games in roms/, a level deep on the console's storage and its drives.
std::vector<pe::ui::DataFolder> EdenServices::game_places() {
    const auto entries = [](const std::string& folder) {
        int count = 0;
        std::error_code error;
        for (std::filesystem::directory_iterator at{folder, error}, end; !error && at != end; at.increment(error)) ++count;
        return count;
    };
    std::vector<pe::ui::DataFolder> places;
    if (!Eden::FilesystemAccess()) return places;
    places.push_back({Eden::DataDir(), entries(Eden::DataDir() + "/roms"), 0, Eden::AssetsDir() == Eden::DataDir()});
    std::vector<std::string> roots{"/data", "/mnt/ext0", "/mnt/ext1"};
    for (int drive = 0; drive < 8; ++drive) roots.push_back("/mnt/usb" + std::to_string(drive));
    for (const std::string& root : roots) {
        std::error_code error;
        for (std::filesystem::directory_iterator at{root, error}, end; !error && at != end && places.size() < 9; at.increment(error)) {
            const std::string path = at->path().string();
            if (path == Eden::DataDir() || !Eden::ValidAssetsDir(path) || !Eden::DirectoryExists(path + "/roms")) continue;
            if (const int games = entries(path + "/roms"); games != 0) places.push_back({path, games, 0, Eden::AssetsDir() == path});
        }
    }
    return places;
}

// Another emulator's saves and games (save_copy.h, game_move.h).
std::vector<pe::ui::OtherEmulator> EdenServices::other_emulators() {
    static constexpr struct {
        const char* name;
        const char* folder;
    } kKnown[] = {{"EglantinePS5", "/data/eglantineps5"}, {"ProsperoEden", "/data/prosperoeden"}, {"Mariachii", "/data/mariachii"}};
    std::vector<pe::ui::OtherEmulator> found;
    if (!Eden::FilesystemAccess()) return found;
    for (const auto& each : kKnown) {
        if (!Eden::DirectoryExists(each.folder)) continue;
        pe::ui::OtherEmulator other{each.name, each.folder, 0, Eden::SaveCopy::GamesIn(each.folder)};
        std::error_code error;
        for (std::filesystem::directory_iterator at{std::string{each.folder} + "/roms", error}, end; !error && at != end; at.increment(error))
            ++other.games;
        using Files = pe::ui::OtherEmulator::Files;
        if (Eden::FilesCopy::HasKeys(each.folder) || Eden::FilesCopy::HasFirmware(each.folder))
            other.files = Eden::FilesCopy::Look(each.folder, Eden::AssetsDir()).Any() ? Files::missing : Files::here;
        if (other.games != 0 || other.saves != 0 || other.files == Files::missing) found.push_back(std::move(other));
    }
    return found;
}
bool EdenServices::can_copy_saves() { return Eden::SaveCopy::Games(Eden::UserDir()) == 0; }
static bool AskForCopy(const std::string& request, const std::string& folder) {
    if (!folder.empty()) return Eden::SaveCopy::Ask(request, folder);
    Eden::SaveCopy::Forget(request);
    return true;
}
std::string EdenServices::files_copy_folder() { return Eden::SaveCopy::Asked(Eden::ConfigFile("copy-files-from.txt")); }
bool EdenServices::set_files_copy_folder(const std::string& folder) { return AskForCopy(Eden::ConfigFile("copy-files-from.txt"), folder); }
std::string EdenServices::save_copy_folder() { return Eden::SaveCopy::Asked(Eden::ConfigFile("copy-saves-from.txt")); }
bool EdenServices::set_save_copy_folder(const std::string& folder) { return AskForCopy(Eden::ConfigFile("copy-saves-from.txt"), folder); }
bool EdenServices::move_games(const std::string& folder, std::string* message) {
    const Eden::GameMove::Result result = Eden::GameMove::Move(folder, Eden::AssetsDir());
    const int left = result.same_name + result.other_drive + result.failed;
    Eden::Report("games", ("moved from " + folder + ": " + std::to_string(result.games) + " games, " + std::to_string(left) + " things left").c_str());
    *message = left == 0 ? fill(tr("Games moved: {0}."), {std::to_string(result.games)}) :
                           fill(tr("Games moved: {0}. Left where they were: {1} (same name here, or another drive)."),
                                {std::to_string(result.games), std::to_string(left)});
    return result.failed == 0;
}

int EdenServices::filesystem_access() { return Eden::FilesystemAccessStatus(); }

#ifdef EDEN_SAVE_IMPORT
// Save transfer (ryujinx_saves.h): a save comes in from save-import/<title ID>/ or a Ryujinx data
// folder in ryujinx/, and goes out to save-export/, all next to roms/.
bool EdenServices::save_transfer_available() { return true; }

pe::ui::SaveSource EdenServices::save_import_source(std::uint64_t title_id) {
    switch (eden_save_import_source(title_id)) {
    case EDEN_SAVE_FOLDER: return pe::ui::SaveSource::folder;
    case EDEN_SAVE_RYUJINX: return pe::ui::SaveSource::ryujinx;
    default: return pe::ui::SaveSource::none;
    }
}

bool EdenServices::save_import(std::uint64_t title_id, std::string* message) {
    char backup[256]{};
    switch (eden_save_import(title_id, backup, sizeof(backup))) {
    case EDEN_SAVE_DONE:
        *message = backup[0] ? tr("Imported. The save it replaced was backed up.") : tr("Imported.");
        return true;
    case EDEN_SAVE_NOTHING: {
        char title[17]{};
        std::snprintf(title, sizeof(title), "%016llX", static_cast<unsigned long long>(title_id));
        *message = fill(tr("To import, copy a Ryujinx folder to ryujinx/ or a save to save-import/{0}/, next to roms/."),
                        {title});
        return false;
    }
    case EDEN_SAVE_NO_USER:
        *message = tr("Start any game once before importing a save.");
        return false;
    default:
        *message = tr("Import failed. The current save is unchanged.");
        return false;
    }
}

bool EdenServices::save_export(std::uint64_t title_id, std::string* message) {
    char folder[256]{};
    switch (eden_save_export(title_id, folder, sizeof(folder))) {
    case EDEN_SAVE_DONE: {
        // The end of the path tells it apart: save-export/<title ID>-<date>-<time>.
        const std::string path = folder;
        const std::size_t name = path.rfind("save-export/");
        *message = fill(tr("Exported to {0}."), {name == std::string::npos ? path : path.substr(name)});
        return true;
    }
    case EDEN_SAVE_NOTHING:
        *message = tr("This game has no save to export yet.");
        return false;
    default:
        *message = tr("The save could not be copied out. Check that the game files folder can be written to.");
        return false;
    }
}
#else
bool EdenServices::save_transfer_available() { return false; }
pe::ui::SaveSource EdenServices::save_import_source(std::uint64_t) { return pe::ui::SaveSource::none; }
bool EdenServices::save_import(std::uint64_t, std::string*) { return false; }
bool EdenServices::save_export(std::uint64_t, std::string*) { return false; }
#endif

// Mods (headless/mods.h): what the game files folder's mods/<title ID>/ holds for a game, which
// of them are switched off and which cheats are chosen (settings_store.h).
std::vector<pe::ui::Mod> EdenServices::mods(std::uint64_t title_id) {
    std::vector<pe::ui::Mod> result;
    const auto from_site = Eden::ModInstall::Installed(Eden::AssetsPath("mods"), title_id);
    const std::set<std::string> newer = browser_ ? browser_->newer() : std::set<std::string>{};
    const auto off = Eden::LoadDisabledMods(title_id);
    const auto chosen = Eden::LoadChosenCheats(title_id);
    // Read anew when the list asks again after a moment: mods may have been copied in meanwhile.
    const std::vector<Eden::Mods::Mod> listed = GameMods(title_id);
    for (const Eden::Mods::Mod& mod : listed) {
        pe::ui::Mod shown;
        shown.name = mod.name;
        shown.kind = KindText(mod.kinds);
        shown.given = mod.given;
        if (mod.layout == Eden::Mods::Layout::contents)
            shown.where = tr("Atmosphere layout");
        else if (mod.layout == Eden::Mods::Layout::loose)
            shown.where = mod.given ? tr("Given to this game") : tr("Recognised by its files");
        shown.enabled = std::find(off.begin(), off.end(), mod.name) == off.end();
        for (const auto& cheat : mod.cheats)
            shown.cheats.push_back({cheat.name, std::find(chosen.begin(), chosen.end(), cheat.id) != chosen.end()});
        shown.database = mod.name == Eden::Cheats::kDatabaseMod && Eden::CheatFiles::Ours(mod.folder);
        if (const auto found = from_site.find(mod.name); found != from_site.end()) shown.site = found->second.mod;
        shown.newer = shown.site != 0 && newer.contains(mod.name);
        shown.cheats_only = mod.kinds == Eden::Mods::kCheats;
        result.push_back(std::move(shown));
    }
    // How each goes with the version that launches (content_compat.h): the chosen one, else the
    // newest installed update. In a game with versions, a mod whose version is not set is left out,
    // and a version with its own list of mods uses only those.
    try {
        Eden::Compat::Facts facts;
        std::uint32_t newest = 0;
        {
            const std::lock_guard lock(compat_lock_);
            if (const auto found = compat_.find(title_id); found != compat_.end()) {
                facts.builds = found->second.builds;
                facts.dlc = found->second.dlc;
                newest = found->second.newest;
            }
        }
        facts.mods = Eden::GameVersions::ModFacts(listed, title_id);
        const Eden::GameVersions::Title stored = Eden::GameVersions::Load(title_id);
        const Eden::GameVersions::Version* launches = Eden::GameVersions::Chosen(stored, {});
        const Eden::Compat::Choice choice =
            Eden::GameVersions::ChoiceFor(title_id, facts, launches, newest, !stored.versions.empty());
        const Eden::Compat::Plan plan = Eden::Compat::Resolve(facts, choice);
        // Two releases of one mod never run together (mod_source.h), as at the game's start.
        const std::set<std::string> others =
            Eden::ModInstall::OtherReleases(from_site, Eden::LoadDisabledMods(title_id), choice.update);
        for (pe::ui::Mod& shown : result) shown.other_release = others.contains(shown.name);
        // Cheats an earlier version downloaded: only those for the code of the update that starts. When its build ID
        // could not be read, all of them, and said so.
        const Eden::Compat::Build* build = facts.FindBuild(choice.update);
        for (std::size_t i = 0; i < result.size(); ++i) {
            pe::ui::Mod& shown = result[i];
            if (!shown.database) continue;
            if (!build || build->ids.empty()) {
                shown.cheats_note = tr("Game version unknown: some cheats may be for other versions");
                continue;
            }
            std::string folder;
            for (const Eden::Mods::Mod& mod : listed)
                if (mod.name == shown.name) folder = mod.folder;
            const std::set<std::string> fitting = Eden::CheatFiles::NamesFor(folder, build->ids);
            std::erase_if(shown.cheats, [&](const pe::ui::Cheat& cheat) {
                return !fitting.contains(Eden::Cheats::Key({}, cheat.name));
            });
            if (shown.cheats.empty()) shown.cheats_note = tr("No cheats for this version of the game");
        }
        // Which cheats have code for that update at all (the player's own files by build ID too).
        if (build && !build->ids.empty())
            for (std::size_t i = 0; i < result.size(); ++i) {
                if (result[i].cheats.empty() || i >= listed.size()) continue;
                const std::set<std::string> fitting = Eden::CheatFiles::NamesFor(listed[i].folder, build->ids);
                if (fitting.empty()) continue; // (no file named by a build: not told)
                for (pe::ui::Cheat& cheat : result[i].cheats)
                    cheat.fits = fitting.contains(Eden::Cheats::Key({}, cheat.name));
            }
        for (pe::ui::Mod& shown : result) {
            const Eden::Compat::ModFacts* mod = facts.FindMod(shown.name);
            if (!mod) continue;
            const Eden::Compat::ModFit fit = Eden::Compat::FitOf(facts, *mod, choice.update);
            shown.fit = FitShown(fit.fit);
            shown.detected = fit.detected;
            shown.works_with.any = mod->stated.any;
            shown.works_with.updates = mod->stated.updates;
            shown.note = ModNote(facts, *mod, fit);
            shown.elsewhere = shown.fit == pe::ui::Fit::no && !fit.fits.empty();
            // For none of them: which it is for, when its download said so.
            if (const auto said = from_site.find(shown.name);
                fit.detected && fit.fits.empty() && said != from_site.end() && !said->second.game.empty()) {
                std::vector<std::uint32_t> have;
                for (const Eden::Compat::Build& each : facts.builds) have.push_back(each.update);
                shown.note = fill(tr("Built for {0} of the game, you have {1}"), {said->second.game, UpdatesShown(facts, have)});
            }
            // Fits some of the installed versions and not others: they are named.
            std::vector<std::string> fitting_labels;
            std::size_t installed_builds = 0;
            for (const Eden::Compat::Build& other : facts.builds) {
                ++installed_builds;
                if (Eden::Compat::FitOf(facts, *mod, other.update).fit == Eden::Compat::Fit::yes)
                    fitting_labels.push_back(other.label.empty() ? std::string{tr("No update")} : other.label);
            }
            if (!fitting_labels.empty() && fitting_labels.size() < installed_builds) {
                std::string list = fitting_labels.front();
                for (std::size_t n = 1; n < fitting_labels.size(); ++n)
                    list = fill(n + 1 == fitting_labels.size() ? tr("{0} and {1}") : tr("{0}, {1}"), {list, fitting_labels[n]});
                const std::string only = fill(tr("For {0}"), {list});
                shown.note = shown.note.empty() || fit.fit == Eden::Compat::Fit::no ? only : shown.note + ", " + only;
            }
            if (choice.own_mods && std::find(choice.mods.begin(), choice.mods.end(), shown.name) == choice.mods.end()) {
                shown.left_out = shown.enabled;
                shown.note = tr("Not in the chosen version's mods");
            }
            // In a collection: which of its games the patches and cheats are for.
            if (build) {
                std::string parts;
                for (const int part : Eden::Compat::PartsFitting(*build, mod->ids, mod->cheat_ids)) {
                    std::string name = Eden::Compat::PartName(title_id, part);
                    if (name.empty()) name = fill(tr("game {0}"), {std::to_string(part)});
                    parts += (parts.empty() ? "" : ", ") + name;
                }
                if (!parts.empty())
                    shown.note = shown.note.empty() ? fill(tr("Fits {0}"), {parts})
                                                    : fill(tr("Fits {0}"), {parts}) + ", " + shown.note;
            }
            if (shown.other_release) {
                shown.left_out = true;
                shown.note = tr("This version uses another download of it");
            }
            for (const Eden::Compat::Item& left : plan.left)
                if (left.mod == shown.name) {
                    shown.left_out = true;
                    if (left.why == Eden::Compat::Why::version_not_set)
                        shown.note = tr("Version not set, so the game's versions don't use it");
                }
        }
    } catch (const std::exception& error) {
        Eden::Report("mods", error.what());
    }
    return result;
}

// ---- what can be on together (headless/clashes.h) ----

void EdenServices::check_clashes(std::uint64_t title_id, const std::vector<pe::ui::Mod>& shown, bool mods_on) {
    const std::vector<Eden::Mods::Mod> listed = GameMods(title_id);
    const auto chosen = Eden::LoadChosenCheats(title_id);
    std::vector<Eden::Clashes::Input> inputs;
    for (const Eden::Mods::Mod& mod : listed) {
        const auto found = std::find_if(shown.begin(), shown.end(),
                                        [&](const pe::ui::Mod& entry) { return entry.name == mod.name; });
        if (found == shown.end()) continue;
        Eden::Clashes::Input input;
        input.mod = mod.name;
        input.folder = mod.folder;
        input.patches = mod.patches;
        input.on = mods_on && found->enabled && !found->left_out && found->fit != pe::ui::Fit::no;
        input.run_cheats = true;
        input.shared = Eden::Packed::SharedFolder(Eden::DriveFolders::ModsOf(Eden::AssetsPath("mods"), mod.folder));
        // Every cheat it lists, also those for other versions: none of them runs unless chosen.
        for (const auto& cheat : mod.cheats)
            input.cheats.push_back({cheat.name, std::find(chosen.begin(), chosen.end(), cheat.id) != chosen.end()});
        inputs.push_back(std::move(input));
    }
    clashes_.Ask(title_id, std::move(inputs));
}

pe::ui::ClashState EdenServices::clashes(std::uint64_t title_id) {
    const auto state = clashes_.Get();
    if (state.title != title_id) return {};
    pe::ui::ClashState result{state.checked, state.busy, {}};
    if (!state.checked) return result;
    for (const Eden::Clashes::Clash& clash : state.found) {
        pe::ui::ModClash shown;
        shown.mod = clash.mod;
        shown.cheat = clash.cheat;
        shown.certain = clash.certain;
        shown.with = clash.other_cheat.empty() ? clash.other_mod : clash.other_cheat;
        using Kind = Eden::Clashes::Kind;
        const std::string winner = clash.other_wins ? shown.with : clash.cheat.empty() ? clash.mod : clash.cheat;
        switch (clash.kind) {
        case Kind::file:
            shown.why = fill(tr("Both change the game file {0}. With both on, only {1}'s is used."), {clash.detail, winner});
            break;
        case Kind::program:
            shown.why = fill(tr("Both replace the program file {0}. With both on, only {1}'s is used."), {clash.detail, winner});
            break;
        case Kind::patch: shown.why = tr("Both change the same part of the game's code."); break;
        case Kind::cheat_write: shown.why = tr("Both write to the same place in the game's memory."); break;
        case Kind::cheat_patch: shown.why = tr("One's cheat changes code that the other one changes too."); break;
        case Kind::replaced_program:
            shown.why = tr("One replaces the program that the other's cheats were made for.");
            break;
        }
        shown.off = clash.others;
        result.found.push_back(std::move(shown));
    }
    return result;
}

unsigned EdenServices::clash_revision() { return clashes_.Revision(); }

// ---- the player's cheat files (headless/cheats_files.h) ----

std::string EdenServices::cheats_file(std::uint64_t title_id) {
    const std::vector<std::string> ids = ChosenBuildIds(title_id);
    return mods_folder(title_id) + "Cheats/cheats/" + (ids.empty() ? std::string{"<build ID>"} : Eden::CheatFiles::FileId(ids.front())) + ".txt";
}

bool EdenServices::too_many_cheats(std::uint64_t title_id) {
    if (!Eden::LoadModsEnabled(title_id)) return false;
    return Eden::CheatFiles::TooManyOn(GameMods(title_id), Eden::LoadDisabledMods(title_id),
                                     Eden::LoadChosenCheats(title_id), ChosenBuildIds(title_id));
}

std::vector<std::string> EdenServices::ChosenBuildIds(std::uint64_t title_id) {
    const Eden::GameVersions::Title stored = Eden::GameVersions::Load(title_id);
    const Eden::GameVersions::Version* chosen = Eden::GameVersions::Chosen(stored, {});
    const std::lock_guard lock(compat_lock_);
    if (const auto found = compat_.find(title_id); found != compat_.end()) {
        const std::uint32_t update = chosen ? chosen->update : found->second.newest;
        for (const Eden::Compat::Build& build : found->second.builds)
            if (build.update == update) return build.ids;
    }
    return {};
}

// ---- the mods browser (mod_browser.h) ----

bool EdenServices::show_sensitive_mods() {
    if (show_sensitive_ < 0) show_sensitive_ = Eden::LoadShowSensitiveMods() ? 1 : 0;
    return show_sensitive_ == 1;
}
bool EdenServices::set_show_sensitive_mods(bool on) {
    if (!Eden::SaveShowSensitiveMods(on)) return false;
    show_sensitive_ = on ? 1 : 0;
    return true;
}

// ---- less room for games and mods (space_saver.h) ----

void EdenServices::StartSpace() {
    if (!Eden::FilesystemAccess()) return;
    Eden::SpaceSaver::Setup setup;
    setup.roms = Eden::AssetsPath("roms");
    setup.mods = Eden::AssetsPath("mods");
    setup.kept = Eden::ConfigFile("doubled-games.txt");
    setup.place = [](const std::string& file) {
        std::string path;
        return ShelfPath(file, path) && !Eden::JoinedGames::BehindDrive(path).empty() ? path : std::string{};
    };
    setup.write_helper = Eden::AppFile("page-helper.elf");
    setup.game_mods = [](std::uint64_t title_id) { return GameMods(title_id, true); };
    setup.all_mods = [] { return *ModsIndex(true); };
    OneFileSetup(setup);
    // Said in the folders themselves what other emulators cannot use (elsewhere_note.h).
    const auto note = [](bool fresh) {
        const std::string roms = Eden::AssetsPath("roms");
        std::vector<std::string> made;
        for (const Eden::JoinedGames::Record& record : Eden::JoinedGames::Mine().All())
            if (const std::string path = Eden::JoinedGames::Mine().Place(record); ::access(path.c_str(), F_OK) == 0) made.push_back(path);
        Eden::ElsewhereNote::Games(made, {roms});
        Eden::ElsewhereNote::Compressed(Eden::AssetsPath("mods"), Eden::ModsPack::Folders(*ModsIndex(fresh)));
    };
    setup.changed = [note] { note(true); };
    setup.before_place = [](const std::string& place) { Eden::Leftovers::Before(place); }; // (a stop there is cleaned up too)
    setup.before = [] { Eden::Leftovers::Wait(); };
    jobs_ = std::make_unique<Eden::LongJob::Runner>(
        Eden::LongJob::Runner::Setup{Eden::ConfigFile("long-job.txt"), Eden::ConfigFile("long-job-speeds.txt"), setup.before});
    setup.before = [note] {
        Eden::Leftovers::Wait();
        note(false);
    };
    space_ = std::make_unique<Eden::SpaceSaver>(std::move(setup), *jobs_);
    jobs_->Add("move", [this](const std::string& target, const std::string&) { return MoveJob(target); });
    StartFileCheck([] { return *ModsIndex(true); });
#ifdef MKW_DIAGNOSTIC_INPUT  // (test builds only)
    if (const char* words = std::getenv("EDEN_SPACE_DO"); words && *words) (void)space_->Do(words);
#endif
}
std::vector<std::string> EdenServices::UpdateFiles(std::uint64_t title_id) {
    std::set<std::string> files;
    if (title_id == 0) return {};
    const std::lock_guard lock(bridge_);
    for (const FoundContent& item : ListUpdates())
        if ((item.title_id & kBaseTitleMask) == (title_id & kBaseTitleMask) && !item.path.empty()) files.insert(item.path);
    return {files.begin(), files.end()};
}
std::vector<Eden::Mods::Mod> EdenServices::ModsNow(std::uint64_t title_id) { return GameMods(title_id, true); }
pe::ui::GameSpace EdenServices::game_space(const std::string& file) {
    pe::ui::GameSpace space = space_ ? space_->Game(file) : pe::ui::GameSpace{};
    std::string path;
    if (ShelfPath(file, path)) {
        space.drive = !Eden::JoinedGames::BehindDrive(path).empty();
        space.outside = !space.drive; // (NTFS: it is only read)
    }
    return space;
}
pe::ui::ModsSpace EdenServices::mods_space(std::uint64_t title_id) { return space_ ? space_->ModsOf(title_id) : pe::ui::ModsSpace{}; }
pe::ui::SpaceJob EdenServices::space_job() { return space_ ? space_->State() : pe::ui::SpaceJob{}; }
bool EdenServices::shrink_games(const std::vector<std::string>& files, const std::string& shown) { return space_ && space_->Slim(files, shown); }
pe::ui::LongJob EdenServices::long_job() {
    if (!jobs_) return {};
    if (space_) space_->Next();
    return jobs_->Look();
}
bool EdenServices::pack_mods(std::uint64_t title_id, const std::vector<std::string>& names, bool unpack, const std::string& shown) {
    return space_ && space_->Pack(title_id, names, unpack, shown);
}
bool EdenServices::measure_game(const std::string& file, const std::string& name, std::uint64_t title_id) {
    return space_ && space_->MeasureJoined(file, name, title_id);
}
void EdenServices::stop_space_job() { if (space_) space_->Stop(); }
bool EdenServices::compress_new_mods() {
    if (compress_new_ < 0) compress_new_ = Eden::LoadCompressNewMods() ? 1 : 0;
    return compress_new_ == 1;
}
bool EdenServices::set_compress_new_mods(bool on) {
    if (!Eden::SaveCompressNewMods(on)) return false;
    compress_new_ = on ? 1 : 0;
    return true;
}

Eden::ModBrowser& EdenServices::Browser() {
    if (!browser_) {
        Eden::ModBrowser::Setup setup;
        setup.cache = Eden::ConfigFile("mods-browser");
        setup.mods = Eden::AssetsPath("mods");
        setup.choices = Eden::ConfigFile("gamebanana.json");
        setup.keep_picture = [](const std::string& encoded, const std::string& path, int width, int height) {
            pe::gfx::Image picture;
            return Eden::ArtKeep::Decode(encoded, &picture) && pe::gfx::save_tga(path, pe::gfx::fill_resize(picture, width, height));
        };
        setup.show_sensitive = [] { return Eden::LoadShowSensitiveMods(); };
        setup.fetcher = Eden::ConsoleFetcher();
        setup.page_helper = Eden::AppFile("page-helper.elf");
        browser_ = std::make_unique<Eden::ModBrowser>(std::move(setup));
    }
    return *browser_;
}

bool EdenServices::browse_offered(std::uint64_t title_id) { return title_id != 0 && Eden::FilesystemAccess(); }
void EdenServices::browse_open(std::uint64_t title_id, const std::string& name, const pe::ui::BrowseQuery& query) {
    if (!browse_offered(title_id)) return;
    browse_title_ = title_id;
    // The installed versions and the one that launches, for the releases and the install.
    Eden::ModBrowser::Versions versions;
    const Eden::GameVersions::Title stored = Eden::GameVersions::Load(title_id);
    const Eden::GameVersions::Version* chosen = Eden::GameVersions::Chosen(stored, {});
    {
        const std::lock_guard lock(compat_lock_);
        if (const auto found = compat_.find(title_id); found != compat_.end()) {
            versions.builds = found->second.builds;
            versions.chosen = chosen ? chosen->update : found->second.newest;
        }
    }
    Browser().open(title_id, name, query, std::move(versions));
}
void EdenServices::browse_pick(std::uint64_t game) { if (browser_) browser_->pick(game); }
void EdenServices::browse_more() { if (browser_) browser_->more(); }
void EdenServices::browse_retry() { if (browser_) browser_->retry(); }
void EdenServices::browse_close() { if (browser_) browser_->close(); }
unsigned EdenServices::browse_revision() { return browser_ ? browser_->revision() : 0; }
pe::ui::BrowseList EdenServices::browse_list() { return browser_ ? browser_->list() : pe::ui::BrowseList{}; }
void EdenServices::browse_mod(std::uint64_t mod) { if (browser_) browser_->mod(mod); }
pe::ui::BrowsePage EdenServices::browse_page() { return browser_ ? browser_->page() : pe::ui::BrowsePage{}; }
std::string EdenServices::browse_thumbnail(std::uint64_t mod, bool* waits) { return browser_ ? browser_->thumbnail(mod, waits) : std::string{}; }
std::string EdenServices::browse_shot(int index) { return browser_ ? browser_->shot(index) : std::string{}; }
bool EdenServices::install_mod(std::uint64_t file) {
    return browser_ && browser_->install(file);
}
pe::ui::ModInstall EdenServices::mod_install() {
    if (!browser_) return {};
    // What has just been installed: listed at once, and off until the player turns it on.
    const pe::ui::ModInstall state = browser_->state();
    if (const auto installed = browser_->take_installed()) {
        ModsIndex(true);
        if (space_) {
            space_->Forget();
            if (compress_new_mods()) space_->PackLater(installed->title_id, installed->names, installed->names.empty() ? std::string{} : installed->names.front());
        }
        for (const std::string& name : installed->added) {
            (void)Eden::SaveModEnabled(installed->title_id, name, false); // (the player turns it on)
        }
    }
    return state;
}
bool EdenServices::install_mod_source(const std::string& url) { return browser_ && browser_->install_source(url); }
void EdenServices::choose_mod_file(int index) { if (browser_) browser_->choose(index); }
void EdenServices::pause_mod_install() { if (browser_) browser_->pause(); }
void EdenServices::reopen_mod_source() { if (browser_) browser_->reopen(); }
std::vector<pe::ui::PausedDownload> EdenServices::paused_downloads() { return Browser().paused(); }
bool EdenServices::delete_paused_download(const std::string& id) { return Browser().delete_paused(id); }
void EdenServices::confirm_mod_install(bool go) { if (browser_) browser_->confirm(go); }
void EdenServices::cancel_mod_install() { if (browser_) browser_->cancel(); }
bool EdenServices::remove_mod(std::uint64_t title_id, const std::string& name) {
    const bool removed = Eden::ModInstall::Remove(Eden::AssetsPath("mods"), title_id, name);
    ModsIndex(true);
    if (space_) {
        space_->Forget();
        space_->Sweep();
    }
    return removed;
}
void EdenServices::check_mod_updates(std::uint64_t title_id) {
    if (Eden::ModInstall::Installed(Eden::AssetsPath("mods"), title_id).empty()) return;
    // A game update since a release was installed: whether it fits, by its build IDs.
    std::vector<Eden::Compat::Build> builds;
    {
        const std::lock_guard lock(compat_lock_);
        if (const auto found = compat_.find(title_id); found != compat_.end()) builds = found->second.builds;
    }
    Eden::ModInstall::Refit(Eden::AssetsPath("mods"), title_id, builds);
    if (browse_offered(title_id)) Browser().check_updates(title_id);
}

bool EdenServices::set_cheat_enabled(std::uint64_t title_id, const std::string& name, const std::string& cheat,
                                     bool enabled) {
    bool saved = false;
    for (const Eden::Mods::Mod& mod : GameMods(title_id))
        if (mod.name == name)
            saved = Eden::SaveChosenCheats(
                title_id, Eden::Mods::ChooseCheat(mod, cheat, enabled, Eden::LoadChosenCheats(title_id)));
    if (!saved) Eden::Report("settings", "Could not write the game's cheats");
    return saved;
}

bool EdenServices::set_mod_enabled(std::uint64_t title_id, const std::string& name, bool enabled) {
    const bool saved = Eden::SaveModEnabled(title_id, name, enabled);
    if (!saved) Eden::Report("settings", "Could not write the game's mods");
    return saved;
}

bool EdenServices::mods_enabled(std::uint64_t title_id) { return Eden::LoadModsEnabled(title_id); }

bool EdenServices::set_mods_enabled(std::uint64_t title_id, bool enabled) {
    const bool saved = Eden::SaveModsEnabled(title_id, enabled);
    if (!saved) Eden::Report("settings", "Could not write the game's mods switch");
    return saved;
}

std::vector<pe::ui::LooseMod> EdenServices::loose_mods() {
    std::vector<pe::ui::LooseMod> result;
    for (const Eden::Mods::Mod& mod : Eden::Mods::Unassigned(*ModsIndex(), Eden::Mods::Assigned()))
        result.push_back({mod.name, KindText(mod.kinds)});
    return result;
}

bool EdenServices::give_mod(std::uint64_t title_id, const std::string& name, bool give) {
    if (!title_id || name.empty()) return false;
    std::map<std::string, Eden::ModGame> games = Eden::LoadModGames();
    if (give) games[name] = {title_id, true};
    else games.erase(name);
    if (!Eden::SaveModGames(games)) {
        Eden::Report("settings", "Could not write which game a mod is for");
        return false;
    }
    UseModGames(games);
    // Taken back: the Library's next read matches it again by its build IDs, when it names any.
    return true;
}

std::string EdenServices::mods_folder(std::uint64_t title_id) {
    return "mods/" + Eden::Mods::TitleName(title_id) + "/";
}

bool EdenServices::make_mods_folder(std::uint64_t title_id) {
    const std::string root = Eden::AssetsPath("mods");
    if (!Eden::Mods::TitleFolder(root, title_id).empty()) return true;
    (void)mkdir(root.c_str(), 0777);
    return mkdir(Eden::Mods::TitleFolderToCreate(root, title_id).c_str(), 0777) == 0;
}

pe::ui::Sources EdenServices::sources() {
    pe::ui::Sources sources;
    sources.setup_file = Eden::ConfigFile("remote/sources.json");
    if (!Eden::FilesystemAccess()) {
        sources.error = "Download sources need filesystem access";
        return sources;
    }
    const Eden::Remote::Status status = Eden::Remote::Current();
    sources.configured = status.configured;
    sources.error = status.error;
    sources.generation = status.generation;
    sources.ftp_port = status.ftp_port;
    for (const Eden::Remote::SourceStatus& source : status.sources)
        sources.list.push_back({source.name, source.address, source.refreshing, source.online, source.error,
                                static_cast<int>(source.games)});
    return sources;
}

void EdenServices::refresh_sources() {
    if (Eden::FilesystemAccess()) Eden::Remote::Refresh();
}

std::vector<Eden::Remote::Title> EdenServices::Titles() {
    if (!Eden::FilesystemAccess()) return {};
    const std::lock_guard lock(titles_lock_);
    RefreshTitles();
    return titles_;
}

void EdenServices::RefreshTitles() {
    const std::uint64_t generation = Eden::Remote::Current().generation;
    if (generation != titles_generation_) {
        titles_ = Eden::Remote::Titles();
        titles_generation_ = generation;
    }
}

std::string EdenServices::TitleKeyOf(const std::string& source, const std::string& id) {
    const std::lock_guard lock(titles_lock_);
    RefreshTitles();
    for (const Eden::Remote::Title& title : titles_)
        for (const Eden::Remote::Game& game : title.games)
            if (game.source == source && game.id == id) return title.key;
    return {};
}

bool EdenServices::download(const pe::ui::Game& game, int source, bool first) {
    // The title on its sources, in the order of Game::sources.
    for (const Eden::Remote::Title& title : Titles())
        if (title.key == game.key && source >= 0 && source < static_cast<int>(title.games.size()))
            return Eden::Remote::Enqueue(title.games[static_cast<std::size_t>(source)].source,
                                         title.games[static_cast<std::size_t>(source)].id, first);
    return false;
}

bool EdenServices::cancel_download(const std::string& key) {
    if (!Eden::FilesystemAccess()) return false;
    for (const Eden::Remote::Title& title : Titles())
        if (title.key == key)
            for (const Eden::Remote::Game& game : title.games)
                if (Eden::Remote::Cancel(game.source, game.id)) return true;
    return false;
}

std::vector<pe::ui::Download> EdenServices::downloads() {
    std::vector<pe::ui::Download> list;
    if (!Eden::FilesystemAccess()) return list;
    // Asked four times a second: nothing more is read while the queue is empty.
    const std::vector<Eden::Remote::Download> queue = Eden::Remote::Downloads();
    if (queue.empty()) return list;
    const std::map<std::string, std::string> names = SourceNames();
    for (const Eden::Remote::Download& entry : queue) {
        pe::ui::Download download;
        static_assert(static_cast<int>(pe::ui::DownloadState::verifying) == static_cast<int>(Eden::Remote::State::verifying) &&
                      static_cast<int>(pe::ui::DownloadState::failed) == static_cast<int>(Eden::Remote::State::failed));
        download.state = static_cast<pe::ui::DownloadState>(entry.state); // the same order
        download.done = entry.done;
        download.total = entry.total;
        download.rate = entry.rate;
        download.error = entry.error;
        download.source = names.contains(entry.source) ? names.at(entry.source) : entry.source;
        Eden::Remote::Game game;
        if (Eden::Remote::Find(entry.source, entry.id, &game)) {
            download.name = game.name.empty() ? CleanTitle(game.file) : game.name;
            download.file = game.file;
            download.cover = game.cover;
        } else {
            download.name = entry.id;
        }
        // Its title: the game as the Library lists it.
        download.key = TitleKeyOf(entry.source, entry.id);
        list.push_back(std::move(download));
    }
    return list;
}

bool EdenServices::delete_game(const pe::ui::Game& game, std::string* message) {
    if (!Eden::FilesystemAccess() || game.sources.empty() || game.remote || !Eden::ValidRomFilename(game.file))
        return false;
    const std::lock_guard lock(bridge_);
    const std::string rom = RomPath(game.file);
    // The game, what came with it from its sources, and every update and DLC of it in updates/
    // (also one put there by hand), found by the title IDs the files hold.
    std::vector<std::string> files{rom};
    for (const Eden::Remote::Title& title : Titles())
        if (title.key == game.key)
            for (const Eden::Remote::Game& entry : title.games)
                for (std::string& path : Eden::Remote::Files(entry.source, entry.id)) files.push_back(std::move(path));
    const std::uint64_t title_id = game.title_id ? game.title_id : eden_game_title_id(rom.c_str());
    (void)eden_game_addon_files(title_id, Eden::AssetsPath("updates").c_str(), Eden::AssetsPath("keys").c_str(),
                                [](void* user, const char* path) {
                                    static_cast<std::vector<std::string>*>(user)->emplace_back(path);
                                },
                                &files);
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());
    int deleted = 0;
    std::uint64_t bytes = 0;
    std::string kept;
    for (const std::string& path : files) {
        struct stat info {};
        if (stat(path.c_str(), &info) != 0) continue;
        if (std::remove(path.c_str()) == 0) {
            ++deleted;
            bytes += static_cast<std::uint64_t>(info.st_size);
        } else if (kept.empty()) {
            kept = path;
        }
    }
    // The Library reads its list again: the game is on its sources only now.
    Eden::Remote::Changed();
    if (!kept.empty()) {
        *message = fill(tr("Could not delete {0}."), {kept});
        return false;
    }
    *message = fill(deleted == 1 ? tr("Deleted 1 file ({0}). Save data and settings are kept.") :
                                   tr("Deleted {1} files ({0}). Save data and settings are kept."),
                    {SizeLabel(static_cast<double>(bytes)), std::to_string(deleted)});
    return true;
}

bool EdenServices::load_image(const std::string& path, pe::gfx::Image* image) {
    // Covers have full paths; the launcher's own art is named from its ui folder.
    // A profile's picture is a JPEG, as games take it.
    if (path.size() > 4 && path.compare(path.size() - 4, 4, ".jpg") == 0) return pe::gfx::load_jpeg(path, image);
    return pe::gfx::load_tga(!path.empty() && path[0] == '/' ? path : Eden::AppFile("ui/" + path), image);
}

// ---- background art (background_art.h) ----

namespace {
namespace Art = Eden::BackgroundArt;
namespace ArtIiDb = Eden::ArtIiDb;
namespace ArtKeep = Eden::ArtKeep;
namespace ArtServer = Eden::ArtServer;
using Eden::ArtFetch::Fetched;
using Eden::ArtFetch::Get;
using Eden::ArtFetch::GetArt;

// How SteamGridDB is asked, as the functions below take it (`key`): with the player's own key, else
// through the art server when this build has one (art_server.h), else "" (not at all).
constexpr bool kHasArtServer = sizeof(EDEN_ART_SERVER_URL) > 1 && sizeof(EDEN_ART_SERVER_SECRET) > 1;
std::string ArtAccess(const std::string& player_key) {
    return !player_key.empty() || !kHasArtServer ? player_key : std::string{ArtServer::kAccess};
}
bool ByServer(const std::string& key) { return key == ArtServer::kAccess; }

// A picture file's bytes kept as art of a kind: a background cut to 16:9, a card in its own shape
// (never cut into its logo); at most the output's size.
bool KeepArt(const std::string& encoded, const std::string& path, Art::Kind kind) {
    pe::gfx::Image picture;
    return ArtKeep::Decode(encoded, &picture) && ArtKeep::Keep(picture, path, kind);
}

bool ReadWholeFile(const std::string& path, std::string* data) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    data->clear();
    char buffer[65536];
    for (std::size_t got; (got = std::fread(buffer, 1, sizeof(buffer), file)) > 0 && data->size() <= Art::kMaxDownload;)
        data->append(buffer, got);
    std::fclose(file);
    return !data->empty() && data->size() <= Art::kMaxDownload;
}

// The player's own picture of a kind kept (when it is newer than the copy); false without one, or
// when it cannot be read.
bool KeepUserPicture(const std::string& covers, std::uint64_t title_id, Art::Kind kind, const std::string& kept) {
    const std::string picture = Art::UserPicture(covers, title_id, kind);
    if (picture.empty()) {
        (void)std::remove(kept.c_str()); // taken away: its copy goes too
        return false;
    }
    if (Art::Modified(kept) >= Art::Modified(picture)) return true;
    std::string encoded;
    if (ReadWholeFile(picture, &encoded) && KeepArt(encoded, kept, kind)) return true;
    Eden::Report("background art", (picture + " is not a PNG or JPEG picture this can read").c_str());
    return false;
}

// A picture blurred into a background (the card, so its logo cannot be read; or the cover).
bool KeepBlurred(const std::string& from, const std::string& path) {
    if (Art::Exists(path) && Art::Modified(path) >= Art::Modified(from)) return true;
    pe::gfx::Image picture;
    return pe::gfx::load_tga(from, &picture) && pe::gfx::save_tga(path, pe::gfx::blurred_backdrop(picture));
}

// The game for `name` on SteamGridDB (its name search): state.game when there is one clear game,
// else its choices for the player. Never a guess (Art::MatchGame).
Fetched MatchArtGame(const std::string& key, std::uint64_t title_id, const std::string& name, Art::ArtState& state,
                     std::time_t now, const std::atomic<bool>& stop) {
    const std::string term = Art::SearchName(name);
    char escaped[768];
    const bool server = ByServer(key);
    if (term.empty() || remote_http_escape((server ? ArtServer::Name(term) : term).c_str(), escaped, sizeof(escaped)) != 0)
        return Fetched::missing;
    std::string answer;
    const Fetched got = GetArt(key, server ? ArtServer::SearchUrl(EDEN_ART_SERVER_URL, title_id, escaped)
                                            : std::string{Art::kSteamGridDbApi} + "/search/autocomplete/" + escaped,
                               stop, &answer);
    if (got != Fetched::ok) return got;
    // The game's own release year would tell games of one name apart, but no game file holds it (a
    // NACP has no date, an update's display version is not one): unknown, so the verified one or
    // the player decides.
    constexpr int kYearUnknown = 0;
    const Art::GameMatch match = Art::MatchGame(Art::SteamGridDbGames(answer), name, kYearUnknown, Art::ConsoleYear(title_id));
    state.matched_at = now;
    state.match_rule = Art::kMatchRule;
    state.match_why = match.why;
    state.choices = match.choices;
    if (match.id != 0) {
        state.game = match.id;
        state.game_name = match.name;
        state.game_chosen = false;
        state.choices.clear();
        std::fprintf(stderr, "[Tengu] background art: %016llX \"%s\": SteamGridDB game %llu \"%s\" (%s)\n",
                     static_cast<unsigned long long>(title_id), name.c_str(), static_cast<unsigned long long>(match.id),
                     match.name.c_str(), match.why.c_str());
        return Fetched::ok;
    }
    if (const std::string spaced = Art::SpacedName(name); !spaced.empty() && !stop) { // (as one word no game has it: by its words)
        const Fetched again = MatchArtGame(key, title_id, spaced, state, now, stop);
        if (again == Fetched::missing) Art::OfferToo(match.choices, &state.choices);
        return again;
    }
    std::string offered;
    for (const Art::FoundGame& game : match.choices)
        offered += (offered.empty() ? "" : ", ") + std::to_string(game.id) + " \"" + game.name + "\"" +
                   (game.year ? " " + std::to_string(game.year) : "") + (game.verified ? " verified" : "");
    std::fprintf(stderr, "[Tengu] background art: %016llX \"%s\": no clear SteamGridDB game (%s); nothing downloaded%s%s\n",
                 static_cast<unsigned long long>(title_id), name.c_str(), match.why.c_str(),
                 offered.empty() ? "" : "; for the player to choose: ", offered.c_str());
    return Fetched::missing;
}

// SteamGridDB's pictures of a kind for `game`, scored (Art::SteamGridDbCandidates). The art server is asked with the
// game's `name` too.
Fetched ListArt(const std::string& key, std::uint64_t title_id, const std::string& name, std::uint64_t game, Art::Kind kind,
                const std::atomic<bool>& stop, std::vector<Art::Candidate>* candidates) {
    std::string answer, list;
    if (ByServer(key)) {
        char escaped[768];
        if (remote_http_escape(ArtServer::Name(Art::SearchName(name)).c_str(), escaped, sizeof(escaped)) != 0 || !escaped[0])
            return Fetched::missing;
        list = ArtServer::ListUrl(EDEN_ART_SERVER_URL, kind, title_id, game, escaped);
    } else {
        list = Art::SteamGridDbListUrl(kind, game);
    }
    const Fetched listed = GetArt(key, list, stop, &answer);
    // Either way only links to SteamGridDB's CDN are taken.
    if (listed == Fetched::ok) *candidates = Art::SteamGridDbCandidates(answer, kind);
    return listed;
}

struct ArtAsk {
    int from = 0;       // where in the list to begin
    bool other = false; // one other than the pick shown (Try another)
    std::string wanted{}; // the player's answer: this address, and no other
    ArtIiDb::Game* iidb = nullptr; // a background: its banners and heroes are in the list too
    Fetched listed = Fetched::ok;  // not ok: SteamGridDB is not asked. missing: it has none; else it did not answer before
};

// The pictures of a kind for state.game, put in order by their small copies (art_order.h) and tried one after another
// (round to the start, at most ArtServer::kTries downloads); the first that passes our own look (Art::CheckPicture) is kept
// as its site's and becomes state's pick. Each candidate's score and each picture's verdict go to the log. Through the
// art server a link of SteamGridDB's that does not load is reported, and the others it gives are tried.
Fetched FetchArtKind(const std::string& key, std::uint64_t title_id, const std::string& name, Art::ArtState& state, Art::Kind kind,
                     const ArtAsk& ask, std::time_t now, const std::atomic<bool>& stop, const std::string& icon) {
    const char* kind_name = Art::kKindNames[kind];
    const std::string& wanted = ask.wanted;
    const bool server = ByServer(key), other = ask.other;
    int from = ask.from;
    std::vector<Art::Candidate> candidates;
    const Fetched listed = ask.listed == Fetched::ok ? ListArt(key, title_id, Art::FoundBy(name, state.game_name), state.game, kind, stop, &candidates) : ask.listed;
    // What it means when nothing is found: nothing about SteamGridDB, unless it answered.
    const Fetched none = listed == Fetched::ok ? Fetched::missing : listed;
    std::ptrdiff_t banners = 0;
    if (ask.iidb) {
        std::vector<Art::Candidate> theirs = ask.iidb->Backgrounds();
        banners = std::count_if(theirs.begin(), theirs.end(), [](const Art::Candidate& c) { return Eden::IiDb::IsBanner(c.url); });
        // SteamGridDB may answer the next time: without it only a banner is worth keeping.
        if (none != Fetched::missing && banners == 0) theirs.clear();
        // Banners first and heroes last: the order they are tried in when the small copies do not tell.
        candidates.insert(candidates.begin(), theirs.begin(), theirs.begin() + banners);
        candidates.insert(candidates.end(), theirs.begin() + banners, theirs.end());
    }
    if (stop) return Fetched::offline;
    Eden::ArtOrder::Asked tied; // as good as each other: the player is asked
    const bool ranked = wanted.empty() && (kind == Art::kBackground ? Eden::ArtOrder::Backgrounds(candidates, icon, server, stop, other, &tied)
                                           : kind == Art::kCard && Eden::ArtOrder::Cards(candidates, icon, server, stop, &tied));
    if (ranked && ask.iidb) ask.iidb->Ordered(candidates);
    if (!ranked && banners > static_cast<std::ptrdiff_t>(Eden::IiDb::kLooks)) {
        candidates.erase(candidates.begin() + Eden::IiDb::kLooks, candidates.begin() + banners);
        banners = Eden::IiDb::kLooks;
    }
    int count = static_cast<int>(candidates.size());
    std::string scores = ranked ? " (by the game's icon)" : "";
    for (int i = 0; i < count && i < 8; ++i) {
        const Art::Candidate& c = candidates[static_cast<std::size_t>(i)];
        scores += " [" + std::to_string(i) + "] " + std::to_string(c.score) + " (votes " + std::to_string(c.votes) +
                  ", " + (c.style.empty() ? "no style" : c.style) + ", " + std::to_string(c.width) + "x" +
                  std::to_string(c.height) + ", " + (c.language.empty() ? "no language" : c.language) + ")";
    }
    std::fprintf(stderr, "[Tengu] background art: %016llX %s: %d candidates:%s\n",
                 static_cast<unsigned long long>(title_id), kind_name, count, scores.c_str());
    int current = state.kinds[kind].pick;
    if (ranked || kind == Art::kBackground) { // the pick's place in this order, not in the one it was saved with
        const auto found = std::find_if(candidates.begin(), candidates.end(), [&](const Art::Candidate& c) { return c.url == state.kinds[kind].url; });
        current = found != candidates.end() ? static_cast<int>(found - candidates.begin()) : -1;
        from = other ? current + 1 : state.kinds[kind].pinned ? std::max(0, current) : 0;
    }
    if (!wanted.empty()) { // the player's answer
        const auto found = std::find_if(candidates.begin(), candidates.end(), [&](const Art::Candidate& c) { return c.url == wanted; });
        if (found == candidates.end()) return none;
        from = static_cast<int>(found - candidates.begin());
    }
    if (count == 0 || (other && count < 2)) return none;
    const std::string shown = other && current >= 0 && current < count ? candidates[static_cast<std::size_t>(current)].url
                                                                       : std::string{};
    int index = 0;
    std::string path;
    std::set<std::string> unfit; // these are not offered to the player
    const auto keep = [&](const Art::Candidate& candidate, int at, const pe::gfx::Image& picture) {
        const bool plain = !ranked && Eden::IiDb::IsBanner(candidate.url) &&
                           !Eden::IiDb::LooksReal(picture.rgba.data(), picture.width, picture.height);
        const std::string why = plain ? "hardly anything to see on it" : Art::CheckPicture(picture.rgba.data(), picture.width, picture.height, kind);
        if (!why.empty()) {
            std::fprintf(stderr, "[Tengu] background art: %016llX %s [%d] not used: %s\n",
                         static_cast<unsigned long long>(title_id), kind_name, at, why.c_str());
            return ArtServer::Tried::unfit;
        }
        path = Art::DownloadPath(Eden::CoversDir(), title_id, kind, Eden::IiDb::IsLink(candidate.url) ? Art::kIiDb : Art::kSteamGridDb);
        return ArtKeep::Keep(picture, path, kind) ? ArtServer::Tried::used : ArtServer::Tried::unfit;
    };
    const auto load = [&](const Art::Candidate& candidate, int at) {
        std::string encoded;
        int status = 0;
        pe::gfx::Image picture;
        if (Eden::IiDb::IsLink(candidate.url)) {
            if (!ask.iidb || !ask.iidb->Load(candidate.url, &picture))
                return stop ? ArtServer::Tried::trouble : ask.iidb && ask.iidb->Silent() ? ArtServer::Tried::silent : ArtServer::Tried::unfit;
            const ArtServer::Tried got = keep(candidate, at, picture);
            if (got == ArtServer::Tried::used) ask.iidb->Shown(candidate.url, picture);
            return got;
        }
        // No key and no signature goes to the CDN. For the art server's links no redirect is followed.
        const Fetched got = Get(candidate.url, {}, stop, &encoded, server, &status);
        // Without the picture (408, 429: the CDN is busy, which says nothing about the link).
        const bool answered = status >= 300 && status < 500 && status != 408 && status != 429;
        if (got != Fetched::ok) {
            if (!server) return got == Fetched::offline ? ArtServer::Tried::trouble : ArtServer::Tried::unfit;
            if (stop) return ArtServer::Tried::trouble;
            return answered ? ArtServer::Tried::broken : status == 0 ? ArtServer::Tried::silent : ArtServer::Tried::trouble;
        }
        if (!ArtKeep::Decode(encoded, &picture)) {
            std::fprintf(stderr, "[Tengu] background art: %016llX %s [%d] not used: not a picture this can read\n",
                         static_cast<unsigned long long>(title_id), kind_name, at);
            return server ? ArtServer::Tried::broken : ArtServer::Tried::unfit;
        }
        return keep(candidate, at, picture);
    };
    const auto attempt = [&](const Art::Candidate& candidate, int at) {
        const ArtServer::Tried got = load(candidate, at);
        if (got != ArtServer::Tried::used) unfit.insert(candidate.url);
        return got;
    };
    const auto report = [&](const Art::Candidate& candidate, int failed) {
        ArtServer::Reply reply = server ? Eden::ArtFetch::ReportLink(kind, state.game, candidate.url, failed, stop) : ArtServer::Reply{};
        if (reply.others && kind == Art::kBackground) *reply.others = Eden::IiDb::Others(candidates, std::move(*reply.others));
        return reply;
    };
    // (Banners tried without a small copy's word on them take no hero's turn.)
    const ArtServer::Outcome outcome = ArtServer::PickPicture(candidates, index, from, shown, attempt, report,
                                                              ArtServer::kTries + (ranked ? 0 : static_cast<int>(banners)));
    if (outcome == ArtServer::Outcome::later) {
        const long long at = std::time(nullptr);
        return server && Eden::ArtFetch::WaitUntil(at) > at ? Fetched::later : Fetched::offline;
    }
    if (outcome == ArtServer::Outcome::none) return none;
    count = static_cast<int>(candidates.size());
    const Art::Candidate& candidate = candidates[static_cast<std::size_t>(index)];
    Art::ArtPick& pick = state.kinds[kind];
    pick.pick = index;
    pick.picks = count;
    pick.url = candidate.url;
    pick.author = candidate.author;
    pick.at = now;
    pick.order = Art::kOrder;
    pick.made = Art::kMade;
    Art::ForgetAsked(Eden::CoversDir(), title_id, kind, pick);
    std::erase_if(tied, [&](const auto& t) { return unfit.contains(t.first); });
    // The one shown stands first; when it is none of them (they did not load), there is nothing to ask.
    const auto first = std::find_if(tied.begin(), tied.end(), [&](const auto& t) { return t.first == candidate.url; });
    if (wanted.empty() && !other && !pick.pinned && first != tied.end()) {
        std::rotate(tied.begin(), first, first + 1);
        ArtKeep::Ask(title_id, kind, pick, tied);
    }
    // Too close to call: the best other candidate scores within kCloseScore of this one.
    const int rival = candidates[index == 0 ? (count > 1 ? 1 : 0) : 0].score;
    pick.unsure = !ranked && !other && !pick.pinned && count > 1 && banners == 0 && std::abs(candidate.score - rival) < Art::kCloseScore;
    std::fprintf(stderr, "[Tengu] background art: %016llX %s [%d] score %d saved %s%s\n",
                 static_cast<unsigned long long>(title_id), kind_name, index, candidate.score, path.c_str(),
                 pick.unsure ? (std::string{"; too close to call (next "} + std::to_string(rival) + ", closer than " +
                                std::to_string(Art::kCloseScore) + "): the player is asked").c_str()
                             : "");
    if (kind == Art::kBackground) // one of the two sites' is kept
        (void)std::remove(Art::ArtPath(Eden::CoversDir(), title_id, Eden::IiDb::IsLink(pick.url) ? Art::kSteamGridDb : Art::kIiDb).c_str());
    return Fetched::ok;
}
} // namespace

std::string EdenServices::ReadyBackground(std::uint64_t title_id, const std::string& cover) {
    LookAtKept(title_id);
    if (const auto art = art_ready_.find(title_id); title_id != 0 && art != art_ready_.end()) return art->second;
    if (const auto blur = art_blur_.find(cover); !cover.empty() && blur != art_blur_.end()) return blur->second;
    return {};
}

std::string EdenServices::background(std::uint64_t title_id, const std::string& cover) {
    const std::lock_guard lock(art_lock_);
    return ReadyBackground(title_id, cover);
}

std::optional<std::string> EdenServices::ask_art_key(const std::string& initial, const std::atomic<bool>& stop) {
    Eden::TextRequest request;
    request.title = u"SteamGridDB API key";
    request.initial = Common::UTF8ToUTF16(initial);
    request.max_length = 64;
    const auto answer = Eden::AskSystemKeyboard(request, stop);
    if (answer.outcome == Eden::TextOutcome::unavailable)
        throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != Eden::TextOutcome::accepted) return std::nullopt;
    std::string key = Common::UTF16ToUTF8(answer.text);
    // Pasted keys come with spaces around them.
    key.erase(std::remove_if(key.begin(), key.end(), [](unsigned char c) { return std::isspace(c) != 0; }), key.end());
    return key;
}

void EdenServices::StartArt() {
    {
        const std::lock_guard lock(art_lock_);
        if (art_stop_) return;
        if (art_running_) {
            art_again_ = true;
            return;
        }
        art_running_ = true;
    }
    // 2 MiB of stack (the console's default is small); detached, as the tiles' thread.
    pthread_attr_t attributes;
    pthread_t thread{};
    bool made = pthread_attr_init(&attributes) == 0;
    if (made) {
        made = pthread_attr_setstacksize(&attributes, 2u << 20) == 0 &&
               pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED) == 0 &&
               pthread_create(&thread, &attributes, [](void* self) -> void* {
                   static_cast<EdenServices*>(self)->ArtRun();
                   return nullptr;
               }, this) == 0;
        pthread_attr_destroy(&attributes);
    }
    if (!made) {
        Eden::Report("background art", "The thread could not start");
        const std::lock_guard lock(art_lock_);
        art_running_ = false;
        art_done_.notify_all();
    }
}

// The best of what is here for a game: the player's picture, an upload, a download, the blurred
// card; and the cover's blurred copy behind all of them. What Home shows follows at once.
void EdenServices::SettleArt(const ArtGame& game, std::time_t now) {
    const std::lock_guard settling(art_settle_lock_); // the files it writes: one writer at a time
    const std::string covers = Eden::CoversDir();
    const auto show = [&](std::map<std::uint64_t, std::string>& shown, const std::string& path) {
        if (!path.empty()) Art::Touch(path, now);
        const std::lock_guard lock(art_lock_);
        if (path.empty()) shown.erase(game.title_id);
        else shown[game.title_id] = path;
    };
    std::string card;
    if (KeepUserPicture(covers, game.title_id, Art::kCard, Art::UserCardPath(covers, game.title_id)))
        card = Art::UserCardPath(covers, game.title_id);
    else card = Art::KeptCard(covers, game.title_id);
    show(art_cards_, card);
    if (game.square) {
        const std::string square = Art::KeptSquare(covers, game.title_id);
        const std::lock_guard lock(art_lock_);
        if (square.empty()) art_squares_.erase(game.title_id);
        else art_squares_[game.title_id] = square;
    }
    std::string background;
    if (KeepUserPicture(covers, game.title_id, Art::kBackground, Art::UserArtPath(covers, game.title_id)))
        background = Art::UserArtPath(covers, game.title_id);
    else background = Art::KeptArt(covers, game.title_id);
    if (background.empty() && !card.empty() && KeepBlurred(card, Art::CardBlurPath(covers, game.title_id)))
        background = Art::CardBlurPath(covers, game.title_id);
    show(art_ready_, background);
    if (!game.cover.empty()) {
        const std::string blur = Art::FallbackPath(covers, game.cover);
        if (KeepBlurred(game.cover, blur)) {
            Art::Touch(blur, now);
            const std::lock_guard lock(art_lock_);
            art_blur_[game.cover] = blur;
        }
    }
}

std::shared_ptr<const Art::ArtState> EdenServices::ArtStateOf(std::uint64_t title_id) {
    {
        const std::lock_guard lock(art_lock_);
        if (const auto found = art_states_.find(title_id); found != art_states_.end()) return found->second;
    }
    auto state = std::make_shared<const Art::ArtState>(Art::LoadState(Eden::CoversDir(), title_id));
    const std::lock_guard lock(art_lock_);
    return art_states_.emplace(title_id, std::move(state)).first->second;
}

void EdenServices::KeepArtState(std::uint64_t title_id, const Art::ArtState& state) {
    if (!Art::SaveState(Eden::CoversDir(), title_id, state))
        Eden::Report("background art", "The art's choices could not be saved");
    const std::lock_guard lock(art_lock_);
    art_states_[title_id] = std::make_shared<const Art::ArtState>(state);
}

// What is still wanted for a game (no picture of the player's, no upload, no download, and the
// source not asked lately), fetched: a square from iiDB, else from SteamGridDB, a background from the two together, and
// a card made of iiDB's only when SteamGridDB has none. Returns how SteamGridDB went; the state is saved.
int EdenServices::FetchArt(const ArtGame& game, const std::string& key, std::time_t now, bool again) {
    const std::string covers = Eden::CoversDir();
    const std::uint64_t id = game.title_id;
    Art::ArtState state = *ArtStateOf(id);
    Art::ArtPick& behind = state.kinds[Art::kBackground];
    Art::ArtPick& front = state.kinds[Art::kCard];
    const std::string card_miss = Art::MissPath(covers, id, Art::kCard), kept_card = Art::KeptCard(covers, id);
    const std::string grid_card = Art::CardPath(covers, id, Art::kSteamGridDb);
    const bool no_card = Art::UserPicture(covers, id, Art::kCard).empty() && kept_card.empty();
    // (A made card stands in for SteamGridDB's, unless the player kept it.)
    const bool made = kept_card == Art::CardPath(covers, id, Art::kIiDb) && !front.pinned && Art::UserPicture(covers, id, Art::kCard).empty();
    const std::string made_url = front.url;
    // What is here stays, however it was chosen, unless an update asks for it once more (background_art.h, kMade).
    std::array<bool, Art::kKinds> renew{};
    for (const Art::Kind kind : {Art::kCard, Art::kBackground, Art::kSquare})
        renew[kind] = Art::FetchAgain(covers, id, kind, state.kinds[kind]);
    const bool need_background = Art::UserPicture(covers, id, Art::kBackground).empty() &&
                                 (Art::KeptArt(covers, id).empty() || renew[Art::kBackground]);
    // The game the player chose is one of SteamGridDB's: iiDB might mean another.
    ArtIiDb::Game iidb(id, game.name, now, again, art_stop_);
    const bool ask_iidb = kHasArtServer && !state.game_chosen;
    // One of iiDB's kept earlier and lost is loaded again, without a list.
    const bool back = ask_iidb && need_background && Eden::IiDb::IsLink(behind.url) &&
                      ArtIiDb::TakeBackground(id, behind.url, art_stop_) == Fetched::ok;
    const bool boxart = ask_iidb && game.square && Art::KeptSquare(covers, id).empty() && iidb.Square(state.kinds[Art::kSquare]);
    if (boxart) KeepArtState(id, state);
    const bool both = ask_iidb && (!behind.pinned || Eden::IiDb::IsLink(behind.url));
    const bool hero_wanted = need_background && !back && (both || again || renew[Art::kBackground] || !Art::RecentMiss(Art::MissPath(covers, id, Art::kBackground), Art::kSteamGridDb, now));
    const bool grid_wanted = renew[Art::kCard] || ((no_card || made) && (again || !Art::RecentMiss(card_miss, Art::kSteamGridDb, now)));
    const bool square_wanted = renew[Art::kSquare] || Eden::TileArt::AskForSquare(covers, id, game.square, again, now);
    Fetched result = Fetched::ok;
    if (hero_wanted || grid_wanted || square_wanted)
        result = static_cast<Fetched>(FetchKinds(game, key, state, now, again, {grid_wanted, hero_wanted, square_wanted}, both ? &iidb : nullptr));
    if (art_stop_) return static_cast<int>(result);
    // Fetched, or no longer there (the old one stays): not asked for again. Without an answer it is, at the next start.
    if ((renew[Art::kCard] || renew[Art::kBackground] || renew[Art::kSquare]) && (result == Fetched::ok || result == Fetched::missing)) {
        for (const Art::Kind kind : {Art::kCard, Art::kBackground, Art::kSquare})
            if (renew[kind]) state.kinds[kind].made = Art::kMade;
        KeepArtState(id, state);
    }
    const bool searched = state.matched_at != 0 && now - state.matched_at < std::time_t{Art::kMissRetryDays} * 86400;
    if (made && Art::Exists(grid_card)) {
        ArtIiDb::AskAboutMade(id, front, made_url);
        KeepArtState(id, state);
    } else if (ask_iidb && no_card && !Art::Exists(grid_card) &&
               (state.game == 0 ? searched : Art::RecentMiss(card_miss, Art::kSteamGridDb, now)) && iidb.Card(front, behind.url)) {
        KeepArtState(id, state);
    }
    return static_cast<int>(result);
}

// SteamGridDB's part of it: its game first (only a clear one), then each kind `wanted` (by Kind). A background is chosen
// from `iidb`'s too, and from those alone when SteamGridDB has none.
int EdenServices::FetchKinds(const ArtGame& game, const std::string& key, Art::ArtState& state, std::time_t now, bool again,
                             const std::array<bool, Art::kKinds>& wanted_kinds, Eden::ArtIiDb::Game* iidb) {
    const std::string covers = Eden::CoversDir();
    const std::uint64_t id = game.title_id;
    Fetched matched = Fetched::ok;
    if (state.game == 0) {
        // Searched lately and no clear game: the player may choose one (Game settings > Art).
        // (Not when the games kept to choose from hold a clear one by now: asked by an older version of the app.)
        const bool clear = Art::MatchGame(state.choices, game.name, 0, Art::ConsoleYear(id)).id != 0;
        const bool searched = !again && !clear && state.match_rule >= Art::kMatchRule && state.matched_at != 0 && now - state.matched_at < std::time_t{Art::kMissRetryDays} * 86400;
        matched = searched ? Fetched::missing : MatchArtGame(key, id, game.name, state, now, art_stop_);
        if (!searched && (matched == Fetched::ok || matched == Fetched::missing)) KeepArtState(id, state);
        if (state.game == 0 && (!iidb || !wanted_kinds[Art::kBackground])) return static_cast<int>(matched);
    }
    if (state.game == 0) { // iiDB alone
        if (FetchArtKind(key, id, game.name, state, Art::kBackground, {.iidb = iidb, .listed = matched}, now, art_stop_, game.cover) == Fetched::ok)
            KeepArtState(id, state);
        return static_cast<int>(matched);
    }
    Fetched result = Fetched::ok;
    for (const Art::Kind which : {Art::kBackground, Art::kCard, Art::kSquare}) {
        if (!wanted_kinds[which] || (result != Fetched::ok && result != Fetched::missing)) continue;
        const std::string miss = Art::MissPath(covers, id, which);
        ArtAsk ask{.from = state.kinds[which].pick};
        if (which == Art::kBackground) {
            ask.iidb = iidb;
            if (!again && Art::RecentMiss(miss, Art::kSteamGridDb, now)) ask.listed = Fetched::missing;
        }
        const Fetched got = FetchArtKind(key, id, game.name, state, which, ask, now, art_stop_, game.cover);
        if (got != Fetched::ok && got != Fetched::missing) result = got;
        else if (got == Fetched::missing && ask.listed == Fetched::ok) {
            (void)Art::WriteMiss(miss, Art::kSteamGridDb, now);
            std::fprintf(stderr, "[Tengu] background art: %016llX: no %s from steamgriddb; asked again in %d days (%s)\n",
                         static_cast<unsigned long long>(id), Art::kKindNames[which], Art::kMissRetryDays, miss.c_str());
            if (result == Fetched::ok) result = got;
        }
    }
    KeepArtState(id, state);
    return static_cast<int>(result);
}

// A request from Game settings > Art, on the art thread. Returns what to say, and whether it is a
// warning.
std::pair<std::string, bool> EdenServices::ServeArt(const ArtRequest& request, const ArtGame& game,
                                                    const std::string& key, std::time_t now) {
    const std::string covers = Eden::CoversDir();
    const std::uint64_t id = game.title_id;
    Art::ArtState state = *ArtStateOf(id);
    const auto forget_downloads = [&] {
        for (const Art::Kind kind : {Art::kBackground, Art::kCard, Art::kSquare})
            for (const std::string& file : {Art::MissPath(covers, id, kind), Art::DownloadPath(covers, id, kind, Art::kSteamGridDb),
                                            Art::DownloadPath(covers, id, kind, Art::kIiDb)})
                (void)std::remove(file.c_str());
        (void)std::remove(Art::CardBlurPath(covers, id).c_str());
    };
    // No answer, or a wait the art server told: the player asked, so is answered.
    const auto unanswered = [](Fetched got) { return got != Fetched::ok && got != Fetched::missing; };
    const auto offline_text = [] { return std::pair<std::string, bool>{tr("SteamGridDB did not answer. Try again later."), true}; };
    switch (request.what) {
    case ArtRequest::What::game: {
        const auto chosen = std::find_if(state.choices.begin(), state.choices.end(),
                                         [&](const Art::FoundGame& g) { return g.id == request.game; });
        if (chosen == state.choices.end()) return {tr("That game is no longer offered."), true};
        std::fprintf(stderr, "[Tengu] background art: %016llX: the player chose SteamGridDB game %llu \"%s\"\n",
                     static_cast<unsigned long long>(id), static_cast<unsigned long long>(chosen->id), chosen->name.c_str());
        state.game = chosen->id;
        state.game_name = chosen->name;
        state.game_chosen = true;
        state.choices.clear();
        state.kinds[Art::kBackground] = {};
        state.kinds[Art::kCard] = {};
        state.kinds[Art::kSquare] = {};
        KeepArtState(id, state);
        forget_downloads();
        const auto got = static_cast<Fetched>(FetchArt(game, key, now, true));
        if (unanswered(got)) return offline_text();
        return {fill(tr("Art from {0} on SteamGridDB."), {state.game_name}), false};
    }
    case ArtRequest::What::another: {
        const Art::Kind kind = request.kind == 0 ? Art::kBackground : Art::kCard;
        ArtIiDb::Game iidb(id, game.name, now, true, art_stop_);
        const bool both = kind == Art::kBackground && kHasArtServer && !state.game_chosen;
        const auto unmatched = [&] { return std::pair<std::string, bool>{tr("It isn't matched with a game on SteamGridDB yet."), true}; };
        if (state.game == 0 && !both) return unmatched();
        const bool shown = Art::Exists(Art::DownloadPath(covers, id, kind, Art::kSteamGridDb)) ||
                           (kind == Art::kBackground && Art::Exists(Art::ArtPath(covers, id, Art::kIiDb)));
        const Fetched got = FetchArtKind(key, id, game.name, state, kind,
                                         {.from = shown ? state.kinds[kind].pick + 1 : 0, .other = shown, .iidb = both ? &iidb : nullptr,
                                          .listed = state.game == 0 ? Fetched::missing : Fetched::ok},
                                         now, art_stop_, game.cover);
        if (unanswered(got)) return offline_text();
        if (got != Fetched::ok && state.game == 0) return unmatched();
        if (got != Fetched::ok)
            return {kind == Art::kBackground ? tr("SteamGridDB has no other background that fits.")
                                             : tr("SteamGridDB has no other card that fits."),
                    true};
        state.kinds[kind].pinned = true;
        state.kinds[kind].unsure = false;
        (void)std::remove(Art::UploadPath(covers, id, kind).c_str()); // back to SteamGridDB's
        if (kind == Art::kCard) {
            (void)std::remove(Art::CardPath(covers, id, Art::kIiDb).c_str());
            (void)std::remove(Art::CardBlurPath(covers, id).c_str());
        }
        (void)std::remove(Art::MissPath(covers, id, kind).c_str());
        KeepArtState(id, state);
        std::fprintf(stderr, "[Tengu] background art: %016llX %s: the player took another: [%d] of %d, pinned\n",
                     static_cast<unsigned long long>(id), Art::kKindNames[kind], state.kinds[kind].pick, state.kinds[kind].picks);
        const std::string place = fill(tr("{0} of {1}"), {std::to_string(state.kinds[kind].pick + 1),
                                                          std::to_string(state.kinds[kind].picks)});
        return {fill(kind == Art::kBackground ? tr("Another background is shown ({0}). It stays.")
                                              : tr("Another card is shown ({0}). It stays."),
                     {place}),
                false};
    }
    case ArtRequest::What::picture: {
        const Art::Kind kind = request.kind == 0 ? Art::kBackground : Art::kCard;
        Art::ArtPick& pick = state.kinds[kind];
        const auto done = [&](std::string said, bool warning) -> std::pair<std::string, bool> {
            Art::ForgetAsked(covers, id, kind, pick);
            // Of a card of SteamGridDB's and a made one, the one not chosen goes.
            const Art::Source other = Eden::IiDb::IsLink(pick.url) ? Art::kSteamGridDb : Art::kIiDb;
            (void)std::remove(Art::DownloadPath(covers, id, kind, other).c_str());
            pick.pinned = true;
            pick.unsure = false;
            KeepArtState(id, state);
            return {std::move(said), warning};
        };
        if (request.game == 0 || request.game >= pick.tied.size()) return done(tr("Kept. The app won't replace it."), false);
        const std::string url = pick.tied[static_cast<std::size_t>(request.game)];
        if (Eden::IiDb::IsLink(url)) { // a banner, or the card made of one (it is here)
            const Fetched got = kind == Art::kBackground ? ArtIiDb::TakeBackground(id, url, art_stop_)
                                : Art::Exists(Art::CardPath(covers, id, Art::kIiDb)) ? Fetched::ok : Fetched::missing;
            if (unanswered(got)) return {tr("No internet connection. Try again later."), true};
            if (got == Fetched::ok) pick.url = url, pick.author.clear();
            if (got == Fetched::ok && kind == Art::kCard) (void)std::remove(Art::CardBlurPath(covers, id).c_str());
            return done(tr("Kept. The app won't replace it."), false);
        }
        const Fetched got = FetchArtKind(key, id, game.name, state, kind, {.wanted = url}, now, art_stop_, game.cover);
        if (unanswered(got)) return offline_text(); // (asked again another time)
        if (got == Fetched::ok && kind == Art::kCard) (void)std::remove(Art::CardBlurPath(covers, id).c_str());
        std::fprintf(stderr, "[Tengu] background art: %016llX %s: the player chose %s\n", static_cast<unsigned long long>(id),
                     Art::kKindNames[kind], pick.url.c_str());
        return done(tr("Kept. The app won't replace it."), false);
    }
    case ArtRequest::What::keep: {
        const Art::Kind kind = request.kind == 0 ? Art::kBackground : Art::kCard;
        state.kinds[kind].pinned = true;
        state.kinds[kind].unsure = false;
        KeepArtState(id, state);
        std::fprintf(stderr, "[Tengu] background art: %016llX %s: the player kept [%d]\n",
                     static_cast<unsigned long long>(id), Art::kKindNames[kind], state.kinds[kind].pick);
        return {tr("Kept. The app won't replace it."), false};
    }
    case ArtRequest::What::reset: {
        std::fprintf(stderr, "[Tengu] background art: %016llX: back to automatic\n", static_cast<unsigned long long>(id));
        (void)std::remove(Art::UploadPath(covers, id, Art::kBackground).c_str());
        (void)std::remove(Art::UploadPath(covers, id, Art::kCard).c_str());
        forget_downloads();
        KeepArtState(id, {});
        if (!key.empty() && unanswered(static_cast<Fetched>(FetchArt(game, key, now, true)))) return offline_text();
        return {tr("Automatic again."), false};
    }
    }
    return {};
}

bool EdenServices::QueueArt(const ArtRequest& request) {
    {
        const std::lock_guard lock(art_lock_);
        if (art_busy_.contains(request.title_id)) return false;
        art_busy_.insert(request.title_id);
        art_requests_.push_back(request);
    }
    StartArt();
    return true;
}

bool EdenServices::art_choose_game(std::uint64_t title_id, std::uint64_t game) {
    return QueueArt({ArtRequest::What::game, title_id, 0, game});
}
bool EdenServices::art_try_another(std::uint64_t title_id, int kind) {
    return QueueArt({ArtRequest::What::another, title_id, kind, 0});
}
bool EdenServices::art_keep(std::uint64_t title_id, int kind) {
    return QueueArt({ArtRequest::What::keep, title_id, kind, 0});
}
pe::ui::ArtQuestion EdenServices::art_question(std::uint64_t title_id) {
    std::shared_ptr<const Art::ArtState> state;
    {
        const std::lock_guard lock(art_lock_);
        const auto found = art_states_.find(title_id);
        if (title_id == 0 || found == art_states_.end() || art_busy_.contains(title_id)) return {};
        state = found->second;
    }
    const std::string covers = Eden::CoversDir();
    for (const Art::Kind kind : {Art::kBackground, Art::kCard}) {
        const Art::ArtPick& pick = state->kinds[kind];
        if (pick.pinned || pick.order < Art::kOrder || pick.tied.size() < 2 || !Art::UserPicture(covers, title_id, kind).empty() ||
            Art::Exists(Art::UploadPath(covers, title_id, kind))) continue;
        pe::ui::ArtQuestion question;
        question.kind = kind == Art::kBackground ? 0 : 1;
        for (std::size_t i = 0; i < pick.tied.size() && Art::Exists(Art::AskPath(covers, title_id, kind, i)); ++i)
            question.pictures.push_back(Art::AskPath(covers, title_id, kind, i));
        if (question.pictures.size() > 1) return question;
    }
    return {};
}
bool EdenServices::art_answer(std::uint64_t title_id, int kind, int picture) {
    // Its small copy shows at once; the art thread fetches the large one as soon as it is free.
    const Art::Kind which = kind == 0 ? Art::kBackground : Art::kCard;
    if (const std::string small = Art::AskPath(Eden::CoversDir(), title_id, which, static_cast<std::size_t>(std::max(0, picture)));
        picture > 0 && Art::Exists(small)) {
        const std::lock_guard lock(art_lock_);
        (which == Art::kBackground ? art_ready_ : art_cards_)[title_id] = small;
    }
    return QueueArt({ArtRequest::What::picture, title_id, kind, static_cast<std::uint64_t>(std::max(0, picture))});
}
bool EdenServices::art_reset(std::uint64_t title_id) {
    return QueueArt({ArtRequest::What::reset, title_id, 0, 0});
}

pe::ui::GameArt EdenServices::game_art(std::uint64_t title_id) {
    pe::ui::GameArt art;
    if (title_id == 0) return art;
    const std::string covers = Eden::CoversDir();
    const Eden::Preferences settings = Eden::LoadPreferences();
    art.downloads = settings.background_art && !ArtAccess(settings.art_key).empty();
    art.folder = covers;
    const std::shared_ptr<const Art::ArtState> state = ArtStateOf(title_id);
    art.game = state->game;
    art.game_name = state->game_name;
    art.game_chosen = state->game_chosen;
    art.why = state->match_why;
    for (const Art::FoundGame& game : state->choices) art.choices.push_back({game.id, game.name, game.year, game.verified});
    for (const Art::Kind kind : {Art::kBackground, Art::kCard}) {
        pe::ui::ArtSide& side = art.sides[kind == Art::kBackground ? 0 : 1]; // (the launcher's order: background, card)
        const Art::ArtPick& pick = state->kinds[kind];
        side.pick = pick.pick;
        side.picks = pick.picks;
        side.author = pick.author;
        side.unsure = pick.unsure && !pick.pinned;
        side.folder_names = Art::TitleKey(title_id) + "-" + Art::kKindNames[kind] + ".jpg";
        using Source = pe::ui::ArtSide::Source;
        if (!Art::UserPicture(covers, title_id, kind).empty()) side.source = Source::folder;
        else if (Art::Exists(Art::UploadPath(covers, title_id, kind))) side.source = Source::uploaded;
        else if (const std::string kept = kind == Art::kBackground ? Art::KeptArt(covers, title_id) : Art::KeptCard(covers, title_id); !kept.empty()) {
            side.source = pick.pinned ? Source::chosen : Source::automatic;
            side.iidb = kept == Art::DownloadPath(covers, title_id, kind, Art::kIiDb);
        }
    }
    const std::lock_guard lock(art_lock_);
    if (const auto card = art_cards_.find(title_id); card != art_cards_.end()) art.sides[1].path = card->second;
    if (const auto ready = art_ready_.find(title_id); ready != art_ready_.end()) art.sides[0].path = ready->second;
    art.busy = art_busy_.contains(title_id);
    if (const auto note = art_notes_.find(title_id); note != art_notes_.end()) {
        art.message = note->second.text;
        art.message_warning = note->second.warning;
        art.serial = note->second.serial;
    }
    return art;
}

bool EdenServices::art_needs_choice(std::uint64_t title_id) {
    if (title_id == 0) return false;
    std::shared_ptr<const Art::ArtState> state;
    {
        const std::lock_guard lock(art_lock_);
        const auto found = art_states_.find(title_id);
        if (found == art_states_.end()) return false; // read with the library (StartArt)
        state = found->second;
    }
    // Only when it is not known which game it is. (Pictures scored alike are no question: one of them is there.)
    return state->game == 0 && !state->choices.empty();
}

pe::ui::ArtUpload EdenServices::start_art_upload(std::uint64_t title_id, int kind, const std::string& name) {
    const Art::Kind which = kind == 0 ? Art::kBackground : Art::kCard;
    {
        const std::lock_guard lock(art_lock_);
        art_upload_title_ = title_id;
    }
    (void)art_upload_.Start(name, Art::kKindNames[which], [this, title_id, which](const std::string& bytes) -> std::string {
        pe::gfx::Image picture;
        if (!ArtKeep::Decode(bytes, &picture)) return tr("This picture can't be read. Send a JPEG or PNG.");
        if (picture.width < 320 || picture.height < 180)
            return fill(tr("This picture is too small ({0}). It has to be at least 320x180; 1280 pixels wide looks best."),
                        {std::to_string(picture.width) + "x" + std::to_string(picture.height)});
        const std::string covers = Eden::CoversDir();
        (void)mkdir(covers.c_str(), 0777);
        (void)mkdir(Art::Folder(covers).c_str(), 0777);
        const std::string path = Art::UploadPath(covers, title_id, which);
        if (!ArtKeep::Keep(picture, path, which, true)) return tr("The picture could not be saved on the console.");
        if (which == Art::kCard) (void)std::remove(Art::CardBlurPath(covers, title_id).c_str());
        std::fprintf(stderr, "[Tengu] background art: %016llX %s: uploaded %dx%d, kept at %s\n",
                     static_cast<unsigned long long>(title_id), Art::kKindNames[which], picture.width, picture.height,
                     path.c_str());
        ArtGame game{title_id, {}, {}};
        {
            const std::lock_guard lock(art_lock_);
            for (const ArtGame& known : art_games_)
                if (known.title_id == title_id) game = known;
            art_notes_[title_id] = {which == Art::kBackground ? tr("Your background is shown.") : tr("Your card is shown."),
                                    false, ++art_serial_};
        }
        SettleArt(game, std::time(nullptr));
        FollowArt();
        return {};
    });
    return art_upload();
}

pe::ui::ArtUpload EdenServices::art_upload() {
    const Eden::PictureUpload::Status status = art_upload_.Get();
    pe::ui::ArtUpload upload;
    upload.state = static_cast<pe::ui::ArtUpload::State>(status.state);
    upload.url = status.url;
    upload.message = status.message;
    upload.received = status.received;
    return upload;
}

void EdenServices::stop_art_upload() {
    art_upload_.Stop();
}

pe::ui::ArtUpload EdenServices::start_key_page() {
    {
        const std::lock_guard lock(art_lock_);
        art_key_sent_.reset();
    }
    (void)art_upload_.StartKey([this](const std::string& key) -> std::string {
        if (!Art::LooksLikeKey(key))
            return tr("That doesn't look like an API key, which has 32 letters and digits. Copy the whole key again.");
        const std::lock_guard lock(art_lock_);
        art_key_sent_ = key;
        return {};
    });
    return art_upload();
}

std::optional<std::string> EdenServices::take_art_key() {
    const std::lock_guard lock(art_lock_);
    return std::exchange(art_key_sent_, std::nullopt);
}

bool EdenServices::open_page_here() {
    const std::string url = art_upload_.LocalUrl();
    if (url.empty()) return false;
    const int rc = sceSystemServiceLaunchWebBrowser(url.c_str(), nullptr);
    std::fprintf(stderr, "[Tengu] art upload: sceSystemServiceLaunchWebBrowser returned %#x\n",
                 static_cast<unsigned>(rc));
    return rc >= 0;
}

void EdenServices::ArtRun() {
    for (;;) {
        std::vector<ArtGame> games;
        std::set<std::uint64_t> titles; // every title in the library, on the console or a source
        bool complete = false;
        {
            const std::lock_guard lock(art_lock_);
            games = art_games_;
            titles = art_titles_;
            complete = art_complete_;
            art_again_ = false;
        }
        const std::set<std::uint64_t> squares = MissingSquares();
        for (ArtGame& game : games) game.square = squares.contains(game.title_id);
        // What was played last stands on Home, so its art comes first.
        const auto played = Eden::PlayTime::Load(
            Eden::PlayTime::FilesOf(Eden::ConfigDir(), Eden::Settings::OwnProfile(Eden::SettingsFile())).times);
        const auto last = [&](const ArtGame& game) {
            const Eden::PlayTime::Entry* entry = Eden::PlayTime::Find(played, game.title_id);
            return entry ? entry->last : 0;
        };
        std::stable_sort(games.begin(), games.end(), [&](const ArtGame& a, const ArtGame& b) { return last(a) > last(b); });
        bool later = false; // the art server told the app to wait
        try {
            const std::string covers = Eden::CoversDir();
            (void)mkdir(covers.c_str(), 0777);
            (void)mkdir(Art::Folder(covers).c_str(), 0777);
            const Eden::Preferences settings = Eden::LoadPreferences();
            const std::string access = ArtAccess(settings.art_key);
            const bool keyed = !access.empty();
            const bool downloads = settings.background_art && keyed;
            const std::time_t now = std::time(nullptr);
            // Art follows the library: what was kept for a game that left it goes first (only after
            // a complete reading of the library: a games folder that could not be read takes no art
            // away). The player's own pictures in the covers folder stay.
            if (complete) {
                std::set<std::string> blurs;
                for (const ArtGame& game : games)
                    if (!game.cover.empty()) blurs.insert(Art::FallbackPath(covers, game.cover));
                if (const std::size_t gone = Art::PurgeOthers(covers, titles, blurs); gone != 0) {
                    std::fprintf(stderr, "[Tengu] background art: %zu files of games no longer in the library removed\n",
                                 gone);
                    const std::lock_guard lock(art_lock_);
                    std::erase_if(art_ready_, [&](const auto& kept) { return !titles.contains(kept.first); });
                    std::erase_if(art_cards_, [&](const auto& kept) { return !titles.contains(kept.first); });
                    std::erase_if(art_blur_, [&](const auto& kept) { return !blurs.contains(kept.second); });
                    std::erase_if(art_states_, [&](const auto& kept) { return !titles.contains(kept.first); });
                }
            }
            for (const ArtGame& game : games) {
                if (art_stop_) break;
                (void)ArtStateOf(game.title_id); // read once: Home asks whether a choice is needed
                SettleArt(game, now);
            }
            // The player's requests (Game settings > Art) come before the rest, and between games.
            const auto serve = [&] {
                for (;;) {
                    ArtRequest request;
                    {
                        const std::lock_guard lock(art_lock_);
                        if (art_requests_.empty() || art_stop_) return;
                        request = art_requests_.front();
                        art_requests_.pop_front();
                    }
                    ArtGame game{request.title_id, {}, {}};
                    bool known = false;
                    for (const ArtGame& entry : games)
                        if (entry.title_id == request.title_id) {
                            game = entry;
                            known = true;
                        }
                    std::pair<std::string, bool> said;
                    if (!known) said = {tr("This game is not in the library."), true};
                    else if (!downloads && (request.what == ArtRequest::What::game || request.what == ArtRequest::What::another))
                        said = {tr("Turn on Download game art and set your SteamGridDB key first."), true};
                    else said = ServeArt(request, game, downloads ? access : std::string{}, std::time(nullptr));
                    if (known) SettleArt(game, std::time(nullptr));
                    const std::lock_guard lock(art_lock_);
                    art_busy_.erase(request.title_id);
                    art_notes_[request.title_id] = {said.first, said.second, ++art_serial_};
                }
            };
            serve();
            // Downloads, only when the player turned them on and gave a SteamGridDB key: one game at
            // a time, one request at a time (Get paces them and waits out "too many requests"); each
            // kind once per title. No answer at all (no network) ends this run: the next reading of
            // the library tries again.
            bool offline = false;
            std::fprintf(stderr, "[Tengu] background art: %zu games; downloads %s\n", games.size(),
                         !settings.background_art ? "off (Settings > Appearance > Download game art)"
                         : ByServer(access)       ? "on, from the art server"
                         : keyed                  ? "on, SteamGridDB key set"
                                                  : "on, but no SteamGridDB key: nothing to download");
            for (const ArtGame& game : games) {
                if (!downloads || art_stop_ || offline || later) break;
                serve();
                const auto got = static_cast<Fetched>(FetchArt(game, access, now, false));
                offline = got == Fetched::offline;
                later = got == Fetched::later;
                SettleArt(game, now);
            }
            serve();
            if (offline && !art_stop_) Eden::Report("background art", "No answer from the art sources: tried again later");
            if (!art_stop_) (void)Art::TrimCache(covers, now);
        } catch (const std::exception& error) {
            Eden::Report("background art", error.what());
        }
        FollowArt(); // the PS5 home screen's tiles show what is here now
        // Told to wait: the games stay to do, and are gone on with when the time has passed, or earlier
        // when something else is wanted (which asks the server nothing before then).
        if (later) {
            // (A minute at least: never round and round.)
            const long long at = std::time(nullptr);
            const long long until = std::max(Eden::ArtFetch::WaitUntil(at), at + 60);
            while (!art_stop_ && std::time(nullptr) < until) {
                {
                    const std::lock_guard lock(art_lock_);
                    if (art_again_ || !art_requests_.empty()) break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            const std::lock_guard lock(art_lock_);
            art_again_ = true;
        }
        const std::lock_guard lock(art_lock_);
        if ((!art_again_ && art_requests_.empty()) || art_stop_) {
            // Requests not served (the app is closing) are not waited for.
            for (const ArtRequest& request : art_requests_) art_busy_.erase(request.title_id);
            art_requests_.clear();
            art_running_ = false;
            art_done_.notify_all();
            return;
        }
    }
}

// ---- save sync ----

bool EdenServices::save_sync_wanted(const std::string& file) {
    SyncSetup setup;
    return !file.empty() && SyncSetupOf(CurrentProfile(user_), &setup) && setup.automatic;
}

void EdenServices::start_save_sync(const std::string& file, bool before) {
    if (before) {
        StartSync({{CurrentProfile(user_), file}}, true);
        return;
    }
    std::vector<SyncJob> jobs;
    for (const auto& [profile, pending] : ReadPending())
        if (pending == file) jobs.push_back({profile, pending});
    StartSync(std::move(jobs), false);
}

void EdenServices::StartSync(std::vector<SyncJob> jobs, bool before) {
    if (sync_thread_.joinable()) {
        {
            const std::lock_guard lock(sync_lock_);
            if (sync_.stage == pe::ui::SaveSyncStage::working || sync_.stage == pe::ui::SaveSyncStage::conflict) return;
        }
        sync_thread_.join();
    }
    // What each needs, read here; its title ID on the thread: Eden's reader takes one caller at a
    // time, and the menu's scan of the games can hold it a while.
    struct Work {
        SyncJob job;
        Eden::Remote::SyncGame game;
        SyncSetup setup;
        bool syncs = false;
        std::string profile_name;
    };
    std::vector<Work> work;
    for (SyncJob& job : jobs) {
        Work item;
        item.job = std::move(job);
        item.game.file = item.job.file;
        item.game.name = GameTitle(item.job.file);
        // Turned off (save-sync.json's "auto"): neither before a game nor what waits from after one.
        item.syncs = SyncSetupOf(item.job.profile, &item.setup) && item.setup.automatic;
        item.profile_name = ProfileName(item.job.profile);
        work.push_back(std::move(item));
    }
    if (work.empty()) return;
    {
        const std::lock_guard lock(sync_lock_);
        sync_ = {};
        sync_.stage = pe::ui::SaveSyncStage::working;
        sync_.before = before;
        sync_.game = work.front().game.name;
        sync_.profile = work.front().profile_name;
        sync_choice_.reset();
    }
    sync_stop_ = false;
    sync_thread_ = std::thread([this, work = std::move(work), before] {
        pe::ui::SaveSync last;
        last.stage = pe::ui::SaveSyncStage::done;
        last.before = before;
        for (Work item : work) {
            if (sync_stop_) break;
            if (const std::string path = RomPath(item.job.file); item.syncs && Eden::FileExists(path)) {
                const std::lock_guard lock(bridge_);
                item.game.title_id = eden_game_title_id(path.c_str());
            }
            {
                const std::lock_guard lock(sync_lock_);
                sync_.game = item.game.name;
                sync_.profile = item.profile_name;
                sync_.stage = pe::ui::SaveSyncStage::working;
            }
            Eden::Remote::SyncResult result;
            if (!item.syncs || item.game.title_id == 0) {
                // The profile no longer syncs, or the game is gone: nothing left to do for it.
                result.outcome = Eden::Remote::SyncOutcome::same;
            } else {
                const std::string& profile = item.job.profile;
                const std::string title = Eden::Remote::TitleFolder(item.game.title_id);
                Eden::Remote::SyncPlaces places;
                places.save = Eden::UserDir() + "/nand/user/save/0000000000000000/" + profile + "/" + title;
                places.store = SyncFolder() + "/" + profile;
                places.work = places.store + "/work";
                places.backups = Eden::DataDir() + "/backup/save-sync/" + profile;
                places.lister = ListSaveFolder;
                result = Eden::Remote::SyncSaveData(
                    item.setup.type, item.setup.settings, item.game, places,
                    [this](const Eden::Remote::SavePlan& plan, const Eden::Remote::LocalSave& local) {
                        std::unique_lock lock(sync_lock_);
                        sync_.stage = pe::ui::SaveSyncStage::conflict;
                        sync_.console_time = local.updated;
                        sync_.server_time = plan.remote_updated;
                        sync_.server_device = plan.remote_device;
                        sync_choice_.reset();
                        sync_changed_.wait(lock, [this] { return sync_choice_.has_value() || sync_stop_.load(); });
                        sync_.stage = pe::ui::SaveSyncStage::working;
                        const pe::ui::SaveChoice choice = sync_choice_.value_or(pe::ui::SaveChoice::neither);
                        return choice == pe::ui::SaveChoice::console ? Eden::Remote::SyncChoice::console :
                               choice == pe::ui::SaveChoice::server  ? Eden::Remote::SyncChoice::server :
                                                                       Eden::Remote::SyncChoice::neither;
                    },
                    [this] { return sync_stop_.load(); });
                const std::string url = TextOf(item.setup.settings, "url");
                last.server = result.user.empty() ? url : result.user + " @ " + url;
                Eden::Report("save sync", (std::string("a game: ") +
                                           (result.outcome == Eden::Remote::SyncOutcome::failed ? result.message :
                                            result.outcome == Eden::Remote::SyncOutcome::uploaded ? "uploaded" :
                                            result.outcome == Eden::Remote::SyncOutcome::downloaded ? "downloaded" :
                                            result.outcome == Eden::Remote::SyncOutcome::kept ? "conflict left as it is" :
                                            result.outcome == Eden::Remote::SyncOutcome::no_game ? "the server does not have the game" :
                                                                                                    "already in step"))
                                              .c_str());
            }
            // After a game: done with it unless it failed (then it is tried again on the next start),
            // or the menu closed in the middle (a conflict not answered is not an answer).
            if (!before && result.outcome != Eden::Remote::SyncOutcome::failed && !sync_stop_) {
                auto pending = ReadPending();
                std::erase(pending, std::pair{item.job.profile, item.job.file});
                WritePending(pending);
            }
            last.game = item.game.name;
            last.profile = item.profile_name;
            if (result.outcome == Eden::Remote::SyncOutcome::failed) {
                last.stage = pe::ui::SaveSyncStage::failed;
                last.error = result.message;
                last.too_old = result.too_old;
                last.server_version = result.version;
                last.needed_version = result.needed;
            } else if (last.stage != pe::ui::SaveSyncStage::failed) {
                last.outcome = result.outcome == Eden::Remote::SyncOutcome::uploaded   ? pe::ui::SaveSyncOutcome::uploaded :
                               result.outcome == Eden::Remote::SyncOutcome::downloaded ? pe::ui::SaveSyncOutcome::downloaded :
                               result.outcome == Eden::Remote::SyncOutcome::kept       ? pe::ui::SaveSyncOutcome::kept :
                               result.outcome == Eden::Remote::SyncOutcome::no_game    ? pe::ui::SaveSyncOutcome::no_game :
                                                                                         pe::ui::SaveSyncOutcome::same;
            }
        }
        const std::lock_guard lock(sync_lock_);
        sync_ = last;
    });
}

pe::ui::SaveSync EdenServices::save_sync() {
    const std::lock_guard lock(sync_lock_);
    return sync_;
}

void EdenServices::choose_save_data(pe::ui::SaveChoice choice) {
    {
        const std::lock_guard lock(sync_lock_);
        sync_choice_ = choice;
    }
    sync_changed_.notify_all();
}

void EdenServices::end_save_sync() {
    const std::lock_guard lock(sync_lock_);
    if (sync_.stage == pe::ui::SaveSyncStage::done || sync_.stage == pe::ui::SaveSyncStage::failed) sync_ = {};
}

void EdenServices::stop_save_sync() {
    {
        const std::lock_guard lock(sync_lock_);
        sync_stop_ = true;
    }
    sync_changed_.notify_all();
}

void EdenServices::will_play(const std::string& file) {
    if (!save_sync_wanted(file)) return;
    auto pending = ReadPending();
    const std::pair<std::string, std::string> job{CurrentProfile(user_), file};
    if (std::find(pending.begin(), pending.end(), job) == pending.end()) pending.push_back(job);
    WritePending(pending);
}

// ---- Settings > Save sync ----

pe::ui::SaveSyncSetup EdenServices::save_sync_setup() {
    pe::ui::SaveSyncSetup setup;
    setup.file = Eden::SaveSync::File();
    if (!Eden::FilesystemAccess()) return setup;
    const auto who = Eden::Profiles::Resolve(user_);
    const Eden::SaveSync::Config config = Eden::SaveSync::Read();
    if (!config.readable) setup.error = config.error;
    setup.automatic = config.automatic;
    for (std::size_t index = 0; index < who.profiles.size(); ++index) {
        const auto& profile = who.profiles[index];
        pe::ui::SaveSyncProfile item;
        item.name = profile.name;
        item.current = static_cast<int>(index) == who.current;
        const Eden::SaveSync::Entry* entry = config.readable ? Eden::SaveSync::Find(config, profile.Key()) : nullptr;
        item.linked = entry != nullptr && !entry->type.empty();
        if (item.linked) {
            const std::string url = TextOf(entry->settings, "url");
            const std::string user = TextOf(entry->settings, "__server_user");
            item.server = user.empty() ? url : user + " @ " + url;
            const Eden::Remote::Backend* backend = Eden::Remote::FindBackend(entry->type);
            if (backend == nullptr || backend->saves == nullptr)
                item.note = "Unknown type \"" + entry->type + "\" in save-sync.json";
        }
        setup.profiles.push_back(std::move(item));
    }
    return setup;
}

std::vector<pe::ui::PairServer> EdenServices::pair_servers() {
    std::vector<pe::ui::PairServer> list;
    for (const PairSource& source : PairSources()) list.push_back({source.name, source.address});
    return list;
}

bool EdenServices::start_pairing(int profile_index, int server_index) {
    {
        const std::lock_guard lock(pair_lock_);
        if (pair_.stage == pe::ui::PairingStage::asking || pair_.stage == pe::ui::PairingStage::waiting) return false;
    }
    if (pair_thread_.joinable()) pair_thread_.join();
    const auto profiles = Eden::Profiles::Read();
    const std::vector<PairSource> sources = PairSources();
    if (profile_index < 0 || profile_index >= static_cast<int>(profiles.size()) || server_index < 0 ||
        server_index >= static_cast<int>(sources.size()))
        return false;
    const auto profile = profiles[static_cast<std::size_t>(profile_index)];
    const PairSource source = sources[static_cast<std::size_t>(server_index)];
    {
        const std::lock_guard lock(pair_lock_);
        pair_ = {};
        pair_.stage = pe::ui::PairingStage::asking;
        pair_.profile = profile.name;
        pair_.server = source.name;
    }
    pair_stop_ = false;
    KeepSaveSyncFile(profiles); // the profile's entry is there to be filled in
    pair_thread_ = std::thread([this, key = profile.Key(), name = profile.name, source] {
        const std::string folder = SyncFolder() + "/" + key;
        const auto fail = [&](std::string error, bool denied = false, bool expired = false) {
            const std::lock_guard lock(pair_lock_);
            pair_.stage = pe::ui::PairingStage::failed;
            pair_.error = std::move(error);
            pair_.denied = denied;
            pair_.expired = expired;
            Eden::Report("save sync", (std::string("pairing a user with a server: ") +
                                       (denied ? "denied" : expired ? "expired" : pair_.error)).c_str());
        };
        Eden::Remote::PairingStart start;
        std::string error;
        const auto stopped = [this] { return pair_stop_.load(); };
        if (!source.pairing->start(source.settings, folder, &start, &error, stopped)) {
            if (pair_stop_) {
                const std::lock_guard lock(pair_lock_);
                pair_ = {};
                return;
            }
            return fail(error);
        }
        if (pair_stop_) {
            const std::lock_guard lock(pair_lock_);
            pair_ = {};
            return;
        }
        {
            const std::lock_guard lock(pair_lock_);
            pair_.stage = pe::ui::PairingStage::waiting;
            pair_.code = start.user_code;
            pair_.address = start.address;
            pair_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(start.expires_in);
        }
        int interval = start.interval;
        for (;;) {
            // Waits the interval, looking now and then whether it is cancelled.
            for (int tenth = 0; tenth < interval * 10; ++tenth) {
                if (pair_stop_) {
                    const std::lock_guard lock(pair_lock_);
                    pair_ = {};
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (std::chrono::steady_clock::now() > pair_until_) return fail({}, false, true);
            start.interval = interval; // slow_down adds to the interval used so far
            const Eden::Remote::PairingResult result = source.pairing->poll(source.settings, folder, start, stopped);
            // Cancelled while it asked: not linked, whatever the answer.
            if (pair_stop_) {
                const std::lock_guard lock(pair_lock_);
                pair_ = {};
                return;
            }
            switch (result.state) {
            case Eden::Remote::PairingState::pending:
                interval = std::max(1, result.interval);
                continue;
            case Eden::Remote::PairingState::denied:
                return fail({}, true);
            case Eden::Remote::PairingState::expired:
                return fail({}, false, true);
            case Eden::Remote::PairingState::failed:
                return fail(result.error);
            case Eden::Remote::PairingState::approved: {
                Eden::SaveSync::Json fields = Eden::SaveSync::Json::parse(result.entry.dump());
                if (!result.user.empty()) fields["__server_user"] = result.user;
                if (!Eden::SaveSync::SetEntry(key, fields)) return fail("save-sync.json cannot be written");
                const std::lock_guard lock(pair_lock_);
                pair_.stage = pe::ui::PairingStage::done;
                pair_.user = result.user;
                Eden::Report("save sync", "paired a user with a server");
                return;
            }
            }
        }
    });
    return true;
}

pe::ui::PairingStatus EdenServices::pairing() {
    const std::lock_guard lock(pair_lock_);
    pe::ui::PairingStatus status = pair_;
    if (status.stage == pe::ui::PairingStage::waiting)
        status.seconds_left = static_cast<int>(std::max<std::int64_t>(
            0, std::chrono::duration_cast<std::chrono::seconds>(pair_until_ - std::chrono::steady_clock::now()).count()));
    return status;
}

void EdenServices::cancel_pairing() {
    pair_stop_ = true;
    const std::lock_guard lock(pair_lock_);
    if (pair_.stage == pe::ui::PairingStage::done || pair_.stage == pe::ui::PairingStage::failed) pair_ = {};
}

bool EdenServices::unlink_profile(int profile_index) {
    const auto profiles = Eden::Profiles::Read();
    if (profile_index < 0 || profile_index >= static_cast<int>(profiles.size())) return false;
    const auto& profile = profiles[static_cast<std::size_t>(profile_index)];
    const bool unlinked = Eden::SaveSync::SetEntry(profile.Key(), Eden::SaveSync::Json::object());
    if (unlinked) Eden::Report("save sync", "unlinked a user");
    return unlinked;
}
