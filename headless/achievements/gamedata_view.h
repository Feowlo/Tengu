// SPDX-License-Identifier: GPL-3.0-or-later
// The typed values of a GameData save (an open-world game's form: a digging game, a racing game, an adventure game
// on the second generation...) as the JSON that TrophyNX's "json" reader takes, so its path rules reach lists, texts and 64-bit
// numbers too. TrophyNX's own "totk_progress" only knows single 32-bit values. A list of ours asks for it with
//   "reader": "json",
//   "gamedata": {"<name in the paths>": "<type>[ <the field's name in the game, or its hash 0x...>]", ...}
// Types: bool, int, uint, float, int64, uint64, text; with [] behind, a list of them ("text" is what holds 64 bytes).
//
// The file: magic 0x01020304, a version, the end of the table; from 0x28 pairs of 32 bits, (hash of the name, value).
// A pair with hash 0 begins the next type. A list, a text or a 64-bit number has its place in the file for a value: a
// list there begins with its count. A field counts only in the part of its type. A field that is not there is left
// out; a file that is cut off, or has a place or a count outside of it, is refused whole.
//
// (Read after TrophyNX's rules.h, in its namespace TrophyNx: achievements.cpp.)
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Eden::Achievements::GameData {

struct Field {
    int section = 0;      // of the save's table
    bool list = false;
    std::uint32_t hash = 0;
};
using Fields = std::map<std::string, Field>;

constexpr std::size_t kMaxFields = 64, kMaxCount = 20000, kMaxText = 4u << 20;

struct Type {
    const char* name;
    int section, list_section;
    std::size_t bytes; // of one in a list (bool: a bit)
};
constexpr Type kTypes[] = {{"bool", 0, 1, 0},  {"int", 2, 3, 4},      {"float", 4, 5, 4},    {"text", 16, 17, 64},
                           {"uint", 20, 21, 4}, {"int64", 22, 23, 8}, {"uint64", 24, 25, 8}};

// "uint[] 0x44850554", "int64 Money", "int64" (the name is `key` then).
template <typename Hash>
bool ParseField(const std::string& key, const std::string& text, Hash hash_of, Field& out) {
    const std::size_t gap = text.find(' ');
    std::string type = text.substr(0, gap);
    const std::string name = gap == std::string::npos ? key : text.substr(gap + 1);
    out.list = type.size() > 2 && type.compare(type.size() - 2, 2, "[]") == 0;
    if (out.list) type.resize(type.size() - 2);
    for (const Type& t : kTypes) {
        if (type != t.name || name.empty()) continue;
        out.section = out.list ? t.list_section : t.section;
        out.hash = name.compare(0, 2, "0x") == 0 ? static_cast<std::uint32_t>(std::strtoul(name.c_str(), nullptr, 16)) : hash_of(name);
        return out.hash != 0;
    }
    return false;
}

inline void AppendText(std::string& out, const std::uint8_t* from, std::size_t limit) {
    out += '"';
    for (std::size_t i = 0; i < limit && from[i] != 0; ++i) {
        // (Names are what the rules ask for. What is not plain ASCII is shown as '?', so the text stays JSON.)
        const char c = static_cast<char>(from[i]);
        if (c == '"' || c == '\\') out += '\\';
        out += c >= 0x20 && c < 0x7F ? c : '?';
    }
    out += '"';
}

inline bool ToJson(const std::vector<std::uint8_t>& save, const Fields& fields, std::string& out) {
    const auto u32 = [&](std::size_t at) {
        std::uint32_t v = 0;
        std::memcpy(&v, save.data() + at, 4);
        return v;
    };
    if (save.size() < 0x30 || u32(0) != 0x01020304u) return false;
    const std::size_t end = u32(8);
    if (end < 0x30 || end > save.size() || end % 8 != 0) return false;
    std::map<std::pair<int, std::uint32_t>, std::size_t> places;
    int section = 0;
    for (std::size_t at = 0x28; at < end; at += 8) {
        if (u32(at) == 0) ++section;
        else places.emplace(std::pair{section, u32(at)}, at + 4);
    }
    const auto value = [&](int of, std::size_t at) {
        char text[40];
        const std::size_t bytes = of >= 22 ? 8 : 4;
        std::uint64_t raw = 0;
        std::memcpy(&raw, save.data() + at, bytes);
        if (of == 4) {
            float f = 0;
            std::memcpy(&f, &raw, 4);
            if (!std::isfinite(f)) return std::string("null");
            std::snprintf(text, sizeof(text), "%.9g", static_cast<double>(f));
        } else if (of == 2) {
            std::snprintf(text, sizeof(text), "%lld", static_cast<long long>(static_cast<std::int32_t>(raw)));
        } else if (of == 22) {
            std::snprintf(text, sizeof(text), "%lld", static_cast<long long>(raw));
        } else {
            std::snprintf(text, sizeof(text), "%llu", static_cast<unsigned long long>(raw));
        }
        return std::string(text);
    };
    out = "{";
    for (const auto& [key, field] : fields) {
        const auto found = places.find({field.section, field.hash});
        if (found == places.end()) continue;
        const Type* type = nullptr;
        for (const Type& t : kTypes)
            if ((field.list ? t.list_section : t.section) == field.section) type = &t;
        if (!type) return false;
        if (out.size() > 1) out += ',';
        out += '"' + key + "\":";
        const std::size_t place = u32(found->second);
        if (!field.list) {
            if (type->section < 16 || type->section == 20) {
                out += type->bytes == 0 ? (place ? "true" : "false") : value(type->section, found->second);
                continue;
            }
            if (place < end || place > save.size() || type->bytes > save.size() - place) return false;
            if (type->section == 16) AppendText(out, save.data() + place, type->bytes);
            else out += value(type->section, place);
            continue;
        }
        if (place < end || place > save.size() || save.size() - place < 4) return false;
        const std::size_t count = u32(place), room = save.size() - place - 4;
        if (count > kMaxCount || (type->bytes ? count * type->bytes : (count + 7) / 8) > room) return false;
        out += '[';
        for (std::size_t i = 0; i < count; ++i) {
            if (i) out += ',';
            const std::size_t at = place + 4 + i * type->bytes;
            if (type->bytes == 0) out += save[place + 4 + i / 8] >> (i % 8) & 1 ? "true" : "false";
            else if (type->section == 16) AppendText(out, save.data() + at, 64);
            else out += value(type->section, at);
        }
        out += ']';
        if (out.size() > kMaxText) return false;
    }
    out += '}';
    return true;
}

// The save's files, each of them as JSON. One that `convert` does not take reads as an empty file, which no reader
// takes. (blackboard_view.h converts an exploration game's saves and is read through this too.)
class View final : public TrophyNx::SaveSource {
public:
    using Convert = std::function<bool(const std::vector<std::uint8_t>&, std::string&)>;
    View(TrophyNx::SaveSource& save, Convert convert) : save_(save), convert_(std::move(convert)) {}
    bool open(std::uint64_t title) override { return save_.open(title); }
    void close() override { save_.close(); }
    std::string lastError() override { return save_.lastError(); }
    bool readAll(const std::string& name, std::vector<std::uint8_t>& out) override {
        if (!Load(name)) return false;
        out.assign(json_.begin(), json_.end());
        return true;
    }
    bool streaming() const override { return save_.streaming(); }
    bool fileSize(const std::string& name, std::uint64_t& size) override {
        if (!Load(name)) return false;
        size = json_.size();
        return true;
    }
    bool readAt(const std::string& name, std::uint64_t offset, void* to, std::size_t bytes) override {
        if (!Load(name) || offset > json_.size() || bytes > json_.size() - offset) return false;
        if (bytes) std::memcpy(to, json_.data() + offset, bytes);
        return true;
    }
    std::size_t memoryAvailable() override { return save_.memoryAvailable(); }
    void listSaveFiles(std::vector<std::pair<std::string, std::uint64_t>>& out) override { save_.listSaveFiles(out); }

private:
    bool Load(const std::string& name) {
        if (loaded_ && name == name_) return true;
        std::vector<std::uint8_t> bytes;
        loaded_ = save_.readAll(name, bytes);
        name_ = name;
        if (!loaded_ || !convert_(bytes, json_)) json_.clear();
        return loaded_;
    }
    TrophyNx::SaveSource& save_;
    Convert convert_;
    std::string name_, json_;
    bool loaded_ = false;
};

} // namespace Eden::Achievements::GameData
