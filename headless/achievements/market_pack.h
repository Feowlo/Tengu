// SPDX-License-Identifier: GPL-3.0-or-later
// What a trophy pack may be: data only, a name, short texts and rules that read a save. The server and its page have the same rules
// (the marketplace server (not in this repository), in the same order as here); both are tried on the marketplace server (not in this repository). The app looks
// at a pack again when it arrives: nothing that is not named here gets to the rule engine (a rule's "pattern" goes through
// printf there, and a list may name files, keys and unpackers).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace Eden::Achievements::Market {

using Json = nlohmann::ordered_json;

inline constexpr std::size_t kLongestPack = 128u << 10;

namespace Form {

struct Refused {
    std::string why;
};
inline void Need(bool ok, const std::string& where, const std::string& what) {
    if (!ok) throw Refused{(where + ": " + what).substr(0, 300)};
}

// check throws Refused; clean gives the value without what does not belong, its parts in the order they have here.
struct Kind {
    std::function<void(const Json&, const std::string&)> check;
    std::function<Json(const Json&)> clean = [](const Json& v) { return v; };
};

// ---- texts ----

// The next character of a text that is known to be UTF-8.
inline char32_t Next(std::string_view text, std::size_t& at) {
    const auto first = static_cast<unsigned char>(text[at++]);
    int more = first >= 0xF0 ? 3 : first >= 0xE0 ? 2 : first >= 0xC0 ? 1 : 0;
    char32_t c = more == 0 ? first : first & (0x3Fu >> more);
    for (; more > 0 && at < text.size(); --more) c = c << 6 | (static_cast<unsigned char>(text[at++]) & 0x3Fu);
    return c;
}
inline bool Hidden(char32_t c) {
    static constexpr char32_t ranges[][2] = {{0, 0x1F}, {0x7F, 0xA0}, {0xAD, 0xAD}, {0x61C, 0x61C}, {0x180E, 0x180E}, {0x200B, 0x200F}, {0x2028, 0x202F},
                                             {0x2060, 0x206F}, {0xFEFF, 0xFEFF}, {0xFFF0, 0xFFFF}, {0xE0000, 0xE0FFF}};
    return std::any_of(std::begin(ranges), std::end(ranges), [&](const auto& r) { return c >= r[0] && c <= r[1]; });
}
inline bool Space(char32_t c) {
    return c == ' ' || (c >= 9 && c <= 13) || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000 || c == 0xFEFF;
}
inline bool Letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
inline bool Digit(char c) { return c >= '0' && c <= '9'; }
inline bool HexDigit(char c) { return Digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
inline bool All(std::string_view text, bool (*fits)(char)) { return std::all_of(text.begin(), text.end(), fits); }
inline bool Printable(char c) { return c >= ' ' && c <= '~'; }
inline bool Visible(char c) { return c > ' ' && c <= '~'; }
inline bool Starts(std::string_view text, std::string_view with) { return text.substr(0, with.size()) == with; }

// "://", "www.", "a.bc", "@a"
inline bool Link(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const std::string_view rest = text.substr(i);
        if (Starts(rest, "://")) return true;
        if (rest.size() >= 4 && rest[3] == '.' && All(rest.substr(0, 3), [](char c) { return c == 'w' || c == 'W'; })) return true;
        if (rest.size() >= 4 && (Letter(rest[0]) || Digit(rest[0]) || rest[0] == '-') && rest[1] == '.' && Letter(rest[2]) && Letter(rest[3])) return true;
        if (rest.size() >= 2 && rest[0] == '@' && (Letter(rest[1]) || Digit(rest[1]))) return true;
    }
    return false;
}

inline Kind String(std::size_t least, std::size_t most) {
    return {[=](const Json& v, const std::string& where) {
        Need(v.is_string(), where, "not a plain text");
        const auto& text = v.get_ref<const std::string&>();
        for (std::size_t at = 0; at < text.size();) Need(!Hidden(Next(text, at)), where, "not a plain text");
        Need(text.size() >= least && text.size() <= most, where, "not " + std::to_string(least) + " to " + std::to_string(most) + " bytes long");
    }};
}
// Shown to players: no link in it, no space at an end, no two together.
inline Kind Shown(std::size_t least, std::size_t most) {
    return {[string = String(least, most)](const Json& v, const std::string& where) {
                string.check(v, where);
                const auto& text = v.get_ref<const std::string&>();
                Need(text.empty() || (text.front() != ' ' && text.back() != ' ' && text.find("  ") == std::string::npos), where, "spaces that are too many");
                Need(!Link(text), where, "looks like a link or an address (put a space after a full stop)");
            },
            [](const Json& v) -> Json {
                if (!v.is_string()) return v;
                const auto& text = v.get_ref<const std::string&>();
                std::string out;
                bool gap = false;
                for (std::size_t at = 0; at < text.size();) {
                    const std::size_t from = at;
                    if (Space(Next(text, at))) {
                        gap = !out.empty();
                        continue;
                    }
                    if (gap) out += ' ';
                    gap = false;
                    out.append(text, from, at - from);
                }
                return out;
            }};
}
inline Kind Like(std::function<bool(std::string_view)> fits, std::string what = "not of the right form") {
    return {[=](const Json& v, const std::string& where) { Need(v.is_string() && fits(v.get_ref<const std::string&>()), where, what); }};
}
inline Kind OneOf(std::initializer_list<const char*> words, std::string what = "not of the right form") {
    return Like([all = std::vector<std::string>(words.begin(), words.end())](std::string_view text) { return std::find(all.begin(), all.end(), text) != all.end(); }, std::move(what));
}

// ---- other values ----

inline Kind Flag() {
    return {[](const Json& v, const std::string& where) { Need(v.is_boolean(), where, "not true or false"); }};
}
// Numbers that every reader of JSON writes the same way: whole, or with at most nine digits.
inline Kind Number(double least, double most, bool whole = false) {
    return {[=](const Json& v, const std::string& where) {
                const double value = v.is_number() ? v.get<double>() : 0;
                Need(v.is_number() && std::isfinite(value) && value >= least && value <= most, where, "not a number in its range");
                if (value == std::floor(value)) return;
                const std::string text = v.dump();
                const std::size_t first = text.find_first_of("123456789");
                const auto digits = first == std::string::npos ? 0 : std::count_if(text.begin() + static_cast<std::ptrdiff_t>(first), text.end(), Digit);
                Need(!whole && std::fabs(value) >= 1e-4 && digits <= 9, where, "too many digits");
            },
            [](const Json& v) -> Json { // (10.0 is written 10)
                const double value = v.is_number_float() ? v.get<double>() : 0.5;
                return std::fabs(value) < 1e15 && value == std::floor(value) ? Json(static_cast<std::int64_t>(value)) : v;
            }};
}
inline Kind Whole(double least, double most) { return Number(least, most, true); }
inline Kind Scalar() { return Number(-1e14, 1e14); }
// A text or, when it is none, the other.
inline Kind Either(Kind text, Kind other) {
    return {[=](const Json& v, const std::string& where) { (v.is_string() ? text : other).check(v, where); },
            [=](const Json& v) { return (v.is_string() ? text : other).clean(v); }};
}
inline Kind List(std::size_t least, std::size_t most, Kind of) {
    return {[=](const Json& v, const std::string& where) {
                Need(v.is_array() && v.size() >= least && v.size() <= most, where, "not a list of " + std::to_string(least) + " to " + std::to_string(most));
                for (std::size_t i = 0; i < v.size(); ++i) of.check(v[i], where + "[" + std::to_string(i) + "]");
            },
            [=](const Json& v) {
                Json out = v;
                if (out.is_array())
                    for (Json& entry : out) entry = of.clean(entry);
                return out;
            }};
}
inline Kind Map(std::size_t most, Kind key, Kind of) {
    return {[=](const Json& v, const std::string& where) {
                Need(v.is_object() && !v.empty() && v.size() <= most, where, "not 1 to " + std::to_string(most) + " entries");
                for (const auto& [name, entry] : v.items()) {
                    key.check(name, where + " \"" + name.substr(0, 40) + "\"");
                    of.check(entry, where + "." + name.substr(0, 40));
                }
            },
            [=](const Json& v) {
                if (!v.is_object()) return v;
                std::set<std::string> names;
                for (const auto& entry : v.items()) names.insert(entry.key());
                Json out = Json::object();
                for (const std::string& name : names) out[name] = of.clean(v[name]);
                return out;
            }};
}
// Its keys, in this order; one with ? may be left out.
inline Kind Object(std::initializer_list<std::pair<const char*, Kind>> kinds) {
    struct Part {
        std::string name;
        Kind kind;
        bool must;
    };
    auto all = std::make_shared<std::vector<Part>>();
    for (const auto& [name, kind] : kinds) {
        const std::string text = name;
        const bool must = text.back() != '?';
        all->push_back({must ? text : text.substr(0, text.size() - 1), kind, must});
    }
    return {[all](const Json& v, const std::string& where) {
                Need(v.is_object(), where, "not an object");
                for (const Part& part : *all) {
                    const auto at = v.find(part.name);
                    Need(at != v.end() || !part.must, where, "\"" + part.name + "\" is missing");
                    if (at != v.end()) part.kind.check(*at, where + "." + part.name);
                }
                for (const auto& entry : v.items())
                    Need(std::any_of(all->begin(), all->end(), [&](const Part& part) { return part.name == entry.key(); }), where,
                         "\"" + entry.key().substr(0, 40) + "\" is not allowed in a pack");
            },
            [all](const Json& v) {
                if (!v.is_object()) return v;
                Json out = Json::object();
                for (const Part& part : *all)
                    if (const auto at = v.find(part.name); at != v.end()) out[part.name] = part.kind.clean(*at);
                return out;
            }};
}

// ---- the pack ----

inline bool Hex32(std::string_view text) { return text.size() >= 3 && text.size() <= 10 && Starts(text, "0x") && All(text.substr(2), HexDigit); }
inline Kind Bits32() { return Either(Like(Hex32), Whole(0, 4294967295.0)); }
inline Kind Size() {
    return {[](const Json& v, const std::string& where) { Need(v.is_number_integer() && (v == 1 || v == 2 || v == 4), where, "not 1, 2 or 4"); }, Number(0, 0).clean};
}
// A file of the save: inside of it, and at most two wildcards.
inline Kind File() {
    return Like([](std::string_view text) {
        if (text.empty() || text.size() > 120 || !All(text, Printable) || text.front() == ' ' || text.front() == '/') return false;
        for (const char* bad : {"..", "\\", ":", "\"", "//"})
            if (text.find(bad) != std::string_view::npos) return false;
        return std::count(text.begin(), text.end(), '*') <= 2;
    }, "not a file of the save");
}
inline Kind Path() {
    return {[](const Json& v, const std::string& where) {
        String(1, 200).check(v, where);
        const auto& text = v.get_ref<const std::string&>();
        int stars = 0;
        for (std::size_t at = 0; (at = text.find("[*]", at)) != std::string::npos; at += 3) ++stars;
        Need(stars <= 3, where, "more than three [*]");
    }};
}
// (it is put through printf: "%d" or "%03d", once, and no other %)
inline bool Pattern(std::string_view text) {
    const std::size_t at = text.find('%');
    if (at == std::string_view::npos || at > 80 || !All(text, Printable) || text.find('%', at + 1) != std::string_view::npos) return false;
    std::string_view rest = text.substr(at + 1);
    const std::size_t digits = std::min(rest.find_first_not_of("0123456789"), rest.size());
    const std::string_view width = rest.substr(0, digits);
    if (!(width.empty() || (width.size() == 1 && width[0] != '0') || (width.size() == 2 && width[0] == '0' && width[1] != '0'))) return false;
    rest.remove_prefix(digits);
    return !rest.empty() && rest[0] == 'd' && rest.size() <= 21;
}
inline std::string TypeOf(const Json& rule) {
    const auto at = rule.is_object() ? rule.find("type") : rule.end();
    return rule.is_object() && at != rule.end() && at->is_string() ? at->get<std::string>() : std::string{};
}
inline bool ReadsSave(const std::string& type) { return type == "flag" || type == "count" || type == "sum"; }
inline bool Several(const std::string& type) { return type == "any" || type == "all"; }

inline Kind InnerRule() {
    const Kind field = String(1, 120), scalar = Scalar();
    const Kind single = Object({
        {"type", OneOf({"flag", "count", "sum"})},
        {"name?", field}, {"hash?", Like(Hex32)}, {"names?", List(1, 1000, field)},
        {"pattern?", Like(Pattern)}, {"from?", Whole(0, 99999)}, {"to?", Whole(0, 99999)},
        {"path?", Path()}, {"paths?", List(1, 64, Path())},
        {"offset?", Bits32()}, {"offsets?", List(1, 256, Bits32())}, {"size?", Size()}, {"mask?", Bits32()}, {"masks?", List(1, 256, Bits32())}, {"bits?", Flag()},
        {"equals?", {[text = String(0, 100), scalar](const Json& v, const std::string& where) { if (!v.is_boolean()) (v.is_string() ? text : scalar).check(v, where); }, scalar.clean}},
        {"each_min?", scalar}, {"each_below?", scalar}, {"diff?", Flag()},
        {"requires?", List(1, 8, Object({{"path", Path()}, {"min?", scalar}, {"below?", scalar}}))},
        {"needs?", Object({{"offset", Bits32()}, {"size?", Size()}, {"min?", Number(0, 1e14)}})},
        {"file?", File()}, {"max?", Number(0, 1e14)}, {"float?", Flag()},
        {"target?", Number(1e-4, 1e12)}, {"divisor?", Number(1e-4, 1e9)}, {"show_progress?", Flag()},
    });
    return {[single](const Json& v, const std::string& where) {
                Need(v.is_object(), where, "not an object");
                Need(ReadsSave(TypeOf(v)), where, "only rules that read the save are allowed (flag, count, sum; any and all of these)");
                single.check(v, where);
                Need(std::any_of(v.items().begin(), v.items().end(), [](const auto& entry) {
                         static const std::set<std::string> reads = {"name", "hash", "names", "pattern", "path", "paths", "offset", "offsets"};
                         return reads.contains(entry.key());
                     }), where, "it does not say what to read");
                if (v.contains("pattern"))
                    Need(v.contains("from") && v.contains("to") && v["to"] >= v["from"] && v["to"].get<double>() - v["from"].get<double>() <= 2000, where,
                         "\"pattern\" needs \"from\" and \"to\", at most 2000 apart");
            },
            single.clean};
}
inline Kind Rule() {
    const Kind inner = InnerRule(), several = Object({{"type", OneOf({"any", "all"})}, {"rules", List(1, 16, inner)}, {"show_progress?", Flag()}});
    return {[=](const Json& v, const std::string& where) { (Several(TypeOf(v)) ? several : inner).check(v, where); },
            [=](const Json& v) { return (Several(TypeOf(v)) ? several : inner).clean(v); }};
}
inline double Lookups(const Json& rule) {
    double sum = 1;
    if (const auto rules = rule.find("rules"); rules != rule.end()) {
        sum = 0;
        for (const Json& one : *rules) sum += Lookups(one);
        return sum;
    }
    for (const char* name : {"names", "paths", "offsets"})
        if (const auto at = rule.find(name); at != rule.end()) sum += static_cast<double>(at->size());
    return rule.contains("pattern") ? sum + rule["to"].get<double>() - rule["from"].get<double>() + 1 : sum;
}

// "int[] 0x1234", "bool"; "cleared <section> <key>": a type of these, and so many words behind it.
inline bool Typed(std::string_view text, std::initializer_list<const char*> types, bool lists, int least, int most) {
    const std::size_t gap = std::min(text.find(' '), text.size());
    std::string_view type = text.substr(0, gap);
    if (lists && type.size() > 2 && type.substr(type.size() - 2) == "[]") type.remove_suffix(2);
    if (std::none_of(types.begin(), types.end(), [&](const char* one) { return type == one; })) return false;
    int words = 0;
    for (std::string_view rest = text.substr(gap); !rest.empty(); ++words) {
        rest.remove_prefix(1);
        const std::size_t end = std::min(rest.find(' '), rest.size());
        if (end == 0 || end > (words + 1 == most ? 120u : 80u) || !All(rest.substr(0, end), Visible)) return false;
        rest.remove_prefix(end);
    }
    return words >= least && words <= most;
}

inline const Kind& PackKind() {
    static const Kind pack = [] {
        const Kind named = Like([](std::string_view text) {
            return !text.empty() && text.size() <= 80 && All(text, [](char c) { return Printable(c) && c != '"' && c != '/' && c != '[' && c != ']' && c != '\\'; });
        });
        const Kind max32 = Number(0, 4294967295.0);
        const Kind game = Object({
            {"name?", Shown(1, 100)},
            {"reader", Like([](std::string_view t) { return t.size() >= 2 && t.size() <= 24 && All(t, [](char c) { return (c >= 'a' && c <= 'z') || Digit(c) || c == '_'; }); }, "no reader of saves")},
            {"save_files", List(1, 32, File())},
            {"magic?", String(1, 32)}, {"file_size?", Whole(1, 1 << 30)}, {"endian?", OneOf({"big"})}, {"close_scan?", Flag()},
            {"slots?", Map(32, File(), Object({
                {"base", Bits32()}, {"stride", Bits32()}, {"count?", Whole(1, 256)}, {"magic?", String(1, 32)},
                {"check?", Object({{"offset", Bits32()}, {"size?", Size()}, {"min?", max32}, {"max?", max32}})},
            }))},
            {"gamedata?", Map(64, named, Like([](std::string_view t) { return Typed(t, {"bool", "int", "uint", "float", "int64", "uint64", "text"}, true, 0, 1); }))},
            {"blackboard?", Map(96, named, Like([](std::string_view t) { return Typed(t, {"bool", "int", "float", "cleared"}, false, 2, 2); }))},
            {"achievements", List(1, 400, Object({
                {"id", Like([](std::string_view t) { return !t.empty() && t.size() <= 40 && All(t, [](char c) { return Letter(c) || Digit(c) || c == '_' || c == '.' || c == '-'; }); })},
                {"name", Shown(1, 120)}, {"desc", Shown(1, 400)}, {"points", Whole(0, 100)},
                {"tier?", OneOf({"bronze", "silver", "gold"})}, {"hidden?", Flag()}, {"unit_seconds?", Number(1e-4, 1e6)}, {"rule", Rule()},
            }))},
        });
        return Object({
            {"format", Whole(1, 1)}, {"version", Whole(1, 100000)}, {"name", Shown(3, 60)}, {"about", Shown(0, 600)},
            {"licence", OneOf({"CC0-1.0", "GPL-3.0-or-later"}, "not one of CC0-1.0, GPL-3.0-or-later")}, {"credits", Shown(0, 300)},
            {"games", Map(20, Like([](std::string_view t) {
                return t.size() == 16 && t[0] == '0' && t.substr(13) == "000" && All(t, [](char c) { return Digit(c) || (c >= 'A' && c <= 'F'); });
            }, "not a game's ID"), game)},
        });
    }();
    return pack;
}
inline std::string Written(const Json& pack) { return pack.dump(-1, ' ', false, Json::error_handler_t::replace); }

} // namespace Form

struct PackRead {
    std::string why; // not empty: it is no pack
    Json pack;
    int trophies = 0;
};

// A pack as it is published and served: written in the one way there is, so that every reader sees the same.
inline PackRead ReadPack(std::string_view text) {
    PackRead out;
    try {
        Form::Need(text.size() <= kLongestPack, "pack", "longer than " + std::to_string(kLongestPack >> 10) + " KB");
        out.pack = Json::parse(text, nullptr, false);
        Form::Need(out.pack.is_object(), "pack", "not JSON");
        Form::PackKind().check(out.pack, "pack");
        Form::Need(Form::Written(Form::PackKind().clean(out.pack)) == text, "pack", "not written the way the app and the page write it");
        double lookups = 0;
        for (const auto& [title, game] : out.pack["games"].items()) {
            Form::Need(!(game.contains("gamedata") && game.contains("blackboard")), title, "\"gamedata\" or \"blackboard\", not both");
            std::set<std::string> ids;
            for (const Json& one : game["achievements"]) {
                Form::Need(ids.insert(one["id"].get<std::string>()).second, title, "two achievements with one ID");
                lookups += Form::Lookups(one["rule"]);
            }
            out.trophies += static_cast<int>(ids.size());
        }
        Form::Need(out.trophies >= 3 && out.trophies <= 1000, "pack", "not 3 to 1000 achievements");
        Form::Need(lookups <= 20000, "pack", "its rules look at too many values");
    } catch (const Form::Refused& refused) {
        return {refused.why, {}, 0};
    } catch (const Json::exception&) { // (none of the above lets one through: a pack that does is refused too)
        return {"pack: not of the right form", {}, 0};
    }
    return out;
}

struct PackCleaned {
    std::string why; // not empty: it is not JSON
    std::string text;
    std::vector<std::string> left; // "<title> <id>" of the trophies whose rule no pack may have
};

// What a player's file becomes before it is published. Notes, unknown keys and the order they were in are gone; a list of the
// app's own form ("title_id" and "achievements" at the top) becomes a pack of one game. The result still goes through ReadPack.
inline PackCleaned CleanPack(std::string_view text, int version, const std::string& name = {}) {
    PackCleaned out;
    if (Form::Starts(text, "\xEF\xBB\xBF")) text.remove_prefix(3);
    try {
        Json from = Json::parse(text, nullptr, false);
        if (!from.is_object()) return {"pack: not JSON", {}, {}};
        if (from.contains("title_id") && !from.contains("games")) {
            std::string title = from["title_id"].is_string() ? from["title_id"].get<std::string>() : std::string{};
            for (char& c : title)
                if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
            from = Json{{"name", ""}, {"games", Json{{title, from}}}};
        }
        for (const char* one : {"about", "credits"})
            if (!from.contains(one)) from[one] = "";
        if (!from.contains("licence")) from["licence"] = "CC0-1.0";
        if (!name.empty()) from["name"] = name;
        from["format"] = 1, from["version"] = version;
        const auto fits = [](const Json& rule) {
            const std::string type = Form::TypeOf(rule);
            if (!Form::Several(type)) return Form::ReadsSave(type);
            const auto rules = rule.find("rules");
            return rules != rule.end() && rules->is_array() && std::all_of(rules->begin(), rules->end(), [](const Json& one) { return Form::ReadsSave(Form::TypeOf(one)); });
        };
        if (const auto games = from.find("games"); games != from.end() && games->is_object()) {
            Json kept = Json::object();
            for (const auto& [title, game] : games->items()) {
                const auto all = game.is_object() ? game.find("achievements") : game.end();
                if (!game.is_object() || all == game.end() || !all->is_array()) {
                    kept[title] = game;
                    continue;
                }
                Json some = Json::array();
                for (const Json& one : *all) {
                    if (one.is_object() && one.contains("rule") && fits(one["rule"])) some.push_back(one);
                    else out.left.push_back(title + " " + (one.is_object() && one.contains("id") && one["id"].is_string() ? one["id"].get<std::string>().substr(0, 40) : "?"));
                }
                if (some.empty()) continue;
                kept[title] = game;
                kept[title]["achievements"] = std::move(some);
            }
            *games = std::move(kept);
        }
        out.text = Form::Written(Form::PackKind().clean(from));
    } catch (const Json::exception&) {
        return {"pack: not of the right form", {}, {}};
    }
    return out;
}

// The list the rule engine is given for one game of a pack (achievements.cpp).
inline std::string GameList(const Json& pack, const std::string& title) {
    Json list = {{"title_id", title}, {"name", pack["name"]}}; // (a game without a name in it has the pack's)
    for (const auto& [name, value] : pack["games"][title].items()) list[name] = value;
    return Form::Written(list);
}

} // namespace Eden::Achievements::Market
