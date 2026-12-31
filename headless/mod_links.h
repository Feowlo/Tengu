// SPDX-License-Identifier: GPL-3.0-or-later
// Where else a mod can be had: the links in its page's words, in the site's list of other places,
// and in the link files a download holds. Addresses only are read here; nothing is opened, run or
// fetched. A Mega link's part after '#' is its key: kept, never to be logged or saved.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace Eden::ModLinks {

// Likely first. other: no download (a profile, a chat invite, a video, a place to give money).
enum class Kind { direct, mega, mega_folder, file_page, web_page, other };

struct Link {
    std::string url;  // https, whole
    std::string host; // without "www."
    std::string label; // the link's words, else the file's name, else ""
    Kind kind = Kind::web_page;
};

inline constexpr std::size_t kMostLinks = 40;

inline std::string Lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// The file the address names at its end, when it is an archive or a piece of one.
inline std::string FileName(std::string_view url) {
    url = url.substr(0, url.find_first_of("?#"));
    const std::size_t slash = url.find_last_of('/');
    if (slash == std::string_view::npos || slash < 8) return {};
    std::string name(url.substr(slash + 1));
    const std::string lower = Lower(name);
    const std::size_t dot = lower.find_last_of('.');
    if (dot == std::string::npos) return {};
    const std::string extension = lower.substr(dot + 1);
    const bool piece = extension.size() == 3 && std::isdigit(static_cast<unsigned char>(extension[1])) &&
                       std::isdigit(static_cast<unsigned char>(extension[2])) &&
                       (extension[0] == 'z' || std::isdigit(static_cast<unsigned char>(extension[0])));
    return extension == "zip" || extension == "7z" || extension == "rar" || piece ? name : std::string{};
}

// Fills host and kind; false: not an address to show.
inline bool Classify(Link* link) {
    std::string& url = link->url;
    if (Lower(url.substr(0, 7)) == "http://") url = "https://" + url.substr(7); // only https is fetched
    if (url.size() < 12 || url.size() > 2000 || Lower(url.substr(0, 8)) != "https://") return false;
    for (const char c : url)
        if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7F || c == '"' || c == '<' || c == '>') return false;
    const std::size_t end = url.find_first_of("/?#", 8);
    std::string host = Lower(url.substr(8, end == std::string::npos ? std::string::npos : end - 8));
    if (host.find('@') != std::string::npos) return false; // a name before the host misleads
    if (host.starts_with("www.")) host.erase(0, 4);
    if (host.empty() || host.find('.') == std::string::npos) return false;
    link->host = host;
    const std::string path = end == std::string::npos ? std::string{} : url.substr(end);
    const std::string low = Lower(path);
    const auto on = [&](std::string_view domain) {
        return host == domain || (host.size() > domain.size() && host.ends_with(domain) &&
                                  host[host.size() - domain.size() - 1] == '.');
    };
    const auto any = [&](std::initializer_list<std::string_view> domains) {
        return std::any_of(domains.begin(), domains.end(), on);
    };
    // Pictures and the site's own furniture are no links at all.
    if (any({"images.gamebanana.com", "files.gamebanana.com", "i.imgur.com"})) return false;
    for (const char* picture : {".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg"})
        if (low.substr(0, low.find_first_of("?#")).ends_with(picture)) return false;
    if (any({"mega.nz", "mega.co.nz"}))
        link->kind = low.starts_with("/folder/") || low.starts_with("/#f!") ? Kind::mega_folder : Kind::mega;
    else if ((on("github.com") && low.find("/releases/download/") != std::string::npos) ||
             (on("gamebanana.com") && (low.starts_with("/dl/") || low.starts_with("/mmdl/"))) || !FileName(url).empty())
        link->kind = Kind::direct;
    else if (any({"mediafire.com", "drive.google.com", "dropbox.com", "gofile.io", "1fichier.com", "pixeldrain.com",
                  "onedrive.live.com", "1drv.ms", "sharemods.com", "modsfire.com", "workupload.com",
                  "uploadhaven.com", "terabox.com", "catbox.moe"}) ||
             (on("github.com") && low.find("/releases") != std::string::npos))
        link->kind = Kind::file_page;
    else if (any({"youtube.com", "youtu.be", "discord.gg", "discord.com", "discordapp.com", "twitter.com", "x.com",
                  "patreon.com", "paypal.com", "paypal.me", "ko-fi.com", "buymeacoffee.com", "instagram.com",
                  "tiktok.com", "twitch.tv", "reddit.com", "facebook.com"}) ||
             (on("gamebanana.com") && (low.starts_with("/members/") || low.starts_with("/studios/") ||
                                       low.starts_with("/games/") || path.empty() || path == "/")))
        link->kind = Kind::other;
    else
        link->kind = Kind::web_page;
    return true;
}

// Whether the page's site gives files only to who is signed in: a phone downloads them (eglantineps5/phone_file.h).
inline bool OnPhone(const std::string& url) {
    Link link{url, {}, {}, Kind::web_page};
    return Classify(&link) && (link.host == "nexusmods.com" || link.host.ends_with(".nexusmods.com"));
}

// One address once; the first words said for it stay.
inline void Add(std::vector<Link>& links, std::string url, std::string label) {
    if (links.size() >= kMostLinks) return;
    Link link{std::move(url), {}, {}, Kind::web_page};
    if (!Classify(&link)) return;
    for (Link& had : links)
        if (had.url == link.url) {
            if (had.label.empty()) had.label = std::move(label);
            return;
        }
    if (label.size() > 80) {
        std::size_t cut = 80;
        while (cut > 0 && (static_cast<unsigned char>(label[cut]) & 0xC0) == 0x80) --cut;
        label.resize(cut);
    }
    if (label.find("://") != std::string::npos) label.clear(); // the address again
    if (label.empty()) label = FileName(link.url);
    link.label = std::move(label);
    links.push_back(std::move(link));
}

inline std::string Unescape(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text.substr(i, 5) == "&amp;") {
            out += '&';
            i += 4;
        } else {
            out += text[i];
        }
    }
    return out;
}

// The words between an anchor's tags, without the tags.
inline std::string Words(std::string_view html) {
    std::string out;
    bool tag = false;
    for (const char c : html) {
        if (c == '<') tag = true;
        else if (c == '>') tag = false;
        else if (!tag) out += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    return Unescape(out);
}

// Every address in HTML or plain text: the anchors with their words, then the bare ones.
inline void Collect(std::string_view text, std::vector<Link>& links) {
    const std::string low = Lower(text);
    for (std::size_t at = 0; (at = low.find("href=", at)) != std::string::npos;) {
        at += 5;
        if (at >= text.size() || (text[at] != '"' && text[at] != '\'')) continue;
        const std::size_t close = text.find(text[at], at + 1);
        if (close == std::string_view::npos) break;
        const std::string url = Unescape(text.substr(at + 1, close - at - 1));
        std::string words;
        const std::size_t open = text.find('>', close), end = open == std::string_view::npos ? open : low.find("</a", open);
        if (end != std::string::npos && end - open < 400) words = Words(text.substr(open + 1, end - open - 1));
        Add(links, url, words);
        at = close;
    }
    for (std::size_t at = 0; (at = low.find("http", at)) != std::string::npos; ++at) {
        if (low.compare(at, 7, "http://") != 0 && low.compare(at, 8, "https://") != 0) continue;
        // (inside a tag's quotes: the anchors were taken above, a picture's address is no link)
        if (at > 0 && (text[at - 1] == '"' || text[at - 1] == '\'' || text[at - 1] == '=') &&
            text.find('<') != std::string_view::npos)
            continue;
        std::size_t end = at;
        while (end < text.size() && static_cast<unsigned char>(text[end]) > 0x20 && text[end] != '<' &&
               text[end] != '"' && text[end] != '\'' && static_cast<unsigned char>(text[end]) != 0x7F)
            ++end;
        std::string url = Unescape(text.substr(at, end - at));
        while (!url.empty() && std::string_view(".,;:)]}>").find(url.back()) != std::string_view::npos) url.pop_back();
        Add(links, url, {});
        at = end > at ? end - 1 : at;
    }
}

// A name for a mod known only by its archive's: without the ending, and without the numbers the
// site puts behind it ("Clear Water-118-1-2-1700000000.zip": its number, the version, the time).
inline std::string ModName(std::string name) {
    if (const std::size_t dot = name.find_last_of('.'); dot != std::string::npos && dot > 0) name.resize(dot);
    const auto last = [&name] { return name.find_last_of('-'); };
    std::size_t dash = last();
    if (dash != std::string::npos && name.size() - dash == 11 &&
        name.find_first_not_of("0123456789", dash + 1) == std::string::npos)
        while ((dash = last()) != std::string::npos && dash > 0 && dash + 1 < name.size() &&
               std::isdigit(static_cast<unsigned char>(name[dash + 1])))
            name.resize(dash);
    return name;
}

// Whether a download's file of this name may hold a link.
inline bool IsLinkFile(std::string_view name) {
    const std::string low = Lower(name);
    for (const char* ending : {".url", ".webloc", ".desktop", ".lnk", ".html", ".htm", ".txt", ".md"})
        if (low.ends_with(ending)) return true;
    return false;
}

// The links in such a file's bytes. A Windows shortcut keeps its address as bytes or as UTF-16.
inline void FromFile(std::string_view name, std::string_view bytes, std::vector<Link>& links) {
    if (Lower(name).ends_with(".lnk")) {
        std::string plain, wide;
        for (const char c : bytes) plain += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
        for (std::size_t i = 0; i + 1 < bytes.size(); ++i)
            if (bytes[i] == 'h' && bytes[i + 1] == 0) {
                for (; i + 1 < bytes.size() && bytes[i + 1] == 0 && static_cast<unsigned char>(bytes[i]) > 0x20; i += 2)
                    wide += bytes[i];
                wide += ' ';
            }
        Collect(plain, links);
        Collect(wide, links);
        return;
    }
    Collect(bytes, links);
}

// Likely first; what is no download last.
inline void Order(std::vector<Link>& links) {
    std::stable_sort(links.begin(), links.end(), [](const Link& a, const Link& b) { return a.kind < b.kind; });
}

// Whether two addresses name the same archive: mirrors of one file.
inline bool Mirrors(const Link& a, const Link& b) {
    const std::string name = Lower(FileName(a.url));
    return !name.empty() && name == Lower(FileName(b.url));
}

} // namespace Eden::ModLinks
