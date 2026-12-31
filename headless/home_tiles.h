// SPDX-License-Identifier: GPL-3.0-or-later
// Games on the PS5's own home screen (docs/FORWARDER.md).
//
// A tile is a small app of its own beside EglantinePS5's, in the folder ShadowMountPlus scans:
//
//   /data/homebrew/PPSA96123 - Some Game/
//       eboot.bin             the forwarder (headless/home_forwarder/forwarder.c), the same in every tile
//       forward-launch.elf    its helper, sent to the console's ELF loader (launch_helper.c)
//       forward.txt           which game this tile starts
//       sce_module/libc.prx   the runtime every native app carries
//       sce_sys/param.json    the tile's own title ID and the game's name
//       sce_sys/icon0.png     the game's cover, 512x512
//       sce_sys/pic0.dds      the game's background, 3840x2160 in BC7 (tile_art.h); only when it has one
//
// ShadowMountPlus registers the folder like any other app's; opening the tile starts EglantinePS5
// with --rom (docs/FORWARDER.md). This header keeps the list of tiles (home-tiles.txt in the
// settings folder), makes and removes their folders, and tells ShadowMountPlus over its local
// HTTP API (port 10101: /api/v1/scan, /api/v1/games/uninstall) so a change shows without waiting.
//
// The console shows copies of its own of a tile's name and pictures, made when it was registered. A
// new name, a first background and one that is gone need it taken off and found again (the console's
// list of apps says whether one has a background); another icon or background is only copied over the
// console's copies (Pictures::renew).
//
// Title IDs: PPSA96000 to PPSA97999, a range no game of the PS5's store is near and EglantinePS5's
// own PPSA73648 is outside of. A game's ID starts from a hash of its file name and moves on past
// IDs already given or installed, and is kept in home-tiles.txt for good: the same game keeps the
// same tile.
//
// Nothing here needs the emulator: home_tiles_check.cpp runs it on a PC against a folder.
#pragma once
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

namespace Eden::HomeTiles {

inline constexpr const char* kAppTitleId = "PPSA73648";
inline constexpr int kFirstId = 96000;
inline constexpr int kIdCount = 2000;
// Changes when what a tile's folder holds changes shape: every tile is then written again.
inline constexpr const char* kLayout = "1";

struct Paths {
    std::string registry;      // home-tiles.txt
    std::string tiles_root;    // /data/homebrew
    std::string forwarder;     // <app>/forwarder: eboot.bin and forward-launch.elf
    std::string libc;          // <app>/sce_module/libc.prx
    std::string fallback_icon; // <app>/sce_sys/icon0.png, for a game without a cover
    std::string registered;    // /user/app: the titles the console has (an ID in use there is not given)
    // The console's ELF loader (9021): the tiles' helper is sent there to make a new tile's files
    // readable and runnable by everyone, which the app may not do itself. 0: nobody is asked.
    int loader_port = 0;
    // ShadowMountPlus refuses to take a title off the home screen while an app is open (409,
    // "game_active"). The tiles still to be taken off are written here, and the helper, which
    // outlives the app, asks again once Tengu has closed. Empty: nobody is handed them.
    std::string pending;  // /data/Tengu/config/home-tiles-unregister.txt (launch_helper.c reads this very file)
    int api_port = 10101; // ShadowMountPlus's, for the helper
    std::string taken_off; // home-tiles-taken-off.txt: the IDs the helper has taken off, a line each
};

// A game of the library.
struct Game {
    std::string file;  // its name in the games folder: what a tile is kept by
    std::string name;  // as the home screen shows it
    std::string rom;   // what --rom gets
    std::string cover; // its cover as the launcher has it (TGA); empty without one
    std::uint64_t title_id = 0;
    std::string picture = {};   // its background as the launcher has it; empty without one
    bool own_picture = false;   // the player's own file, not a download
    bool picture_known = false; // whether it has one is known (else what the tile shows stays)
};

// What the player chose for one game; follow: as Settings says for every game.
enum class Choice : char { follow = '-', add = '+', never = 'x' };

struct Entry {
    std::string file;
    std::string id;     // PPSA9xxxx, kept once given
    Choice choice = Choice::follow;
    std::string folder; // the tile's folder in tiles_root; empty: it has none
    std::string look;   // what the home screen shows of it (name, icon), hashed
    std::string files;  // the rest of what its folder holds, hashed
    bool unregister = false; // ShadowMountPlus has yet to be told to take it off the home screen
    // Its tile is to go: once ShadowMountPlus has taken it off the home screen, its folder is
    // deleted. Until then the folder stays, so turning it back on meanwhile changes nothing.
    bool removing = false;
    std::string title = {};   // the name alone, hashed; empty: written by a version that did not keep it
    std::string picture = {}; // what pic0.dds is made of (PictureMark); empty: it has none
    bool renew = false;       // the console's copies of the pictures are still the earlier ones

    // Its folder is gone.
    void Forget() {
        folder.clear();
        look.clear();
        files.clear();
        title.clear();
        picture.clear();
        renew = false;
    }
};

struct Registry {
    bool all = false; // Settings: every game gets a tile
    std::vector<Entry> entries;

    Entry* Find(std::string_view file) {
        for (Entry& entry : entries)
            if (entry.file == file) return &entry;
        return nullptr;
    }
    const Entry* Find(std::string_view file) const { return const_cast<Registry*>(this)->Find(file); }
    // Whether a game is to have a tile.
    bool Wanted(std::string_view file) const {
        const Entry* entry = Find(file);
        const Choice choice = entry ? entry->choice : Choice::follow;
        // A tile of one version of a game (game_versions.h: "<file>?version=<ID>") is listed only
        // while that version asks for one, whatever Settings says for every game.
        if (file.find("?version=") != std::string_view::npos) return choice != Choice::never;
        return choice == Choice::add || (choice == Choice::follow && all);
    }
    int Tiles() const {
        return static_cast<int>(std::count_if(entries.begin(), entries.end(),
                                              [](const Entry& entry) { return !entry.folder.empty() && !entry.removing; }));
    }
};

// Writes a game's cover as the tile's 512x512 PNG; false when it cannot (the app's icon is used).
using IconWriter = std::function<bool(const std::string& cover, const std::string& png)>;
// One request to ShadowMountPlus: the HTTP status, or -1 when it did not answer.
using Post = std::function<int(const char* route, const std::string& body, std::string* reply)>;

// How the console's copies of a tile's pictures were made to match its folder's.
enum class Renewed {
    done,      // or the console has no copies yet: it makes them from the folder
    failed,    // tried again by the next run
    no_helper, // nobody who can do it: the others are not tried either
};
// The backgrounds of the tiles (tile_art.h).
struct Pictures {
    // Writes `picture` as the PS5's wide picture; false when it cannot (now): tried again by the next run.
    std::function<bool(const std::string& picture, const std::string& dds)> make;
    std::function<Renewed(const std::string& tile)> renew;
    std::function<bool()> newer; // the choices or the library changed meanwhile: this run ends after its tile
};

struct Outcome {
    int made = 0;     // tiles that were not there before
    int changed = 0;  // tiles written again
    int removed = 0;
    int failed = 0;   // tiles that could not be written or removed
    bool asked = false;    // ShadowMountPlus had something to be told
    bool answered = false; // and it answered
    bool deferred = false; // it scans later (something is running)
};

// ---- small things ----

// Where the steps of a run are written (the app's log), set once before the first run: a run that
// ends the app says how far it came.
inline std::function<void(const std::string&)>& Tracer() {
    static std::function<void(const std::string&)> tracer;
    return tracer;
}
inline void Trace(const std::string& text) {
    if (const auto& tracer = Tracer()) tracer(text);
}

inline std::uint64_t Hash(std::string_view text, std::uint64_t hash = 14695981039346656037ull) {
    for (const unsigned char byte : text) hash = (hash ^ byte) * 1099511628211ull;
    return hash;
}
inline std::string Hex(std::uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
    return text;
}

inline bool IsFile(const std::string& path) {
    struct stat info {};
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}
// stat, not lstat: in the app lstat answers "not there" for everything (found on a console: ten
// tiles "removed" whose folders had not been touched).
inline bool Exists(const std::string& path) {
    struct stat info {};
    return stat(path.c_str(), &info) == 0;
}
// Known to be gone: the console says there is no such thing (any other answer is not knowing).
inline bool Gone(const std::string& path) {
    struct stat info {};
    return stat(path.c_str(), &info) != 0 && (errno == ENOENT || errno == ENOTDIR);
}
// A file's or folder's rights and owner, for the log.
inline std::string Rights(const std::string& path) {
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) return "errno " + std::to_string(errno);
    char text[48];
    std::snprintf(text, sizeof(text), "mode %04o owner %d:%d", static_cast<unsigned>(info.st_mode & 07777),
                  static_cast<int>(info.st_uid), static_cast<int>(info.st_gid));
    return text;
}
// A file's size and time, for telling that it changed.
inline std::string FileMark(const std::string& path) {
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) return "none";
    return std::to_string(static_cast<long long>(info.st_size)) + "@" +
           std::to_string(static_cast<long long>(info.st_mtime));
}

inline bool ReadFile(const std::string& path, std::string* data, std::size_t limit = 64u << 20) {
    data->clear();
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    // Not on the stack: the console's threads have small ones.
    std::vector<char> buffer(65536);
    bool ok = true;
    for (std::size_t got; (got = std::fread(buffer.data(), 1, buffer.size(), file)) > 0;) {
        if (data->size() + got > limit) { ok = false; break; }
        data->append(buffer.data(), got);
    }
    ok = ok && !std::ferror(file);
    std::fclose(file);
    return ok;
}

// Written beside, then moved into place: a scan never meets half a file. `mode` is what the file
// is made with (less what the process's mask takes): the console starts an app only when everyone
// may read and run its files (0777, as a folder copied over FTP has them), and the app may not
// change a file's rights afterwards (chmod and chown end it), so a tile's files are made with them.
inline bool WriteFile(const std::string& path, std::string_view data, mode_t mode = 0666) {
    const std::string staged = path + ".new";
    const int fd = ::open(staged.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return false;
    bool ok = true;
    for (std::size_t done = 0; ok && done < data.size();) {
        const auto count = ::write(fd, data.data() + done, data.size() - done);
        if (count <= 0) ok = false;
        else done += static_cast<std::size_t>(count);
    }
    ok = ::close(fd) == 0 && ok;
    ok = ok && std::rename(staged.c_str(), path.c_str()) == 0;
    if (!ok) {
        const int error = errno;
        (void)::unlink(staged.c_str());
        errno = error;
    }
    return ok;
}
inline bool CopyFile(const std::string& from, const std::string& to) {
    std::string data;
    return ReadFile(from, &data) && !data.empty() && WriteFile(to, data, 0777);
}
inline bool MakeFolder(const std::string& path) {
    return mkdir(path.c_str(), 0777) == 0 || errno == EEXIST;
}

// ---- names ----

// A title ID of this header's range.
inline bool OwnId(std::string_view id) {
    if (id.size() != 9 || id.substr(0, 4) != "PPSA") return false;
    int number = 0;
    for (const char c : id.substr(4)) {
        if (c < '0' || c > '9') return false;
        number = number * 10 + (c - '0');
    }
    return number >= kFirstId && number < kFirstId + kIdCount;
}
// A tile's folder: an ID of the range, alone or followed by " - name", and nothing that leaves
// the folder it is in.
inline bool OwnFolder(std::string_view folder) {
    if (folder.size() < 9 || !OwnId(folder.substr(0, 9))) return false;
    if (folder.size() > 9 && folder.substr(9, 3) != " - ") return false;
    return folder.find('/') == std::string_view::npos && folder.find("..") == std::string_view::npos;
}

// The name as a folder may carry it: plain letters, digits and a few signs.
inline std::string FolderName(std::string_view name) {
    std::string text;
    for (const char c : name) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                           std::strchr("-_.,'()!&+", c) != nullptr;
        if (plain && c != '\0') text += c;
        else if (!text.empty() && text.back() != ' ') text += ' ';
        if (text.size() >= 48) break;
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '.')) text.pop_back();
    return text.empty() ? "Game" : text;
}

// The name as param.json may carry it: valid UTF-8 (ShadowMountPlus refuses a file that is not),
// no control characters, at most `limit` bytes.
inline std::string TitleName(std::string_view name, std::size_t limit = 120) {
    std::string text;
    for (std::size_t i = 0; i < name.size();) {
        const unsigned char lead = static_cast<unsigned char>(name[i]);
        std::size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xe ? 3 : (lead >> 3) == 0x1e ? 4 : 0;
        bool valid = length != 0 && i + length <= name.size();
        std::uint32_t code = length == 1 ? lead : length == 2 ? lead & 0x1f : length == 3 ? lead & 0x0f : lead & 0x07;
        for (std::size_t k = 1; valid && k < length; ++k) {
            const unsigned char next = static_cast<unsigned char>(name[i + k]);
            valid = (next & 0xc0) == 0x80;
            code = (code << 6) | (next & 0x3f);
        }
        static constexpr std::uint32_t kLeast[] = {0, 0, 0x80, 0x800, 0x10000};
        valid = valid && code >= kLeast[length] && code <= 0x10ffff && !(code >= 0xd800 && code <= 0xdfff);
        if (!valid) {
            ++i;
            continue;
        }
        if (text.size() + length > limit) break;
        if (code >= 0x20 && code != 0x7f) text.append(name.substr(i, length));
        else if (!text.empty() && text.back() != ' ') text += ' ';
        i += length;
    }
    while (!text.empty() && text.back() == ' ') text.pop_back();
    return text.empty() ? "Game" : text;
}

inline std::string JsonString(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char code[8];
            std::snprintf(code, sizeof(code), "\\u%04x", c);
            out += code;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

// A tile's param.json: the app's own (sce_sys/param.json) with the tile's ID and the game's name,
// and none of the app's memory and video-output attributes (the forwarder draws nothing).
inline std::string ParamJson(const std::string& id, std::string_view name) {
    const std::string number = id.substr(4);
    return "{\n"
           "  \"ageLevel\": {\n    \"default\": 0\n  },\n"
           "  \"applicationCategoryType\": 0,\n"
           "  \"applicationDrmType\": \"free\",\n"
           "  \"attribute\": 0,\n"
           "  \"attribute2\": 0,\n"
           "  \"attribute3\": 0,\n"
           "  \"conceptId\": \"" + number + "\",\n"
           "  \"contentBadgeType\": 1,\n"
           "  \"contentId\": \"UP9000-" + id + "_00-EGLANTINETILE000\",\n"
           "  \"contentVersion\": \"01.000.000\",\n"
           "  \"downloadDataSize\": 0,\n"
           "  \"gameIntent\": {\n    \"permittedIntents\": [\n      {\n        \"intentType\": \"launchActivity\"\n      }\n    ]\n  },\n"
           "  \"localizedParameters\": {\n    \"defaultLanguage\": \"en-US\",\n    \"en-US\": {\n      \"titleName\": " +
           JsonString(TitleName(name)) + "\n    }\n  },\n"
           "  \"masterVersion\": \"01.00\",\n"
           "  \"pubtools\": {\n    \"creationDate\": \"2026-08-22 00:00:00\",\n    \"loudnessSnd0\": \"-28.00\",\n"
           "    \"toolVersion\": \"2.00\"\n  },\n"
           "  \"requiredSystemSoftwareVersion\": \"0x0000000000000000\",\n"
           "  \"sdkVersion\": \"0x0000000000000000\",\n"
           "  \"titleId\": \"" + id + "\",\n"
           "  \"versionFileUri\": \"\"\n"
           "}\n";
}

// What the forwarder reads (forwarder.c): one key=value a line.
inline std::string ForwardText(const std::string& id, const std::string& rom) {
    return "rom=" + rom + "\nexit-after-game=1\nid=" + id + "\napp=" + kAppTitleId + "\n";
}

// A file name the list can keep on one line, and a path the forwarder can pass on.
inline bool Listable(std::string_view text) {
    return !text.empty() && text.size() < 900 &&
           std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

// ---- the list: home-tiles.txt ----
//
//   all=1
//   tile <TAB> ID <TAB> choice (- + x) <TAB> unregister (0 1, 2: and its folder goes after) <TAB> look <TAB> files <TAB> folder <TAB> file
//   art <TAB> ID <TAB> title <TAB> picture <TAB> renew (0 1)     after its tile's line; earlier versions pass over it

inline Registry Load(const std::string& path) {
    Registry registry;
    std::string text;
    if (!ReadFile(path, &text, 4u << 20)) return registry;
    for (std::size_t start = 0; start < text.size();) {
        const std::size_t end = std::min(text.find('\n', start), text.size());
        std::string_view line{text.data() + start, end - start};
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line == "all=1") registry.all = true;
        const bool art = line.substr(0, 4) == "art\t";
        if (!art && line.substr(0, 5) != "tile\t") continue;
        std::vector<std::string> fields;
        for (std::size_t at = art ? 4 : 5; at <= line.size();) {
            const std::size_t tab = std::min(line.find('\t', at), line.size());
            fields.emplace_back(line.substr(at, tab - at));
            at = tab + 1;
        }
        if (art) {
            for (Entry& entry : registry.entries)
                if (fields.size() == 4 && !entry.folder.empty() && entry.id == fields[0]) {
                    entry.title = fields[1];
                    entry.picture = fields[2];
                    entry.renew = fields[3] == "1";
                }
            continue;
        }
        if (fields.size() != 7 || !OwnId(fields[0]) || fields[1].size() != 1 || !Listable(fields[6])) continue;
        if (!fields[5].empty() && (!OwnFolder(fields[5]) || fields[5].substr(0, 9) != fields[0])) continue;
        if (registry.Find(fields[6])) continue;
        Entry entry;
        entry.id = fields[0];
        entry.choice = fields[1] == "+" ? Choice::add : fields[1] == "x" ? Choice::never : Choice::follow;
        entry.unregister = fields[2] == "1" || fields[2] == "2";
        entry.removing = fields[2] == "2" && !fields[5].empty();
        entry.look = fields[3];
        entry.files = fields[4];
        entry.folder = fields[5];
        entry.file = fields[6];
        registry.entries.push_back(std::move(entry));
    }
    return registry;
}

inline bool Save(const std::string& path, const Registry& registry) {
    std::string text = "# EglantinePS5: the games on the PS5 home screen (headless/home_tiles.h). Not for editing.\n";
    text += registry.all ? "all=1\n" : "all=0\n";
    for (const Entry& entry : registry.entries) {
        text += "tile\t" + entry.id + "\t" + static_cast<char>(entry.choice) + "\t" + (entry.removing ? "2" : entry.unregister ? "1" : "0") +
                "\t" + entry.look + "\t" + entry.files + "\t" + entry.folder + "\t" + entry.file + "\n";
        if (!entry.folder.empty() && !entry.title.empty())
            text += "art\t" + entry.id + "\t" + entry.title + "\t" + entry.picture + "\t" + (entry.renew ? "1" : "0") + "\n";
    }
    return WriteFile(path, text);
}

// ---- title IDs ----

inline std::string IdOf(int number) {
    char text[16];
    std::snprintf(text, sizeof(text), "PPSA%05d", number);
    return text;
}

// An ID for a game that has none: from its file name's hash on, the first that no tile has, the
// console has no title of and no folder in the tiles' root is named after. Empty: all are taken.
inline std::string NewId(const Paths& paths, const Registry& registry, std::string_view file) {
    const int first = static_cast<int>(Hash(file) % static_cast<std::uint64_t>(kIdCount));
    for (int step = 0; step < kIdCount; ++step) {
        const std::string id = IdOf(kFirstId + (first + step) % kIdCount);
        const bool given = std::any_of(registry.entries.begin(), registry.entries.end(),
                                       [&](const Entry& entry) { return entry.id == id; });
        if (given) continue;
        // One look at each place (lstat): a place that cannot be looked at counts as free.
        Trace("ID " + id + " for " + std::string{file} + ": looking at " + paths.registered + " and " + paths.tiles_root);
        // (stat: a place that cannot be looked at counts as free.)
        if (!paths.registered.empty() && Exists(paths.registered + "/" + id)) continue;
        if (Exists(paths.tiles_root + "/" + id)) continue;
        Trace("ID " + id + " is free");
        return id;
    }
    return {};
}

// ---- a tile's folder ----

inline bool TileThere(const Paths& paths, const std::string& folder) {
    const std::string tile = paths.tiles_root + "/" + folder;
    return IsFile(tile + "/eboot.bin") && IsFile(tile + "/forward.txt") && IsFile(tile + "/forward-launch.elf") &&
           IsFile(tile + "/sce_module/libc.prx") && IsFile(tile + "/sce_sys/param.json") &&
           IsFile(tile + "/sce_sys/icon0.png");
}

// Sends the tiles' helper (forward-launch.elf) to the console's ELF loader with one request (a
// line of forward_request.h's, here "open=<a tile's folder>") and waits for its "ok". The loader
// runs it outside the sandbox, where a file's rights and owner can be set: what the self-update
// helper does for the app's own files. False when the loader or the helper did not answer.
inline bool AskHelper(const Paths& paths, const std::string& request) {
    std::string program;
    if (paths.loader_port <= 0 || !ReadFile(paths.forwarder + "/forward-launch.elf", &program) || program.empty()) return false;
    Trace("helper: " + request + " through the loader on port " + std::to_string(paths.loader_port));
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        Trace("helper: no socket, errno " + std::to_string(errno));
        return false;
    }
    timeval wait{5, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait));
#ifdef SO_NOSIGPIPE
    const int on = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(paths.loader_port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    if (!ok) Trace("helper: the loader does not take a connection, errno " + std::to_string(errno));
    const std::string all = program + request + "\ngo\n";
    for (std::size_t sent = 0; ok && sent < all.size();) {
#ifdef MSG_NOSIGNAL
        const auto count = send(fd, all.data() + sent, all.size() - sent, MSG_NOSIGNAL);
#else
        const auto count = send(fd, all.data() + sent, all.size() - sent, 0);
#endif
        if (count <= 0) {
            Trace("helper: sending stopped after " + std::to_string(sent) + " of " + std::to_string(all.size()) +
                  " bytes, errno " + std::to_string(errno));
            ok = false;
        } else {
            sent += static_cast<std::size_t>(count);
        }
    }
    char answer[3] = {};
    std::size_t got = 0;
    while (ok && got < sizeof(answer)) {
        const auto count = recv(fd, answer + got, sizeof(answer) - got, 0);
        if (count <= 0) {
            Trace("helper: sent, but " + std::string{count == 0 ? "the connection was closed" : "nothing came back in 5 s"} +
                  " (" + std::to_string(got) + " bytes of its answer, errno " + std::to_string(count == 0 ? 0 : errno) + ")");
            ok = false;
        } else {
            got += static_cast<std::size_t>(count);
        }
    }
    close(fd);
    if (ok && std::memcmp(answer, "ok\n", 3) != 0) Trace("helper: it answered no");
    return ok && std::memcmp(answer, "ok\n", 3) == 0;
}

// Takes a tile's folder away: the files this header put there, then the folders. A folder that is
// not a tile's (no forward.txt) or holds anything else is left as it is. True only when the
// console says the folder is no longer there; what could not be taken away is in the log.
inline bool RemoveTile(const Paths& paths, const std::string& folder) {
    if (!OwnFolder(folder)) return false;
    const std::string tile = paths.tiles_root + "/" + folder;
    if (Gone(tile)) return true;
    Trace("removing " + tile + " (" + Rights(tile) + ")");
    // forward.txt is a tile's mark: it goes in first and comes out last. Without it only empty
    // folders are taken away (a tile that never got as far as its first file).
    if (IsFile(tile + "/forward.txt")) {
        // param.json first: without it the folder is no app to a scan that comes by now.
        for (const char* name : {"sce_sys/param.json", "sce_sys/param.json.new", "sce_sys/icon0.png",
                                 "sce_sys/icon0.png.new", "sce_sys/pic0.dds", "sce_sys/pic0.dds.new", "sce_module/libc.prx", "sce_module/libc.prx.new",
                                 "forward-launch.elf", "forward-launch.elf.new", "eboot.bin", "eboot.bin.new",
                                 "forward.txt.new", "forward.txt"})
            if (::unlink((tile + "/" + name).c_str()) != 0 && errno != ENOENT)
                Trace(std::string{"could not remove "} + name + ", errno " + std::to_string(errno));
    } else {
        Trace("no forward.txt in it: only its empty folders are taken away");
    }
    for (const std::string& part : {tile + "/sce_sys", tile + "/sce_module", tile})
        if (rmdir(part.c_str()) != 0 && errno != ENOENT)
            Trace("could not remove the folder " + part + ", errno " + std::to_string(errno));
    const bool gone = Gone(tile) && !IsFile(tile + "/sce_sys/param.json") && !IsFile(tile + "/eboot.bin");
    Trace(gone ? "removed" : "still there: " + Rights(tile));
    return gone;
}

// Makes or renews a tile's folder. forward.txt, the tile's mark, goes in first and param.json last:
// until then the folder is no app to ShadowMountPlus, which also leaves a folder alone until it has
// not changed for ten seconds. `before_app` is called before param.json is written: what it puts there
// is registered with a new tile.
inline bool WriteTile(const Paths& paths, const std::string& folder, const std::string& id, const Game& game,
                      const IconWriter& icon, const std::function<void()>& before_app = {}) {
    if (!OwnFolder(folder) || folder.substr(0, 9) != id) return false;
    const std::string tile = paths.tiles_root + "/" + folder;
    Trace("writing " + tile + ": folders");
    if (!MakeFolder(tile) || !MakeFolder(tile + "/sce_sys") || !MakeFolder(tile + "/sce_module")) {
        Trace("folders failed, errno " + std::to_string(errno));
        return false;
    }
    // A folder that is already there and is not a tile's is somebody else's.
    if (!IsFile(tile + "/forward.txt") && (Exists(tile + "/eboot.bin") || Exists(tile + "/sce_sys/param.json"))) return false;
    Trace("writing forward.txt and the programs");
    if (!WriteFile(tile + "/forward.txt", ForwardText(id, game.rom), 0777) ||
        !CopyFile(paths.forwarder + "/eboot.bin", tile + "/eboot.bin") ||
        !CopyFile(paths.forwarder + "/forward-launch.elf", tile + "/forward-launch.elf") ||
        !CopyFile(paths.libc, tile + "/sce_module/libc.prx")) {
        Trace("programs failed, errno " + std::to_string(errno));
        return false;
    }
    const std::string png = tile + "/sce_sys/icon0.png";
    bool drawn = false;
    if (!game.cover.empty() && icon) {
        Trace("icon: drawing " + game.cover);
        drawn = icon(game.cover, png + ".new") && IsFile(png + ".new");
        Trace(drawn ? "icon: written" : "icon: not drawn, the app's is used");
        // Through WriteFile, for the rights a tile's files are made with.
        std::string picture;
        drawn = drawn && ReadFile(png + ".new", &picture, 16u << 20) && !picture.empty();
        (void)::unlink((png + ".new").c_str());
        drawn = drawn && WriteFile(png, picture, 0777);
    }
    if (!drawn && !CopyFile(paths.fallback_icon, png)) {
        Trace("icon failed, errno " + std::to_string(errno));
        return false;
    }
    if (before_app) before_app();
    Trace("writing param.json");
    const bool written = WriteFile(tile + "/sce_sys/param.json", ParamJson(id, game.name), 0777);
    Trace(written ? "tile written; eboot.bin " + Rights(tile + "/eboot.bin") + ", folder " + Rights(tile)
                  : "param.json failed, errno " + std::to_string(errno));
    // Made with the rights the console wants (WriteFile). Only where that did not come out (a mask
    // on the process, another owner) is the helper asked to set them from outside the sandbox.
    struct stat info {};
    const bool runnable = stat((tile + "/eboot.bin").c_str(), &info) == 0 && (info.st_mode & 0555) == 0555 && info.st_uid == 0;
    if (written && !runnable && paths.loader_port > 0) {
        const bool opened = AskHelper(paths, "open=" + tile);
        Trace(std::string{opened ? "helper: rights set; eboot.bin " : "helper: rights not set; eboot.bin "} + Rights(tile + "/eboot.bin"));
    }
    return written;
}

// What the home screen shows of a game: its name and its cover's picture.
inline std::string LookOf(const Paths& paths, const Game& game) {
    std::uint64_t hash = Hash(TitleName(game.name));
    std::string cover;
    if (!game.cover.empty() && ReadFile(game.cover, &cover, 16u << 20) && !cover.empty())
        hash = Hash(cover, Hash("cover", hash));
    else
        hash = Hash(FileMark(paths.fallback_icon), Hash("app", hash));
    return Hex(hash);
}
// The rest of what a tile's folder holds: which game it starts, and the programs copied into it
// (they change with an update of the app).
inline std::string FilesOf(const Paths& paths, const std::string& id, const Game& game) {
    std::uint64_t hash = Hash(kLayout);
    for (const std::string& part : {id, game.rom, FileMark(paths.forwarder + "/eboot.bin"),
                                    FileMark(paths.forwarder + "/forward-launch.elf"), FileMark(paths.libc)})
        hash = Hash(part, Hash("|", hash));
    return Hex(hash);
}

// What a picture file holds, for telling that it is another one. Its time says nothing (a file that is
// used gets a new one), and reading megabytes for each tile at every start would be too much: its size and
// pieces from all over it.
inline std::string PictureMark(const std::string& path, bool own) {
    static constexpr const char* kPictureLook = "2"; // changes with the way pic0.dds is drawn: all are made again
    static constexpr long kPieces = 64, kPiece = 4096;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return {};
    struct stat info {};
    std::uint64_t hash = Hash(kPictureLook);
    bool ok = fstat(fileno(file), &info) == 0 && info.st_size > 0;
    const long size = ok ? static_cast<long>(info.st_size) : 0;
    hash = Hash(std::to_string(size), hash);
    std::vector<char> piece(static_cast<std::size_t>(kPiece));
    for (long at = 0; ok && at < kPieces; ++at) {
        ok = std::fseek(file, size / kPieces * at, SEEK_SET) == 0;
        hash = Hash({piece.data(), ok ? std::fread(piece.data(), 1, piece.size(), file) : 0}, hash);
        ok = ok && !std::ferror(file);
    }
    std::fclose(file);
    return ok ? (own ? "own-" : "art-") + Hex(hash) : std::string{};
}

// What became of a tile's background.
enum class PictureChange { none, first, another, gone };

// Makes sce_sys/pic0.dds of a tile's folder the game's background. A download that is no longer kept leaves
// the tile as it is (the launcher keeps only so many); a picture of the player's own that is gone goes here too.
inline PictureChange FollowPicture(const Paths& paths, const Registry& registry, Entry& entry, const std::string& folder,
                                   const Game& game, const Pictures& pictures) {
    const std::string dds = paths.tiles_root + "/" + folder + "/sce_sys/pic0.dds";
    if (game.picture.empty()) {
        if (!game.picture_known || entry.picture.substr(0, 4) != "own-") return PictureChange::none;
        if (::unlink(dds.c_str()) != 0 && errno != ENOENT) return PictureChange::none;
        Trace(entry.id + ": its background is gone");
        entry.picture.clear();
        return PictureChange::gone;
    }
    const std::string mark = PictureMark(game.picture, game.own_picture);
    if (mark.empty() || !pictures.make || (mark == entry.picture && IsFile(dds))) return PictureChange::none;
    // Another tile of the same game may have it already.
    bool made = false;
    for (const Entry& other : registry.entries)
        if (!made && &other != &entry && other.picture == mark && !other.folder.empty())
            made = CopyFile(paths.tiles_root + "/" + other.folder + "/sce_sys/pic0.dds", dds);
    if (!made) {
        Trace(entry.id + ": making its background of " + game.picture);
        made = pictures.make(game.picture, dds);
    }
    Trace(entry.id + (made ? ": background written" : ": no background now, tried again by the next run"));
    if (!made) return PictureChange::none;
    const bool first = entry.picture.empty();
    entry.picture = mark;
    return first ? PictureChange::first : PictureChange::another;
}

// Whether this build can make tiles at all: the forwarder is in the app's folder.
inline bool Available(const Paths& paths) {
    return IsFile(paths.forwarder + "/eboot.bin") && IsFile(paths.forwarder + "/forward-launch.elf") &&
           IsFile(paths.libc) && IsFile(paths.fallback_icon);
}

// ---- ShadowMountPlus ----

// The port of its HTTP API from its config.ini ([api] port, enabled; api_port and api_enabled in
// its older flat file); 10101 when the file says nothing, 0 when it is switched off.
inline int ApiPort(const std::string& config = "/data/shadowmount/config.ini") {
    std::string text;
    int port = 10101;
    if (!ReadFile(config, &text, 1u << 20)) return port;
    std::string section;
    for (std::size_t start = 0; start < text.size();) {
        const std::size_t end = std::min(text.find('\n', start), text.size());
        std::string line = text.substr(start, end - start);
        start = end + 1;
        line.erase(std::remove_if(line.begin(), line.end(), [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '"'; }),
                   line.end());
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[') {
            section = line;
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string::npos) continue;
        std::string key = line.substr(0, equals);
        const std::string value = line.substr(equals + 1);
        if (section == "[api]") key = "api_" + key;
        if (key == "api_port" && std::atoi(value.c_str()) > 0 && std::atoi(value.c_str()) < 65536) port = std::atoi(value.c_str());
        if (key == "api_enabled" && (value == "0" || value == "off" || value == "false" || value == "no")) return 0;
    }
    return port;
}

// One POST of a JSON object to the console's own address. The HTTP status; -1 without an answer.
inline int HttpPost(int port, const char* route, const std::string& body, std::string* reply, int seconds = 3) {
    if (reply) reply->clear();
    if (port <= 0) return -1;
    Trace(std::string{"ShadowMountPlus: POST "} + route + " on port " + std::to_string(port));
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        Trace("no socket, errno " + std::to_string(errno));
        return -1;
    }
    timeval wait{seconds, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait));
#ifdef SO_NOSIGPIPE
    const int on = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int status = -1;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        const std::string request = std::string{"POST "} + route + " HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                                    "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
                                    "\r\nConnection: close\r\n\r\n" + body;
        std::size_t sent = 0;
        while (sent < request.size()) {
#ifdef MSG_NOSIGNAL
            const auto count = send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
#else
            const auto count = send(fd, request.data() + sent, request.size() - sent, 0);
#endif
            if (count <= 0) break;
            sent += static_cast<std::size_t>(count);
        }
        std::string answer;
        if (sent == request.size()) {
            char buffer[4096];
            for (;;) {
                const auto count = recv(fd, buffer, sizeof(buffer), 0);
                if (count <= 0) break;
                answer.append(buffer, static_cast<std::size_t>(count));
                if (answer.size() > 65536) break;
                // The whole answer is in once its announced length is.
                const std::size_t head = answer.find("\r\n\r\n");
                if (head == std::string::npos) continue;
                std::size_t length = answer.find("Content-Length:");
                if (length == std::string::npos) length = answer.find("content-length:");
                if (length != std::string::npos && length < head &&
                    answer.size() >= head + 4 + static_cast<std::size_t>(std::atol(answer.c_str() + length + 15)))
                    break;
            }
        }
        if (answer.size() >= 12 && answer.compare(0, 5, "HTTP/") == 0) status = std::atoi(answer.c_str() + 9);
        if (reply) {
            const std::size_t head = answer.find("\r\n\r\n");
            if (head != std::string::npos) *reply = answer.substr(head + 4);
        }
    }
    close(fd);
    Trace(std::string{"ShadowMountPlus: "} + route + " -> " + (status > 0 ? std::to_string(status) : "no answer"));
    return status > 0 ? status : -1;
}

// The tiles ShadowMountPlus has not taken off the home screen (it refuses while an app is open) go
// to the helper: their IDs into Paths::pending, the helper through the loader. It waits until
// EglantinePS5 has closed, asks ShadowMountPlus again for each and then for a scan. A list that
// was handed over already is not handed over again by this process; the marks in the list stay,
// so the next run asks itself as well (404 then: done).
inline void HandPending(const Paths& paths, const Registry& registry) {
    static std::string handed;
    if (paths.pending.empty() || paths.loader_port <= 0 || paths.api_port <= 0) return;
    std::string text = "port=" + std::to_string(paths.api_port) + "\n";
    int count = 0;
    for (const Entry& entry : registry.entries)
        if (entry.unregister && OwnId(entry.id)) {
            // A tile to go names its folder: the helper deletes it once the tile is off the home screen.
            text += entry.id;
            if (entry.removing && OwnFolder(entry.folder)) text += "\t" + paths.tiles_root + "/" + entry.folder;
            text += "\n";
            ++count;
        }
    if (count == 0) {
        // Nothing waits any more (turned back on meanwhile): a helper still waiting finds no list and ends.
        if (!handed.empty() || Exists(paths.pending)) {
            (void)unlink(paths.pending.c_str());
            Trace("nothing waits to be taken off the home screen any more: the helper's list is withdrawn");
        }
        handed.clear();
        return;
    }
    if (text == handed) return;
    Trace(std::to_string(count) + " tiles still on the home screen: handed to the helper, which asks ShadowMountPlus "
          "again once Tengu is closed");
    if (!WriteFile(paths.pending, text)) {
        Trace("could not write " + paths.pending + ", errno " + std::to_string(errno));
        return;
    }
    // The helper reads the file whether or not the request reaches it; its answer only says so.
    const bool answered = AskHelper(paths, "unregister=" + paths.pending);
    Trace(answered ? "helper: has the list" : "helper: did not say it has the list (it reads " + paths.pending + " when it runs)");
    handed = text;
}

// ---- keeping the tiles in step with the library ----

// The tiles the helper took off once EglantinePS5 had closed (Paths::taken_off): done, not asked for again.
inline void TakeNote(const Paths& paths, Registry& registry) {
    std::string text;
    if (paths.taken_off.empty() || !ReadFile(paths.taken_off, &text, 1u << 20)) return;
    // A list that stays would undo what is asked for later.
    if (::unlink(paths.taken_off.c_str()) != 0) return;
    for (Entry& entry : registry.entries) {
        if (!entry.unregister || !OwnId(entry.id) || text.find(entry.id + "\n") == std::string::npos) continue;
        Trace(entry.id + ": the helper took it off the home screen");
        if (entry.removing) {
            if (!RemoveTile(paths, entry.folder)) continue;
            entry.Forget();
            entry.removing = false;
        }
        entry.unregister = false;
    }
}

// The console's copies of the pictures that changed, once nothing else of the tile waits.
inline void RenewCopies(const Paths& paths, Registry& registry, const Pictures& pictures, const std::function<bool()>& stop) {
    for (Entry& entry : registry.entries) {
        if (!entry.renew || entry.unregister || entry.removing || entry.folder.empty() || !pictures.renew) continue;
        if (stop()) return;
        const Renewed renewed = pictures.renew(paths.tiles_root + "/" + entry.folder);
        if (renewed == Renewed::no_helper) return;
        entry.renew = renewed != Renewed::done;
    }
}

// Makes or renews one game's tile (`entry`: with its ID). False when it could not be written.
inline bool FollowGame(const Paths& paths, const Registry& registry, Entry& entry, const Game& game, const IconWriter& icon,
                       const Pictures& pictures, Outcome& outcome) {
    Trace(game.file + ": " + entry.id + ", reading its cover " + (game.cover.empty() ? "(none)" : game.cover));
    const std::string look = LookOf(paths, game);
    const std::string files = FilesOf(paths, entry.id, game);
    const std::string title = Hex(Hash(TitleName(game.name)));
    const bool fresh = entry.folder.empty();
    const bool there = !fresh && TileThere(paths, entry.folder);
    const std::string folder = fresh ? entry.id + " - " + FolderName(game.name) : entry.folder;
    const std::string earlier = entry.picture;
    PictureChange picture = PictureChange::none;
    const auto follow_picture = [&] { picture = FollowPicture(paths, registry, entry, folder, game, pictures); };
    const bool same = there && look == entry.look && files == entry.files;
    if (same) {
        follow_picture();
        entry.title = title;
        if (picture == PictureChange::none) {
            Trace(game.file + ": as it was");
            return true;
        }
    } else if (!WriteTile(paths, folder, entry.id, game, icon, follow_picture)) {
        // What was begun for a new tile is taken away again: half a folder is nobody's.
        if (fresh) (void)RemoveTile(paths, folder);
        entry.picture = earlier;
        return false;
    }
    if (!fresh) {
        const bool new_name = there && look != entry.look && title != entry.title;
        if (new_name || picture == PictureChange::first || picture == PictureChange::gone) entry.unregister = true;
        else if (look != entry.look || picture == PictureChange::another) entry.renew = true;
    }
    if (fresh || entry.unregister) entry.renew = false; // the console copies the folder anew
    entry.folder = folder;
    entry.look = look;
    entry.files = files;
    entry.title = title;
    ++(fresh ? outcome.made : outcome.changed);
    return true;
}

// Makes the tiles of the games that are to have one, renews those whose game changed, takes away
// those of games that are not to have one (and, when `complete`, of games that left the library:
// a list that could not be read in full takes no tile away), then tells ShadowMountPlus.
// `stopped` ends it early (the menu is closing); what is left is done by the next call.
inline Outcome Sync(const Paths& paths, Registry& registry, const std::vector<Game>& games, bool complete,
                    const IconWriter& icon, const Post& post, const std::function<bool()>& stopped = {},
                    const Pictures& pictures = {}) {
    Outcome outcome;
    const auto stop = [&] { return stopped && stopped(); };
    Trace("sync start: " + std::to_string(games.size()) + " games, " + std::to_string(registry.entries.size()) +
          " in the list, every game " + (registry.all ? "on" : "off") + (complete ? "" : ", library not read in full"));
    TakeNote(paths, registry);
    const auto take_away = [&](Entry& entry) {
        // With ShadowMountPlus to ask, the folder stays until it has taken the tile off the home
        // screen (below, or the helper once Tengu is closed): off and on again in the
        // meantime leaves everything as it was.
        if (post) {
            if (!entry.removing) Trace(entry.id + ": to be taken off the home screen");
            // It waited to be found again as it is now: should it be wanted after all, it still does.
            if (entry.unregister && !entry.removing) {
                entry.look.clear();
                entry.title.clear();
            }
            entry.unregister = true;
            entry.removing = true;
            ++outcome.removed;
            return;
        }
        if (RemoveTile(paths, entry.folder)) {
            entry.Forget();
            entry.unregister = true;
            ++outcome.removed;
        } else {
            ++outcome.failed;
        }
    };
    for (const Game& game : games) {
        if (stop()) return outcome;
        if (!Listable(game.file) || game.file.find('\t') != std::string::npos || !Listable(game.rom)) continue;
        Entry* entry = registry.Find(game.file);
        if (!registry.Wanted(game.file)) {
            if (entry && !entry->folder.empty() && !entry->removing) take_away(*entry);
            continue;
        }
        if (!entry) {
            registry.entries.push_back({game.file, {}, Choice::follow, {}, {}, {}, false});
            entry = &registry.entries.back();
        }
        if (entry->removing) {
            // Turned off and on again before ShadowMountPlus took it off: nothing to do.
            Trace(entry->id + ": wanted again before it was taken off the home screen; kept as it is");
            entry->removing = false;
            entry->unregister = false;
        }
        if (entry->id.empty()) entry->id = NewId(paths, registry, game.file);
        if (entry->id.empty()) {
            ++outcome.failed;
            continue;
        }
        if (!FollowGame(paths, registry, *entry, game, icon, pictures, outcome)) ++outcome.failed;
        // A background takes a while: what was chosen meanwhile does not wait for all of them.
        if (pictures.newer && pictures.newer()) {
            complete = false;
            break;
        }
    }
    if (complete) {
        for (Entry& entry : registry.entries) {
            if (stop()) return outcome;
            const bool listed = std::any_of(games.begin(), games.end(),
                                            [&](const Game& game) { return game.file == entry.file; });
            if (!listed && !entry.folder.empty() && !entry.removing) take_away(entry);
        }
    }
    // ShadowMountPlus: the tiles that are gone (or changed their look) come off the home screen,
    // and a scan finds the new ones. One that does not answer is asked again by the next call; it
    // finds new folders by itself in any case (it scans every 15 seconds while nothing stops it).
    const bool waiting = std::any_of(registry.entries.begin(), registry.entries.end(),
                                     [](const Entry& entry) { return entry.unregister; });
    if (post && (waiting || outcome.made != 0 || outcome.changed != 0) && !stop()) {
        outcome.asked = true;
        bool reached = true;
        for (Entry& entry : registry.entries) {
            if (!entry.unregister || !reached || stop()) continue;
            std::string reply;
            const int status = post("/api/v1/games/uninstall", "{\"title_id\":\"" + entry.id + "\"}", &reply);
            if (status != 200) Trace(entry.id + " not taken off: " + std::to_string(status) + " " + reply.substr(0, 200));
            if (status < 0) reached = false;
            // Done, or it has no such title (never registered, or already taken off). Busy (409) and
            // anything else is asked again next time.
            else if (status == 200 || status == 404) {
                entry.unregister = false;
                // Off the home screen: now its folder goes (before the scan, which would find it again).
                if (entry.removing) {
                    if (RemoveTile(paths, entry.folder)) {
                        entry.Forget();
                        entry.removing = false;
                    } else {
                        entry.unregister = true; // asked again, and the folder tried again, next time
                        ++outcome.failed;
                    }
                }
            }
        }
        if (reached && !stop()) {
            std::string reply;
            const int status = post("/api/v1/scan", "{}", &reply);
            reached = status > 0;
            reply.erase(std::remove(reply.begin(), reply.end(), ' '), reply.end());
            outcome.deferred = status == 200 && reply.find("\"scan_deferred\":true") != std::string::npos;
        }
        outcome.answered = reached;
    }
    if (!stop()) RenewCopies(paths, registry, pictures, stop);
    HandPending(paths, registry);
    Trace("sync end: " + std::to_string(outcome.made) + " made, " + std::to_string(outcome.changed) + " renewed, " +
          std::to_string(outcome.removed) + " removed, " + std::to_string(outcome.failed) + " failed");
    // A game that is gone and has nothing to remember leaves the list.
    if (complete)
        std::erase_if(registry.entries, [&](const Entry& entry) {
            return entry.folder.empty() && !entry.unregister && entry.choice == Choice::follow &&
                   std::none_of(games.begin(), games.end(), [&](const Game& game) { return game.file == entry.file; });
        });
    return outcome;
}

} // namespace Eden::HomeTiles
