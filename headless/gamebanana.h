// SPDX-License-Identifier: GPL-3.0-or-later
// GameBanana's public API (no key) as the mods browser uses it: the addresses, its answers read,
// which of its games a title is, and whether a file may be installed. Everything it sends is
// untrusted: types are checked, texts made plain and cut, and only its own hosts are followed.
#pragma once
#include "mod_links.h"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace Eden::Gamebanana {
using Json = nlohmann::json;

inline constexpr const char* kApi = "https://gamebanana.com/apiv11";
inline constexpr const char* kImages = "https://images.gamebanana.com/";
inline constexpr const char* kDownloads = "https://gamebanana.com/dl/";
inline constexpr std::size_t kMaxAnswer = 4u << 20; // a list or a mod's page
inline constexpr std::size_t kMaxPicture = 6u << 20;
inline constexpr std::uint64_t kMaxArchive = 1ull << 30; // the largest popular file is 373 MB
inline constexpr int kPerPage = 15;

// ---- the games whose pages are known ----
struct Known {
    std::uint64_t title_id; // 0: told by its name alone
    const char* name;
    std::uint64_t game;
};
inline constexpr Known kKnown[] = {
    {0x0400C3F00006E000ull, "Mario Kart World", 22152},
    {0x0400486024DEC000ull, "The Legend of Zelda: Ocarina of Time", 26242},
    {0, "Donkey Kong Bananza", 23092},
    {0x04008E001F098000ull, "Nintendo Switch Sports Resort", 26399},
    {0x0100D2F00D5C0000ull, "Nintendo Switch Sports", 15737},
    {0x0100000000010000ull, "Super Mario Odyssey", 6376},
    {0x0100F2C0115B6000ull, "The Legend of Zelda: Tears of the Kingdom", 7617},
    {0x01007EF00011E000ull, "The Legend of Zelda: Breath of the Wild", 6386},
    {0x0100152000022000ull, "Mario Kart 8 Deluxe", 6507},
    {0x0100C2500FC20000ull, "Splatoon 3", 15056},
    {0x0100965017338000ull, "Super Mario Party Jamboree", 20512},
    {0x01006FE013472000ull, "Mario Party Superstars", 14332},
    {0x010015100B514000ull, "Super Mario Bros. Wonder", 18604},
};

// A game's name for comparing: its letters and digits, lower case.
inline std::string Plain(std::string_view name) {
    std::string out;
    for (const char c : name)
        if (static_cast<unsigned char>(c) < 0x80 && std::isalnum(static_cast<unsigned char>(c)))
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
inline std::uint64_t KnownGame(std::uint64_t title_id, std::string_view name) {
    for (const Known& known : kKnown)
        if (title_id != 0 && known.title_id == title_id) return known.game;
    for (const Known& known : kKnown)
        if (known.title_id == 0 && Plain(known.name) == Plain(name)) return known.game;
    return 0;
}

inline std::string Escape(std::string_view text) {
    static const char digits[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_') out += static_cast<char>(c);
        else out += {'%', digits[c >> 4], digits[c & 15]};
    }
    return out;
}

// The orders offered, of those Mod/ListFilterConfig lists.
enum class Sort { most_downloaded, most_liked, most_viewed, newest, latest_updated, by_name };
inline constexpr int kSorts = 6;
inline const char* SortKey(Sort sort) {
    switch (sort) {
    case Sort::most_liked: return "Generic_MostLiked";
    case Sort::most_viewed: return "Generic_MostViewed";
    case Sort::newest: return "Generic_Newest";
    case Sort::latest_updated: return "Generic_LatestModified"; // (LatestUpdated leaves most mods out)
    case Sort::by_name: return "Generic_Alphabetically";
    default: return "Generic_MostDownloaded";
    }
}
// What a list is asked with besides its order. category 0: any.
struct ListFilter {
    std::string name; // in the mod's name
    std::uint64_t category = 0;
    bool featured = false;
};

inline std::string SearchUrl(std::string_view name) {
    std::string plain; // without the trade marks titles carry
    for (const char c : name)
        if (static_cast<unsigned char>(c) < 0x80) plain += c;
    return std::string{kApi} + "/Util/Game/NameMatch?_sName=" + Escape(plain) + "&_nPerpage=5";
}
inline std::string ListUrl(std::uint64_t game, Sort sort, int page, const ListFilter& filter = {}) {
    std::string url = std::string{kApi} + "/Mod/Index?_nPerpage=" + std::to_string(kPerPage) +
                      "&_nPage=" + std::to_string(std::max(1, page)) + "&_sSort=" + SortKey(sort) +
                      "&_aFilters%5BGeneric_Game%5D=" + std::to_string(game);
    if (filter.name.size() >= 2) url += "&_aFilters%5BGeneric_Name%5D=contains%2C" + Escape(filter.name);
    if (filter.category != 0) url += "&_aFilters%5BGeneric_Category%5D=" + std::to_string(filter.category);
    if (filter.featured) url += "&_aFilters%5BGeneric_WasFeatured%5D=true";
    return url;
}
// A game's page: its mods' categories with their counts.
inline std::string GameUrl(std::uint64_t game) { return std::string{kApi} + "/Game/" + std::to_string(game) + "/ProfilePage"; }
inline std::string ModUrl(std::uint64_t mod) { return std::string{kApi} + "/Mod/" + std::to_string(mod) + "/ProfilePage"; }

// ---- reading answers ----
inline const Json* Member(const Json& object, const char* key) {
    if (!object.is_object()) return nullptr;
    const auto found = object.find(key);
    return found == object.end() ? nullptr : &*found;
}
// At most `size` bytes of UTF-8, cut between characters.
inline std::string Cut(std::string text, std::size_t size) {
    if (text.size() > size) {
        while (size > 0 && (static_cast<unsigned char>(text[size]) & 0xC0) == 0x80) --size;
        text.resize(size);
    }
    return text;
}
// A text member on one line, without control characters.
inline std::string Text(const Json& object, const char* key, std::size_t most = 200) {
    const Json* value = Member(object, key);
    if (!value || !value->is_string()) return {};
    std::string text = value->get<std::string>();
    for (char& c : text)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) c = ' ';
    return Cut(std::move(text), most);
}
inline std::uint64_t Number(const Json& object, const char* key) {
    const Json* value = Member(object, key);
    return value && value->is_number_unsigned() ? value->get<std::uint64_t>() : 0;
}
inline bool Flag(const Json& object, const char* key) {
    const Json* value = Member(object, key);
    return value && value->is_boolean() && value->get<bool>();
}
inline const Json* Array(const Json& object, const char* key) {
    const Json* value = Member(object, key);
    return value && value->is_array() ? value : nullptr;
}

// A mod's root category, which its own page does not name.
inline std::string RootUrl(std::uint64_t mod) {
    return std::string{kApi} + "/Mod/" + std::to_string(mod) + "?_csvProperties=_idRow,_aRootCategory";
}
inline std::uint64_t ParseRoot(std::string_view body) {
    const Json json = Json::parse(body.begin(), body.end(), nullptr, false);
    const Json* category = Member(json, "_aRootCategory");
    return category ? Number(*category, "_idRow") : 0;
}

struct Game {
    std::uint64_t id = 0;
    std::string name;
};
inline bool ParseSearch(std::string_view body, std::vector<Game>* games) {
    const Json json = Json::parse(body.begin(), body.end(), nullptr, false);
    const Json* records = Array(json, "_aRecords");
    if (!records) return false;
    for (const Json& record : *records) {
        Game game{Number(record, "_idRow"), Text(record, "_sName")};
        if (game.id != 0 && !game.name.empty() && games->size() < 8) games->push_back(std::move(game));
    }
    return true;
}
// The one game of a search that is plainly the title's, or 0: the player picks then. Switch 2
// titles (IDs from 04) take the "(Switch 2)" page, the others the "(Switch)" one or a bare name.
inline std::uint64_t ExactGame(const std::vector<Game>& games, std::uint64_t title_id, std::string_view name) {
    const bool second = (title_id >> 56) == 0x04;
    const std::string wanted = Plain(name), suffixed = wanted + (second ? "switch2" : "switch");
    if (wanted.empty()) return 0;
    std::uint64_t exact = 0, bare = 0;
    for (const Game& game : games) {
        if (Plain(game.name) == suffixed) exact = game.id;
        if (Plain(game.name) == wanted) bare = game.id;
    }
    if (exact != 0) return exact;
    // A bare name can be an older console's page: a Switch 2 title takes it only when alone.
    return !second || games.size() == 1 ? bare : 0;
}

// A picture: the address of a list's small one and a page's larger one.
struct Picture {
    std::string small, large;
};
inline bool PlainFileName(std::string_view name) {
    return !name.empty() && name.size() <= 128 && name.find("..") == std::string_view::npos &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) {
               return std::isalnum(c) != 0 || c == '.' || c == '_' || c == '-';
           });
}
inline std::vector<Picture> Pictures(const Json& record) {
    std::vector<Picture> pictures;
    const Json* media = Member(record, "_aPreviewMedia");
    const Json* images = media ? Array(*media, "_aImages") : nullptr;
    if (!images) return pictures;
    for (const Json& image : *images) {
        const std::string base = Text(image, "_sBaseUrl", 300);
        if (!base.starts_with(kImages) || base.find("..") != std::string::npos) continue;
        const std::string whole = Text(image, "_sFile");
        std::string small = Text(image, "_sFile220"), large = Text(image, "_sFile530");
        if (small.empty()) small = whole;
        if (large.empty()) large = whole;
        if (!PlainFileName(small) || !PlainFileName(large)) continue;
        pictures.push_back({base + "/" + small, base + "/" + large});
        if (pictures.size() == 8) break;
    }
    return pictures;
}

struct Mod {
    std::uint64_t id = 0;
    std::string name, author, version;
    std::uint64_t downloads = 0;
    bool rated = false; // has content ratings: hidden unless asked for
    bool obsolete = false;
    Picture picture; // the first one; empty: none
    std::uint64_t category = 0; // its root category
    bool featured = false;
    bool has_files = false; // it has a file on the site
    std::uint64_t likes = 0, views = 0, added = 0, modified = 0;
};
// The number an address ends in ("https://gamebanana.com/mods/cats/38107").
inline std::uint64_t LastNumber(std::string_view url) {
    std::uint64_t number = 0, scale = 1;
    for (std::size_t i = url.size(); i > 0 && url[i - 1] >= '0' && url[i - 1] <= '9' && scale < 1000000000000ull; --i) {
        number += static_cast<std::uint64_t>(url[i - 1] - '0') * scale;
        scale *= 10;
    }
    return number;
}
inline Mod ReadMod(const Json& record) {
    Mod mod;
    mod.id = Number(record, "_idRow");
    mod.name = Text(record, "_sName", 120);
    if (const Json* submitter = Member(record, "_aSubmitter")) mod.author = Text(*submitter, "_sName", 60);
    mod.version = Text(record, "_sVersion", 32);
    mod.downloads = Number(record, "_nDownloadCount");
    const Json* ratings = Member(record, "_aContentRatings");
    mod.rated = Flag(record, "_bHasContentRatings") || (ratings && !ratings->empty());
    mod.obsolete = Flag(record, "_bIsObsolete");
    mod.featured = Flag(record, "_bWasFeatured");
    mod.has_files = Flag(record, "_bHasFiles");
    mod.likes = Number(record, "_nLikeCount");
    mod.views = Number(record, "_nViewCount");
    mod.added = Number(record, "_tsDateAdded");
    mod.modified = Number(record, "_tsDateModified");
    if (const Json* featurings = Member(record, "_aFeaturings"); featurings && !featurings->empty()) mod.featured = true;
    if (const Json* files = Array(record, "_aFiles"); files && !files->empty()) mod.has_files = true;
    for (const char* key : {"_aSuperCategory", "_aCategory"}) // (a mod's own page names these, not the root)
        if (const Json* category = Member(record, key); category && mod.category == 0)
            mod.category = Number(*category, "_idRow");
    if (const Json* category = Member(record, "_aRootCategory")) mod.category = LastNumber(Text(*category, "_sProfileUrl", 300));
    if (const std::vector<Picture> pictures = Pictures(record); !pictures.empty()) mod.picture = pictures.front();
    return mod;
}

struct List {
    std::vector<Mod> mods;
    std::uint64_t total = 0; // across all pages
};
inline bool ParseList(std::string_view body, List* list) {
    const Json json = Json::parse(body.begin(), body.end(), nullptr, false);
    const Json* records = Array(json, "_aRecords");
    if (!records) return false;
    if (const Json* metadata = Member(json, "_aMetadata")) list->total = Number(*metadata, "_nRecordCount");
    for (const Json& record : *records) {
        Mod mod = ReadMod(record);
        if (mod.id != 0 && !mod.name.empty() && list->mods.size() < 2 * kPerPage) list->mods.push_back(std::move(mod));
    }
    return true;
}

struct Category {
    std::uint64_t id = 0, count = 0;
    std::string name;
};
inline bool ParseCategories(std::string_view body, std::vector<Category>* categories) {
    const Json json = Json::parse(body.begin(), body.end(), nullptr, false);
    if (!json.is_object() || Number(json, "_idRow") == 0) return false;
    if (const Json* list = Array(json, "_aModRootCategories"))
        for (const Json& entry : *list) {
            Category category{Number(entry, "_idRow"), Number(entry, "_nItemCount"), Text(entry, "_sName", 40)};
            if (category.id != 0 && !category.name.empty() && categories->size() < 24)
                categories->push_back(std::move(category));
        }
    return true;
}

// ---- which game version a file says it is for ----
// Only words a file's author wrote, so a hint: shown as "says it is for ...". The patches and
// cheats inside an archive name the builds for certain (mod_install.h).
struct Numbered {
    std::size_t begin = 0, end = 0; // in the text
    bool three = false;             // a.b.c
    bool cued = false;              // after "for", "game" or "update", or in brackets
    bool v = false;                 // written "v1.2.3"
    std::string text;               // without the v
};
inline std::vector<Numbered> VersionsIn(std::string_view text) {
    std::vector<Numbered> found;
    const auto digit = [&](std::size_t i) { return i < text.size() && text[i] >= '0' && text[i] <= '9'; };
    for (std::size_t i = 0; i < text.size() && found.size() < 16; ++i) {
        if (!digit(i) || (i > 0 && (digit(i - 1) || text[i - 1] == '.'))) continue;
        std::size_t end = i;
        int parts = 1;
        while (digit(end)) ++end;
        while (parts < 3 && end < text.size() && text[end] == '.' && digit(end + 1)) {
            ++end;
            while (digit(end)) ++end;
            ++parts;
        }
        if (parts < 2) continue;
        Numbered one{i, end, parts == 3, false, false, std::string(text.substr(i, end - i))};
        std::size_t before = i;
        if (before > 0 && (text[before - 1] == 'v' || text[before - 1] == 'V')) {
            one.v = true;
            --before;
        }
        while (before > 0 && text[before - 1] == ' ') --before;
        std::string word;
        for (std::size_t k = before; k > 0 && std::isalpha(static_cast<unsigned char>(text[k - 1])) && word.size() < 8; --k)
            word.insert(word.begin(), static_cast<char>(std::tolower(static_cast<unsigned char>(text[k - 1]))));
        const bool bracket = before > 0 && (text[before - 1] == '[' || text[before - 1] == '(');
        one.cued = word == "for" || word == "game" || word == "update" || (bracket && parts == 3);
        found.push_back(std::move(one));
        i = end - 1;
    }
    return found;
}
// "1.1.1", "3.0.0 to 4.0.1", "1.0.0, 1.1.1"; "" when the text names none.
inline std::string HintIn(std::string_view text, bool bare) {
    const std::vector<Numbered> all = VersionsIn(text);
    std::string hint;
    const auto add = [&hint](const std::string& part) {
        if (hint.find(part) == std::string::npos && hint.size() < 60) hint += (hint.empty() ? "" : ", ") + part;
    };
    std::vector<bool> used(all.size(), false);
    for (std::size_t i = 0; i + 1 < all.size(); ++i) {
        std::string between;
        for (const char c : text.substr(all[i].end, all[i + 1].begin - all[i].end))
            if (c != ' ' && c != 'v' && c != 'V') between += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if ((between == "to" || between == "-" || between == "~") && (all[i].three || all[i].cued) &&
            (all[i + 1].three || all[i].cued)) {
            add(all[i].text + " to " + all[i + 1].text);
            used[i] = used[i + 1] = true;
        }
    }
    for (std::size_t i = 0; i < all.size(); ++i)
        if (!used[i] && all[i].cued) add(all[i].text);
    if (hint.empty() && bare)
        for (std::size_t i = 0; i < all.size(); ++i)
            if (all[i].three && !all[i].v) add(all[i].text);
    return hint;
}
// The file's name counts only what is clearly said there; its description also a bare a.b.c.
inline std::string Hint(std::string_view name, std::string_view description) {
    const std::string said = HintIn(description, false), named = HintIn(name, false);
    if (!said.empty()) return said;
    if (!named.empty()) return named;
    return HintIn(description, true);
}
inline std::uint64_t VersionValue(std::string_view text) {
    std::uint64_t value = 0, part = 0;
    int parts = 0;
    for (const char c : text) {
        if (c >= '0' && c <= '9') part = std::min<std::uint64_t>(part * 10 + static_cast<std::uint64_t>(c - '0'), 99999);
        else if (c == '.') {
            value = value * 100000 + part;
            part = 0;
            ++parts;
        }
    }
    value = value * 100000 + part;
    for (; parts < 2; ++parts) value *= 100000;
    return value;
}
inline bool HintCovers(std::string_view hint, std::string_view version) {
    if (hint.empty() || version.empty()) return false;
    const std::uint64_t wanted = VersionValue(version);
    for (std::size_t start = 0; start < hint.size();) {
        const std::size_t end = std::min(hint.find(", ", start), hint.size());
        const std::string_view part = hint.substr(start, end - start);
        if (const std::size_t to = part.find(" to "); to != std::string_view::npos) {
            if (wanted >= VersionValue(part.substr(0, to)) && wanted <= VersionValue(part.substr(to + 4))) return true;
        } else if (wanted == VersionValue(part)) {
            return true;
        }
        start = end + 2;
    }
    return false;
}

// HTML as plain text: tags out, breaks and list items kept, entities read, at most `most` bytes.
inline std::string PlainText(std::string_view html, std::size_t most = 24000) {
    std::string out;
    const auto newline = [&] {
        while (!out.empty() && out.back() == ' ') out.pop_back();
        if (!out.empty() && out.back() != '\n') out += '\n';
    };
    for (std::size_t i = 0; i < html.size() && out.size() < most; ++i) {
        const char c = html[i];
        if (c == '<') {
            const std::size_t end = html.find('>', i);
            if (end == std::string_view::npos) break;
            std::string tag;
            for (std::size_t t = i + 1; t < end && tag.size() < 8; ++t) {
                const auto letter = static_cast<unsigned char>(html[t]);
                if (std::isalnum(letter)) tag += static_cast<char>(std::tolower(letter));
                else if (!(letter == '/' && tag.empty())) break;
            }
            const bool closing = i + 1 < html.size() && html[i + 1] == '/';
            i = end;
            if (!closing && (tag == "script" || tag == "style")) {
                const std::size_t close = html.find("</" + tag, end);
                if (close == std::string_view::npos) break;
                i = html.find('>', close);
                if (i == std::string_view::npos) break;
            } else if (tag == "br" || tag == "p" || tag == "div" || tag == "ul" || tag == "ol" || tag == "tr" ||
                       (tag.size() == 2 && tag[0] == 'h')) {
                newline();
            } else if (tag == "li" && !closing) {
                newline();
                out += "- ";
            }
        } else if (c == '&') {
            const std::size_t end = html.find(';', i);
            if (end == std::string_view::npos || end - i > 9) {
                out += '&';
                continue;
            }
            const std::string_view name = html.substr(i + 1, end - i - 1);
            i = end;
            if (name == "amp") out += '&';
            else if (name == "lt") out += '<';
            else if (name == "gt") out += '>';
            else if (name == "quot") out += '"';
            else if (name == "apos" || name == "#39") out += '\'';
            else if (name.size() > 1 && name[0] == '#') {
                std::uint32_t code = 0;
                for (const char digit : name.substr(1))
                    if (digit >= '0' && digit <= '9' && code < 0x110000) code = code * 10 + (digit - '0');
                if (code >= 32 && code < 127) out += static_cast<char>(code);
                else out += ' ';
            } else if (!out.empty() && out.back() != ' ' && out.back() != '\n') {
                out += ' '; // &nbsp; and the rest
            }
        } else if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7F) {
            if (!out.empty() && out.back() != ' ' && out.back() != '\n') out += ' ';
        } else {
            out += c;
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    return Cut(std::move(out), most);
}

struct File {
    std::uint64_t id = 0, size = 0, downloads = 0, added = 0;
    std::string name, url, md5;
    bool checked = false; // GameBanana's analysis says ok and its virus scan clean
    bool archived = false;
    std::string version; // the release's, as its author wrote it
    std::string hint;    // the game versions it says it is for; empty: none said
};
enum class Refusal { none, unchecked, too_large, not_zip };
inline Refusal Refused(const File& file) {
    const std::size_t dot = file.name.find_last_of('.');
    std::string extension = dot == std::string::npos ? std::string{} : file.name.substr(dot);
    for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (!file.checked || file.md5.size() != 32 || !file.url.starts_with(kDownloads)) return Refusal::unchecked;
    if (file.size == 0 || file.size > kMaxArchive) return Refusal::too_large;
    return extension == ".zip" || extension == ".7z" || extension == ".rar" ? Refusal::none : Refusal::not_zip;
}

struct Page {
    Mod mod;
    std::string text; // the description, plain
    std::vector<ModLinks::Link> links;
    std::vector<Picture> pictures;
    std::vector<File> files; // the current ones, then the archived (older) ones
};
inline bool ParsePage(std::string_view body, Page* page) {
    const Json json = Json::parse(body.begin(), body.end(), nullptr, false);
    if (!json.is_object() || Number(json, "_idRow") == 0) return false;
    if (Flag(json, "_bIsTrashed") || Flag(json, "_bIsWithheld") || Flag(json, "_bIsPrivate")) return false;
    page->mod = ReadMod(json);
    page->pictures = Pictures(json);
    const Json* text = Member(json, "_sText");
    if (text && text->is_string()) page->text = PlainText(text->get_ref<const std::string&>());
    if (page->text.empty()) page->text = Text(json, "_sDescription", 500);
    // Other places it can be had from (mod_links.h): the site's own list of them, and the
    // addresses in its words.
    page->links.clear();
    if (const Json* others = Array(json, "_aAlternateFileSources"))
        for (const Json& other : *others)
            if (other.is_object()) ModLinks::Add(page->links, Text(other, "url", 2000), Text(other, "description", 200));
    if (text && text->is_string()) ModLinks::Collect(text->get_ref<const std::string&>(), page->links);
    ModLinks::Order(page->links);
    if (const Json* files = Array(json, "_aFiles"))
        for (const Json& entry : *files) {
            File file;
            file.id = Number(entry, "_idRow");
            file.name = Text(entry, "_sFile", 128);
            file.size = Number(entry, "_nFilesize");
            file.downloads = Number(entry, "_nDownloadCount");
            file.added = Number(entry, "_tsDateAdded");
            file.url = Text(entry, "_sDownloadUrl", 300);
            file.md5 = Text(entry, "_sMd5Checksum", 32);
            for (char& c : file.md5) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            file.checked = Text(entry, "_sAnalysisResult") == "ok" && Text(entry, "_sAvResult") == "clean";
            file.archived = Flag(entry, "_bIsArchived");
            file.version = Text(entry, "_sVersion", 32);
            file.hint = Hint(file.name, Text(entry, "_sDescription", 300));
            if (file.id != 0 && !file.name.empty() && page->files.size() < 40) page->files.push_back(std::move(file));
        }
    std::stable_sort(page->files.begin(), page->files.end(), [](const File& a, const File& b) {
        return a.archived != b.archived ? b.archived : a.added > b.added;
    });
    return true;
}

// Whether there is a newer release of what was installed for the same game version: a current
// file that says the same about versions (or also nothing) and came later. A newer file for
// another game version is not an update.
inline bool Newer(const Page& page, std::uint64_t file, std::uint64_t added, std::string_view hint) {
    for (const File& now : page.files)
        if (now.id == file) added = std::max(added, now.added);
    return added != 0 && std::any_of(page.files.begin(), page.files.end(), [&](const File& now) {
        return !now.archived && now.id != file && now.hint == hint && now.added > added;
    });
}

// ---- the game the player picked for a title, kept: {"<title ID>": <game>} ----
inline Json ReadChoices(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    Json json = Json::parse(text, nullptr, false);
    return json.is_object() ? json : Json::object();
}
inline std::uint64_t Chosen(const std::string& path, const std::string& title) {
    return Number(ReadChoices(path), title.c_str());
}
// game 0 forgets the choice.
inline bool Choose(const std::string& path, const std::string& title, std::uint64_t game) {
    Json json = ReadChoices(path);
    if (game == 0) json.erase(title);
    else json[title] = game;
    const std::string staged = path + ".new", text = json.dump(2);
    std::FILE* out = std::fopen(staged.c_str(), "wb");
    if (!out) return false;
    bool ok = std::fwrite(text.data(), 1, text.size(), out) == text.size();
    ok = std::fclose(out) == 0 && ok;
    ok = ok && std::rename(staged.c_str(), path.c_str()) == 0;
    if (!ok) (void)std::remove(staged.c_str());
    return ok;
}
} // namespace Eden::Gamebanana
