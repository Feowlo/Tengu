// SPDX-License-Identifier: GPL-3.0-or-later
// Nexus Mods (nexusmods.com) for the mods browser: a game's mods, their pictures and their files, from the site's public
// interface (https://graphql.nexusmods.com), which needs no account and no key for this. The files themselves it gives
// only to who is signed in: the player's phone fetches them (eglantineps5/phone_file.h).
//
// What it tells is put into the same shapes as GameBanana's (gamebanana.h). A mod's number here holds the site's number of
// the game and of the mod, and a mark no GameBanana number has. A question is written as an address of our own
// ("nexus:list:..."), so that the browser keeps and repeats it as any other; Body makes what is sent of it.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

#include "gamebanana.h"

namespace Eden::Nexus {
using Gamebanana::Json;

inline constexpr const char* kApi = "https://api.nexusmods.com/v2/graphql";
inline constexpr const char* kPictures = "https://staticdelivery.nexusmods.com/";
inline constexpr const char* kName = "Nexus Mods";
inline constexpr std::uint64_t kMark = 1ull << 62;

inline bool Is(std::uint64_t id) { return (id & kMark) != 0; }
inline std::uint64_t Id(std::uint64_t game, std::uint64_t mod) {
    return game == 0 || mod == 0 || game >> 28 != 0 || mod >> 32 != 0 ? 0 : kMark | game << 32 | mod;
}
inline std::uint64_t GameOf(std::uint64_t id) { return id >> 32 & 0x0FFFFFFF; }
inline std::uint64_t ModOf(std::uint64_t id) { return id & 0xFFFFFFFF; }

inline bool PlainDomain(std::string_view name) {
    return !name.empty() && name.size() <= 80 && std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return std::isdigit(c) != 0 || (c >= 'a' && c <= 'z');
    });
}

// ---- questions ----
inline bool Question(std::string_view url) { return url.starts_with("nexus:"); }
inline std::string GameUrl(std::string_view name) { return "nexus:game:" + std::string(name); }
inline std::string ModUrl(std::uint64_t id) { return "nexus:mod:" + std::to_string(GameOf(id)) + ":" + std::to_string(ModOf(id)); }
inline std::string ListUrl(const std::string& domain, Gamebanana::Sort sort, int page, const std::string& name) {
    return "nexus:list:" + domain + ":" + std::to_string(static_cast<int>(sort)) + ":" + std::to_string(page) + ":" + name;
}
// The page a file is downloaded from, by who is signed in.
inline std::string FileUrl(const std::string& domain, std::uint64_t id, std::uint64_t file) {
    return "https://www.nexusmods.com/" + domain + "/mods/" + std::to_string(ModOf(id)) + "?tab=files" +
           (file != 0 ? "&file_id=" + std::to_string(file) : std::string{});
}

// A game's name as it is looked for: without the console's edition, signs, and what stands before a colon (the site's
// search wants the words exactly as it has them).
inline std::string SearchWords(std::string name) {
    for (const char* edition : {"Nintendo Switch 2 Edition", "Switch 2 Edition"})
        if (const std::size_t at = name.find(edition); at != std::string::npos) name.resize(at);
    if (const std::size_t colon = name.rfind(": "); colon != std::string::npos && name.size() - colon > 6) name.erase(0, colon + 2);
    std::string words;
    for (const char c : name) {
        const bool plain = static_cast<unsigned char>(c) < 0x80 && (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '.' || c == '\'' || c == '-');
        if (c == ' ' && (words.empty() || words.back() == ' ')) continue;
        if (plain) words += c;
        else if (!words.empty() && static_cast<unsigned char>(c) >= 0x80 && words.back() != ' ') words += ' ';
    }
    while (!words.empty() && (words.back() == ' ' || words.back() == '-')) words.pop_back();
    return words;
}

inline std::string Body(std::string_view url) {
    std::vector<std::string> part;
    std::string rest(url.substr(6));
    const std::size_t most = rest.starts_with("list:") ? 5 : rest.starts_with("mod:") ? 3 : 2; // (a name may hold a colon)
    while (part.size() + 1 < most) {
        const std::size_t at = rest.find(':');
        if (at == std::string::npos) return {};
        part.push_back(rest.substr(0, at));
        rest.erase(0, at + 1);
    }
    part.push_back(rest);
    static constexpr const char* kFields =
        "modId name summary version author uploader{name} downloads endorsements createdAt updatedAt pictureUrl thumbnailUrl "
        "adultContent status game{id domainName}";
    Json json;
    if (part[0] == "game") {
        json["query"] = "query($n:String!){games(filter:{name:[{value:$n,op:WILDCARD}]},count:20){nodes{id name domainName}}}";
        json["variables"]["n"] = part[1];
    } else if (part[0] == "list") {
        static constexpr const char* kSort[] = {"downloads", "endorsements", "downloads", "createdAt", "updatedAt", "name"};
        using Gamebanana::Sort;
        const auto sort = static_cast<Sort>(std::atoi(part[2].c_str()));
        const int by = sort == Sort::most_liked ? 1 : sort == Sort::most_viewed ? 2 : sort == Sort::newest ? 3
                       : sort == Sort::latest_updated ? 4 : sort == Sort::by_name ? 5 : 0;
        const bool named = !part[4].empty();
        json["query"] = std::string{"query($d:String!,$o:Int!,$c:Int!"} + (named ? ",$n:String!" : "") +
                        "){mods(filter:{gameDomainName:[{value:$d,op:EQUALS}]" + (named ? ",name:[{value:$n,op:WILDCARD}]" : "") +
                        "},sort:[{" + kSort[by] + ":{direction:" + (by == 5 ? "ASC" : "DESC") + "}}],offset:$o,count:$c){totalCount nodes{" +
                        kFields + "}}}";
        json["variables"]["d"] = part[1];
        json["variables"]["c"] = Gamebanana::kPerPage;
        json["variables"]["o"] = (std::max(1, std::atoi(part[3].c_str())) - 1) * Gamebanana::kPerPage;
        if (named) json["variables"]["n"] = part[4];
    } else if (part[0] == "mod") {
        json["query"] = std::string{"query($g:ID!,$m:ID!){mod(modId:$m,gameId:$g){description "} + kFields +
                        "} modFiles(modId:$m,gameId:$g){fileId name uri version category date sizeInBytes totalDownloads description scannedV2}}";
        json["variables"]["g"] = part[1];
        json["variables"]["m"] = part[2];
    } else {
        return {};
    }
    return json.dump(-1, ' ', false, Json::error_handler_t::replace);
}

// ---- answers ----
// A number, whether it is written as one or as text.
inline std::uint64_t Number(const Json& object, const char* key) {
    if (const std::uint64_t number = Gamebanana::Number(object, key); number != 0) return number;
    const std::string text = Gamebanana::Text(object, key, 20);
    return !text.empty() && text.find_first_not_of("0123456789") == std::string::npos ? std::strtoull(text.c_str(), nullptr, 10) : 0;
}
// "2024-05-09T14:20:19Z" as seconds.
inline std::uint64_t Time(const std::string& text) {
    int y = 0, m = 0, d = 0, h = 0, min = 0, s = 0;
    if (std::sscanf(text.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &m, &d, &h, &min, &s) != 6 || y < 1970 || m < 1 || m > 12) return 0;
    y -= m <= 2;
    const int era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const long long days = era * 146097ll + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    return static_cast<std::uint64_t>(days * 86400 + h * 3600 + min * 60 + s);
}

inline const Json* Data(const Json& json, const char* key) {
    const Json* data = Gamebanana::Member(json, "data");
    return data ? Gamebanana::Member(*data, key) : nullptr;
}

struct Game {
    std::uint64_t id = 0;
    std::string domain;
};
// The game of that name; id 0: the site has none.
inline bool ParseGame(std::string_view body, std::string_view name, Game* game) {
    const Json json = Json::parse(body.begin(), body.end(), nullptr, false);
    const Json* games = Data(json, "games");
    const Json* nodes = games ? Gamebanana::Array(*games, "nodes") : nullptr;
    if (!nodes) return false;
    std::string whole(name);
    for (const char* edition : {"Nintendo Switch 2 Edition", "Switch 2 Edition"})
        if (const std::size_t at = whole.find(edition); at != std::string::npos) whole.resize(at);
    const std::string wanted = Gamebanana::Plain(whole);
    for (const Json& each : *nodes) {
        const std::string domain = Gamebanana::Text(each, "domainName", 80);
        if (!wanted.empty() && Gamebanana::Plain(Gamebanana::Text(each, "name", 200)) == wanted && PlainDomain(domain)) *game = {Number(each, "id"), domain};
    }
    return true;
}

inline Gamebanana::Mod ReadMod(const Json& record, std::string* domain = nullptr) {
    Gamebanana::Mod mod;
    const Json* game = Gamebanana::Member(record, "game");
    if (!game || Gamebanana::Text(record, "status", 40) != "published") return mod;
    const std::string where = Gamebanana::Text(*game, "domainName", 80);
    if (!PlainDomain(where)) return mod;
    if (domain) *domain = where;
    mod.id = Id(Number(*game, "id"), Number(record, "modId"));
    mod.name = Gamebanana::Text(record, "name", 120);
    mod.author = Gamebanana::Text(record, "author", 60);
    if (const Json* uploader = Gamebanana::Member(record, "uploader"); uploader && mod.author.empty())
        mod.author = Gamebanana::Text(*uploader, "name", 60);
    mod.version = Gamebanana::Text(record, "version", 32);
    mod.downloads = Number(record, "downloads");
    mod.views = mod.downloads; // (it does not tell how often a page was seen)
    mod.likes = Number(record, "endorsements");
    mod.added = Time(Gamebanana::Text(record, "createdAt", 40));
    mod.modified = Time(Gamebanana::Text(record, "updatedAt", 40));
    mod.rated = Gamebanana::Flag(record, "adultContent");
    mod.has_files = true;
    const auto picture = [&](const char* key) {
        std::string url = Gamebanana::Text(record, key, 400);
        return url.starts_with(kPictures) && url.find("..") == std::string::npos ? url : std::string{};
    };
    mod.picture = {picture("thumbnailUrl"), picture("pictureUrl")};
    if (mod.picture.small.empty()) mod.picture.small = mod.picture.large;
    return mod;
}

inline bool ParseList(std::string_view body, Gamebanana::List* list) {
    const Json json = Json::parse(body.begin(), body.end(), nullptr, false);
    const Json* mods = Data(json, "mods");
    const Json* nodes = mods ? Gamebanana::Array(*mods, "nodes") : nullptr;
    if (!nodes) return false;
    list->total = Number(*mods, "totalCount");
    for (const Json& record : *nodes) {
        Gamebanana::Mod mod = ReadMod(record);
        if (mod.id != 0 && !mod.name.empty() && list->mods.size() < 2 * Gamebanana::kPerPage) list->mods.push_back(std::move(mod));
    }
    return true;
}

// The site's descriptions: HTML's line ends, and marks in square brackets. Pictures and films in them are left out.
inline std::string PlainText(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const std::size_t end = text[i] == '[' ? text.find(']', i) : std::string_view::npos;
        if (end == std::string_view::npos || end - i > 300) {
            out += text[i];
            continue;
        }
        std::string mark(text.substr(i + 1, end - i - 1));
        mark = ModLinks::Lower(mark.substr(0, mark.find_first_of("= ")));
        const bool closes = mark.starts_with('/');
        const std::string name = closes ? mark.substr(1) : mark;
        static constexpr const char* kMarks[] = {"b", "i", "u", "s", "url", "size", "color", "font", "center", "left", "right", "quote",
                                                 "code", "list", "*", "line", "heading", "spoiler", "img", "youtube", "email", "indent"};
        if (std::none_of(std::begin(kMarks), std::end(kMarks), [&](const char* known) { return name == known; })) {
            out += text[i];
            continue;
        }
        i = end;
        if (!closes && (name == "img" || name == "youtube")) {
            const std::size_t after = ModLinks::Lower(text.substr(end)).find("[/" + name + "]");
            if (after != std::string::npos) i = end + after + name.size() + 2;
        } else if (name == "*") {
            out += "<br>- ";
        } else if (name == "line" || name == "list" || name == "heading" || name == "quote") {
            out += "<br>";
        }
    }
    return Gamebanana::PlainText(out);
}

inline bool ParsePage(std::string_view body, Gamebanana::Page* page, std::string* domain = nullptr) {
    const Json json = Json::parse(body.begin(), body.end(), nullptr, false);
    const Json* mod = Data(json, "mod");
    if (!mod || !mod->is_object()) return false;
    std::string where;
    page->mod = ReadMod(*mod, &where);
    if (page->mod.id == 0) return false;
    if (domain) *domain = where;
    if (!page->mod.picture.large.empty()) page->pictures = {page->mod.picture};
    const std::string summary = PlainText(Gamebanana::Text(*mod, "summary", 1000));
    const Json* text = Gamebanana::Member(*mod, "description");
    if (text && text->is_string()) page->text = PlainText(text->get_ref<const std::string&>());
    if (page->text.empty()) page->text = summary;
    page->links.clear();
    page->files.clear();
    const Json* data = Gamebanana::Member(json, "data");
    if (const Json* files = data ? Gamebanana::Array(*data, "modFiles") : nullptr)
        for (const Json& entry : *files) {
            const std::string category = Gamebanana::Text(entry, "category", 40);
            if (category == "DELETED" || category == "REMOVED") continue;
            Gamebanana::File file;
            file.id = Number(entry, "fileId");
            file.name = Gamebanana::Text(entry, "uri", 200);
            if (file.name.empty()) file.name = Gamebanana::Text(entry, "name", 128);
            file.size = Number(entry, "sizeInBytes");
            file.downloads = Number(entry, "totalDownloads");
            file.added = Number(entry, "date");
            file.version = Gamebanana::Text(entry, "version", 32);
            file.checked = Gamebanana::Text(entry, "scannedV2", 40) == "VERIFIED";
            file.archived = category == "OLD_VERSION" || category == "ARCHIVED";
            file.hint = Gamebanana::Hint(Gamebanana::Text(entry, "name", 128), PlainText(Gamebanana::Text(entry, "description", 300)));
            if (file.id != 0 && !file.name.empty() && page->files.size() < 40) page->files.push_back(std::move(file));
        }
    std::stable_sort(page->files.begin(), page->files.end(), [](const Gamebanana::File& a, const Gamebanana::File& b) {
        return a.archived != b.archived ? b.archived : a.added > b.added;
    });
    return true;
}

// Whether a file of a page can be had: as gamebanana.h Refused, but the site's own mark for the scan.
inline Gamebanana::Refusal Refused(const Gamebanana::File& file) {
    using Gamebanana::Refusal;
    if (!file.checked) return Refusal::unchecked;
    if (file.size > Gamebanana::kMaxArchive) return Refusal::too_large;
    const std::string name = ModLinks::Lower(file.name);
    return name.ends_with(".zip") || name.ends_with(".7z") || name.ends_with(".rar") ? Refusal::none : Refusal::not_zip;
}
} // namespace Eden::Nexus
