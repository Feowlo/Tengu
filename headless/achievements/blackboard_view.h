// SPDX-License-Identifier: GPL-3.0-or-later
// An exploration game's saves (common.bmssv and samus.bmssv of each profile) as the JSON that TrophyNX's "json" reader takes.
// A list of ours asks for it with
//   "reader": "json",
//   "blackboard": {"<name in the paths>": "<type> <section> <key>", ...}
// Types: bool, int, float; and "cleared", whose key names a spawn group: true once "<key>:SPAWNGROUP:NumDeaths" is at
// least 1 and "<key>:SPAWNGROUP:Enabled" is false (a boss that was defeated).
//
// The file ("blackboard"): the CRC-64 of "CGameBlackboard", the version 3.1, and named sections of named values. A
// section is its name, the CRC-64 of "CBlackboard::CSection", a property count of 1, the CRC-64 of "dctProps", a count,
// and then each value: its name, the CRC-64 of its type, the value. The file ends with an empty second property of the
// whole. The layout is from MercuryEngine.Data (MIT, third_party/save-knowledge).
// Values are looked up by name, so that the many kinds of list in these files need not be read: within the section, the
// name with its ending zero and the type behind it. A field that is not there is left out; a file whose end is not there
// is refused whole.
//
// (Read after TrophyNX's rules.h, in its namespace TrophyNx: achievements.cpp.)
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace Eden::Achievements::Blackboard {

struct Field {
    enum class Type { boolean, integer, real, cleared };
    Type type = Type::boolean;
    std::string section, key;
};
using Fields = std::map<std::string, Field>;

constexpr std::size_t kMaxFields = 96, kMaxFile = 8u << 20;

// CRC-64 as the game's engine takes it (reflected 0xC96C5795D7870F42, from all ones, not inverted at the end).
constexpr std::uint64_t Crc64(std::string_view text) {
    std::uint64_t crc = ~std::uint64_t{0};
    for (const char c : text) {
        crc ^= static_cast<std::uint8_t>(c);
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xC96C5795D7870F42ull & (~(crc & 1) + 1));
    }
    return crc;
}

inline void Append64(std::string& out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) out += static_cast<char>(value >> (8 * i));
}

// "int GAME_PROGRESS NumEmmisDefeated", "cleared s020_magma SG_Kraid".
inline bool ParseField(const std::string& text, Field& out) {
    const std::size_t first = text.find(' ');
    const std::size_t second = first == std::string::npos ? first : text.find(' ', first + 1);
    if (second == std::string::npos) return false;
    const std::string type = text.substr(0, first);
    out.section = text.substr(first + 1, second - first - 1);
    out.key = text.substr(second + 1);
    if (type == "bool") out.type = Field::Type::boolean;
    else if (type == "int") out.type = Field::Type::integer;
    else if (type == "float") out.type = Field::Type::real;
    else if (type == "cleared") out.type = Field::Type::cleared;
    else return false;
    return !out.section.empty() && !out.key.empty() && out.key.find(' ') == std::string::npos;
}

// The list's "blackboard" object.
inline bool ParseFields(const cJSON* node, Fields& out) {
    const cJSON* entry = nullptr;
    cJSON_ArrayForEach(entry, node) {
        const std::string name = entry->string ? entry->string : "";
        if (name.empty() || name.find_first_of("\"\\/[]") != std::string::npos || !cJSON_IsString(entry) ||
            out.size() >= kMaxFields || !ParseField(entry->valuestring, out[name]))
            return false;
    }
    return true;
}

inline bool ToJson(const std::vector<std::uint8_t>& save, const Fields& fields, std::string& out) {
    const std::string_view data(reinterpret_cast<const char*>(save.data()), save.size());
    std::string head, marker, tail;
    Append64(head, Crc64("CGameBlackboard"));
    head.append("\x03\x00\x01\x00", 4);
    Append64(marker, Crc64("CBlackboard::CSection"));
    marker.append("\x01\x00\x00\x00", 4);
    Append64(marker, Crc64("dctProps"));
    // (the second property of the whole, an empty one, closes the file)
    Append64(tail, 0x7059995F8C21C448ull);
    tail.append(4, '\0');
    if (data.size() > kMaxFile || data.size() < head.size() + tail.size() || data.substr(0, head.size()) != head ||
        data.substr(data.size() - tail.size()) != tail)
        return false;
    // The part of the file that holds a section's values: from its marker to the next one.
    const auto section = [&](const std::string& name) {
        const std::string wanted = name + '\0' + marker;
        const std::size_t at = data.find(wanted);
        if (at == std::string_view::npos) return std::string_view{};
        const std::size_t from = at + wanted.size(), to = data.find(marker, from);
        return data.substr(from, to == std::string_view::npos ? std::string_view::npos : to - from);
    };
    // The value behind "<key>\0<type>" in `body`, or nullptr.
    const auto value = [](std::string_view body, const std::string& key, std::string_view type, std::size_t bytes) {
        std::string wanted = key + '\0';
        Append64(wanted, Crc64(type));
        const std::size_t at = body.find(wanted);
        if (at == std::string_view::npos || body.size() - at - wanted.size() < bytes) return static_cast<const char*>(nullptr);
        return body.data() + at + wanted.size();
    };
    out = "{";
    for (const auto& [name, field] : fields) {
        const std::string_view body = section(field.section);
        char text[40] = {};
        if (field.type == Field::Type::cleared) {
            const char* deaths = value(body, field.key + ":SPAWNGROUP:NumDeaths", "int", 4);
            const char* enabled = value(body, field.key + ":SPAWNGROUP:Enabled", "bool", 1);
            if (!deaths && !enabled) continue;
            std::int32_t count = 0;
            if (deaths) std::memcpy(&count, deaths, 4);
            std::snprintf(text, sizeof(text), "%s", count >= 1 && enabled && *enabled == 0 ? "true" : "false");
        } else if (field.type == Field::Type::boolean) {
            const char* at = value(body, field.key, "bool", 1);
            if (!at) continue;
            std::snprintf(text, sizeof(text), "%s", *at ? "true" : "false");
        } else if (field.type == Field::Type::integer) {
            const char* at = value(body, field.key, "int", 4);
            if (!at) continue;
            std::int32_t number = 0;
            std::memcpy(&number, at, 4);
            std::snprintf(text, sizeof(text), "%d", number);
        } else {
            const char* at = value(body, field.key, "float", 4);
            if (!at) continue;
            float number = 0;
            std::memcpy(&number, at, 4);
            if (!std::isfinite(number)) continue;
            std::snprintf(text, sizeof(text), "%.9g", static_cast<double>(number));
        }
        if (out.size() > 1) out += ',';
        out += '"' + name + "\":" + text;
    }
    out += '}';
    return true;
}

} // namespace Eden::Achievements::Blackboard
