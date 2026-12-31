// SPDX-License-Identifier: GPL-3.0-or-later
// What can be on together: a game's mods and cheats compared by what they write. It never says two
// of them work together, only that no clash was found.
//
// Mods: the same game file (romfs) or program file (exefs) with different content, and code patches
// (.ips, .pchtxt) for one build that put different bytes in the same place. Who wins follows Eden's
// patch manager: of files the first mod by name, of patches the last.
// Cheats: the VM's codes are read without running them. Two that write different values to the
// same place (an address, or the same pointer chain) clash; so does a cheat that writes code a
// patch changes. A clash is certain when neither write has a condition, else it may happen (a
// button held, a value in memory). What the VM computes while running is not known here: such
// writes are "may" at most, and addresses reached through registers that were computed are skipped.
#pragma once
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mods.h"
#include "packed_file.h"
#include "packed_name.h"

namespace Eden::Clashes {
namespace fs = std::filesystem;

struct Input {
    std::string mod;    // its folder's name
    std::string folder; // what Eden applies of it (mods.h Mod::folder; a loose cheat file itself)
    std::vector<std::string> patches; // code patch files from elsewhere (mods.h Mod::patches)
    bool on = false;
    std::vector<std::pair<std::string, bool>> cheats; // the mod's listed cheats: name, chosen
    bool run_cheats = true; // false: cheats are switched off altogether, its files are not read
    std::string shared; // the folder of what mods have in common (packed_name.h); one for all
};

enum class Kind : std::uint8_t {
    file,             // both change a game file (detail: its path)
    program,          // both replace a program file (detail: its name)
    patch,            // their patches change the same code (detail: the place)
    cheat_write,      // both write the same value in the game's memory (detail: the place)
    cheat_patch,      // a cheat writes code a patch changes
    replaced_program, // one replaces the program the other's codes were made for
};

// One item's worst clash with something that is on. cheat: "" for the mod itself.
struct Clash {
    std::string mod, cheat, other_mod, other_cheat;
    bool certain = false; // "can't be on together", else "may clash"
    Kind kind = Kind::file;
    std::string detail;
    bool other_wins = false; // files and patches: whose takes effect
    // Everything that is on that it can't be on together with: mod, cheat.
    std::vector<std::pair<std::string, std::string>> others;
};

// ---- code patches ----

struct Range {
    std::uint64_t at = 0; // in the program file Eden patches: the header's 0x100 bytes, then memory
    std::vector<std::uint8_t> bytes;
};
using Patch = std::map<std::string, std::vector<Range>>; // by build ID (16 hex digits, upper case)

inline std::string ShortId(std::string_view id) {
    std::string out(id.substr(0, 16));
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    while (out.size() < 16) out += '0';
    return out;
}

inline void ParseIps(std::string_view data, std::vector<Range>& out) {
    const bool wide = data.starts_with("IPS32");
    if (!wide && !data.starts_with("PATCH")) return;
    std::size_t at = 5;
    const std::size_t address = wide ? 4 : 3;
    const std::string_view end = wide ? "EEOF" : "EOF";
    const auto number = [&](std::size_t count) {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < count; ++i) value = value << 8 | static_cast<unsigned char>(data[at++]);
        return value;
    };
    while (at + address <= data.size() && data.substr(at, end.size()) != end && out.size() < 100000) {
        Range range;
        range.at = number(address);
        if (at + 2 > data.size()) return;
        std::size_t size = number(2);
        if (size == 0) { // a run of one byte
            if (at + 3 > data.size()) return;
            size = number(2);
            range.bytes.assign(size, static_cast<std::uint8_t>(number(1)));
        } else {
            if (at + size > data.size()) return;
            range.bytes.assign(data.begin() + at, data.begin() + at + size);
            at += size;
        }
        out.push_back(std::move(range));
    }
}

inline int HexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// A .pchtxt, read as Eden's IPSwitch reader reads it: "@nsobid-", "@enabled"/"@disabled",
// "@flag offset_shift", then "offset value" with the value as hex bytes or a "string".
inline void ParsePchtxt(std::string_view text, Patch& out) {
    std::string id;
    std::uint64_t shift = 0;
    bool on = false, little = true;
    std::size_t count = 0;
    for (std::size_t from = 0; from < text.size() && count < 100000;) {
        std::size_t end = text.find_first_of("\r\n", from);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(from, end - from);
        from = end + 1;
        // Comments: from a '/' that is not inside a quoted text.
        char quote = 0;
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (quote && line[i] == '\\') ++i;
            else if (quote) quote = line[i] == quote ? 0 : quote;
            else if (line[i] == '"' || line[i] == '\'') quote = line[i];
            else if (line[i] == '/') { line = line.substr(0, i); break; }
        }
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.remove_suffix(1);
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front()))) line.remove_prefix(1);
        if (line.starts_with("@")) {
            const std::string flag = Mods::Lower(line);
            if (flag.starts_with("@nsobid-")) id = ShortId(line.substr(8));
            else if (flag.starts_with("@flag offset_shift"))
                shift = std::strtoll(std::string(line.substr(std::min<std::size_t>(19, line.size()))).c_str(), nullptr, 0);
            else if (flag.starts_with("@enabled")) on = true;
            else if (flag.starts_with("@disabled")) on = false;
            else if (flag.starts_with("@little-endian")) little = true;
            else if (flag.starts_with("@big-endian")) little = false;
            else if (flag.starts_with("@stop")) break;
            continue;
        }
        if (!on || id.empty()) continue;
        std::size_t i = 0;
        std::uint64_t offset = 0;
        for (; i < line.size() && HexDigit(line[i]) >= 0; ++i) offset = offset << 4 | HexDigit(line[i]);
        if (i == 0 || i > 16 || i >= line.size() || (line[i] != ' ' && line[i] != '\t')) continue;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= line.size()) continue;
        Range range{static_cast<std::uint32_t>(offset + shift), {}};
        if (line[i] == '"' || line[i] == '\'') {
            const char close = line[i];
            for (++i; i < line.size() && line[i] != close; ++i) {
                char c = line[i];
                if (c == '\\' && i + 1 < line.size()) {
                    c = line[++i];
                    static constexpr std::string_view kFrom = "abefnrtv", kTo = "\a\b\x1b\f\n\r\t\v";
                    if (const std::size_t at = kFrom.find(c); at != std::string_view::npos) c = kTo[at];
                }
                range.bytes.push_back(static_cast<std::uint8_t>(c));
            }
        } else {
            const std::size_t first = i;
            while (i < line.size() && HexDigit(line[i]) >= 0) ++i;
            if (i != line.size() || (i - first) % 2) continue; // (credits, not a record)
            for (std::size_t k = first; k < i; k += 2)
                range.bytes.push_back(static_cast<std::uint8_t>(HexDigit(line[k]) << 4 | HexDigit(line[k + 1])));
            if (!little) std::reverse(range.bytes.begin(), range.bytes.end());
        }
        if (!range.bytes.empty()) out[id].push_back(std::move(range)), ++count;
    }
}

// ---- cheat codes ----

struct Place {
    std::uint8_t memory = 0;          // 0 main, 1 heap, 2 alias, 3 aslr
    std::vector<std::uint64_t> chain; // one: an address; more: pointers followed, the offset at each
};
struct Condition {
    std::uint32_t buttons = 0; // held; 0: a value in memory
    std::uint64_t place = 0, value = 0;
    std::uint8_t memory = 0, width = 0, how = 0; // 1 >, 2 >=, 3 <, 4 <=, 5 ==, 6 !=; 0: not known
    bool operator==(const Condition&) const = default;
};
struct Write {
    Place place;
    std::uint8_t width = 0;
    std::optional<std::uint64_t> value; // none: computed while it runs
    std::vector<Condition> when;
};

// Never both at once: the same value in memory asked for two different things.
inline bool Exclusive(const std::vector<Condition>& a, const std::vector<Condition>& b) {
    for (const Condition& x : a)
        for (const Condition& y : b) {
            if (x.buttons || y.buttons || !x.how || !y.how || x.memory != y.memory || x.place != y.place ||
                x.width != y.width)
                continue;
            if (x.how == 5 && y.how == 5 && x.value != y.value) return true;
            if (((x.how == 5 && y.how == 6) || (x.how == 6 && y.how == 5)) && x.value == y.value) return true;
        }
    return false;
}

class Registers {
public:
    struct Value {
        enum class Is : std::uint8_t { unknown, number, pointer } is = Is::unknown;
        std::uint64_t number = 0;
        Place place; // pointer: the value is chain's last plus what the pointers before lead to
    };
    Value r[16];
    // What the VM starts with: every register 0.
    static Registers Start() {
        Registers out;
        for (Value& value : out.r) value.is = Value::Is::number;
        return out;
    }
};

// The writes of one cheat's code, with `registers` as it starts (and left as it ends).
inline void ReadCheat(const std::vector<std::uint32_t>& code, Registers& registers, std::vector<Write>& out) {
    std::vector<Condition> when;
    using Is = Registers::Value::Is;
    std::size_t at = 0;
    bool broken = false;
    const auto next = [&]() -> std::uint32_t {
        if (at >= code.size()) return broken = true, 0;
        return code[at++];
    };
    const auto wide = [&](unsigned width) -> std::uint64_t {
        const std::uint64_t first = next();
        return width == 8 ? first << 32 | next() : width == 1 ? (first & 0xFF) : width == 2 ? (first & 0xFFFF) : first;
    };
    const auto valid = [](unsigned width) { return width == 1 || width == 2 || width == 4 || width == 8; };
    const auto store = [&](Place place, unsigned width, std::optional<std::uint64_t> value) {
        if (valid(width) && out.size() < 200000)
            out.push_back({std::move(place), static_cast<std::uint8_t>(width), value, when});
    };
    const auto open = [&](Condition condition) { if (when.size() < 64) when.push_back(condition); };
    while (at < code.size() && !broken) {
        const std::uint32_t first = next();
        unsigned type = first >> 28;
        if (type >= 0xC) type = type << 4 | (first >> 24 & 0xF);
        if (type >= 0xF0) type = type << 4 | (first >> 20 & 0xF);
        const unsigned t = first >> 24 & 0xF, m = first >> 20 & 0xF, x = first >> 16 & 0xF;
        const std::uint64_t high = static_cast<std::uint64_t>(first & 0xFF) << 32;
        switch (type) {
        case 0x0: { // store to an address
            const std::uint64_t address = high | next();
            const std::uint64_t value = wide(t);
            const Registers::Value& offset = registers.r[x];
            if (broken) break;
            // (a register nothing was put in is 0 when the VM starts)
            if (offset.is == Is::number) store({static_cast<std::uint8_t>(m), {address + offset.number}}, t, value);
            else if (offset.is == Is::pointer) {
                Place place = offset.place;
                place.chain.back() += address;
                store(place, t, value);
            }
            break;
        }
        case 0x1: { // if a value in memory
            const std::uint64_t address = high | next();
            const std::uint64_t value = wide(t);
            open({0, address, value, static_cast<std::uint8_t>(m), static_cast<std::uint8_t>(t),
                  static_cast<std::uint8_t>(x)});
            break;
        }
        case 0x2: // end of an "if", or "else"
            if (when.empty()) break;
            if (t == 1) when.back().how = 0; // the other way round: not worked out
            else when.pop_back();
            break;
        case 0x3: // a loop: its body is read once, its counter is not known
            if (t == 0) (void)next();
            registers.r[m] = {};
            break;
        case 0x4: {
            const std::uint64_t upper = next();
            registers.r[x] = {Is::number, upper << 32 | next(), {}};
            break;
        }
        case 0x5: { // load a register from memory
            const std::uint64_t address = high | next();
            Registers::Value& reg = registers.r[x];
            if (first >> 12 & 0xF) { // from the register's own address
                if (reg.is == Is::pointer && reg.place.chain.size() < 16) {
                    reg.place.chain.back() += address;
                    reg.place.chain.push_back(0);
                } else if (reg.is == Is::number) {
                    reg = {Is::pointer, 0, {0, {reg.number + address, 0}}}; // (an absolute address: main's)
                } else {
                    reg = {};
                }
            } else {
                reg = {Is::pointer, 0, {static_cast<std::uint8_t>(m), {address, 0}}};
            }
            break;
        }
        case 0x6: { // store a number to a register's address
            const std::uint64_t upper = next();
            const std::uint64_t value = upper << 32 | next();
            Registers::Value& reg = registers.r[x];
            const Registers::Value offset = first >> 8 & 0xF ? registers.r[first >> 4 & 0xF]
                                                             : Registers::Value{Is::number, 0, {}};
            if (reg.is == Is::pointer && offset.is == Is::number) {
                Place place = reg.place;
                place.chain.back() += offset.number;
                store(place, t, t >= 8 ? value : value & ((1ull << (t * 8)) - 1));
                if (first >> 12 & 0xF) reg.place.chain.back() += t;
            }
            break;
        }
        case 0x7: { // arithmetic with a number
            const std::uint64_t value = next();
            Registers::Value& reg = registers.r[x];
            const unsigned op = first >> 12 & 0xF;
            if (reg.is == Is::number && op <= 1) reg.number += op == 0 ? value : ~value + 1;
            else if (reg.is == Is::pointer && op <= 1) reg.place.chain.back() += op == 0 ? value : ~value + 1;
            else reg = {};
            break;
        }
        case 0x8: // if buttons are held
            open({first & 0x0FFFFFFF, 0, 0, 0, 0, 0});
            break;
        case 0x9: { // arithmetic between registers
            const unsigned op = m, to = x, one = first >> 12 & 0xF;
            const bool immediate = first >> 8 & 0xF;
            Registers::Value left = registers.r[one], right;
            if (immediate) right = {Is::number, wide(t), {}};
            else right = registers.r[first >> 4 & 0xF];
            Registers::Value result;
            if (op == 9) result = left; // a copy
            else if (op <= 1 && right.is == Is::number && left.is == Is::number)
                result = {Is::number, op == 0 ? left.number + right.number : left.number - right.number, {}};
            else if (op <= 1 && right.is == Is::number && left.is == Is::pointer) {
                result = left;
                result.place.chain.back() += op == 0 ? right.number : ~right.number + 1;
            }
            registers.r[to] = result;
            break;
        }
        case 0xA: { // store a register to an address
            const unsigned source = m, address = x, how = first >> 8 & 0xF, other = first >> 4 & 0xF;
            std::uint64_t relative = 0;
            std::uint8_t memory = 0;
            if (how == 2 || how == 4 || how == 5) relative = static_cast<std::uint64_t>(first & 0xF) << 32 | next();
            if (how >= 3) memory = static_cast<std::uint8_t>(other);
            const Registers::Value value = registers.r[source];
            const std::optional<std::uint64_t> known =
                value.is == Is::number ? std::optional<std::uint64_t>{value.number} : std::nullopt;
            Registers::Value& base = registers.r[address];
            std::optional<Place> place;
            if (how == 4) place = Place{memory, {relative}};
            else if ((how == 3 || how == 5) && base.is == Is::number)
                place = Place{memory, {base.number + relative}};
            else if (how <= 2 && base.is == Is::pointer) {
                place = base.place;
                if (how == 2) place->chain.back() += relative;
                if (how == 1) {
                    if (registers.r[other].is == Is::number) place->chain.back() += registers.r[other].number;
                    else place.reset();
                }
            }
            if (place) store(*place, t, known);
            if ((first >> 12 & 0xF) && base.is == Is::pointer) base.place.chain.back() += t;
            break;
        }
        case 0xC0: { // if a register compares
            const unsigned width = m, how = first >> 8 & 0xF;
            if (how == 4) (void)wide(width);
            else if (how == 0 || how == 2) (void)next();
            open({0, 0, 0, 0, 0, 0});
            break;
        }
        case 0xC1: // save and restore registers
        case 0xC2:
        case 0xC3:
            if (type == 0xC1) registers.r[x] = {};
            if (type == 0xC2)
                for (unsigned i = 0; i < 16; ++i)
                    if (first >> i & 1) registers.r[i] = {};
            if (type == 0xC3) registers.r[first & 0xF] = {};
            break;
        case 0xFF0: // pause, resume
        case 0xFF1:
            break;
        case 0xFFF: { // log
            const unsigned how = first >> 8 & 0xF;
            if (how == 0 || how == 2) (void)next();
            break;
        }
        default: broken = true; // (the VM stops here too)
        }
    }
}

struct CheatCode {
    std::string name; // "": the master code, which runs whenever the file's cheats do
    std::vector<std::uint32_t> code;
};

// A cheat file as Eden's parser reads it: "{master}", "[name]", then 8-digit words.
inline std::vector<CheatCode> ParseCheatFile(std::string_view data) {
    std::vector<CheatCode> out;
    for (std::size_t i = 0; i < data.size(); ++i) {
        const char c = data[i];
        if (std::isspace(static_cast<unsigned char>(c))) continue;
        if (c == '[' || c == '{') {
            const std::size_t end = data.find(c == '[' ? ']' : '}', i + 1);
            if (end == std::string_view::npos || out.size() > 20000) return {};
            out.push_back({c == '{' ? std::string{} : std::string(data.substr(i + 1, end - i - 1)), {}});
            i = end;
            continue;
        }
        if (out.empty() || i + 8 > data.size() || out.back().code.size() >= 0x400) return {};
        std::uint32_t word = 0;
        for (std::size_t j = 0; j < 8; ++j) {
            const int digit = HexDigit(data[i + j]);
            if (digit < 0) return {};
            word = word << 4 | static_cast<std::uint32_t>(digit);
        }
        out.back().code.push_back(word);
        i += 7;
    }
    return out;
}

// ---- a mod's files ----

struct File {
    std::string path; // on the disk
    std::uint64_t size = 0;
};
struct Contents {
    std::map<std::string, File> files;    // romfs and romfslite together, by the path in the game (lower case)
    std::map<std::string, File> extended; // romfs_ext
    std::map<std::string, File> programs; // exefs' files that are no patches, by name
    Patch patches;
    // build ID -> the cheats of that file, their writes worked out
    std::map<std::string, std::map<std::string, std::vector<Write>>> cheats;
};

// ---- the check ----

// Reads and keeps what it read, by each file's size and time: asked again it reads only what changed.
class Checker {
public:
    std::atomic<bool> stop{false}; // set: a check under way ends early, what it says is dropped

    std::vector<Clash> Check(const std::vector<Input>& inputs) {
        std::vector<Input> items = inputs;
        if (!inputs.empty()) shared_ = inputs.front().shared;
        // Eden's order: by folder name.
        std::sort(items.begin(), items.end(), [](const Input& a, const Input& b) { return a.mod < b.mod; });
        std::vector<Contents> all;
        all.reserve(items.size());
        for (const Input& input : items) all.push_back(stop ? Contents{} : Read(input));
        found_.clear();
        Files(items, all, &Contents::files, Kind::file);
        Files(items, all, &Contents::extended, Kind::file);
        Files(items, all, &Contents::programs, Kind::program);
        PatchBytes(items, all);
        Names(items);
        CheatWrites(items, all);
        std::vector<Clash> out;
        for (auto& [who, clash] : found_) out.push_back(std::move(clash));
        return out;
    }

private:
    struct Stamp {
        std::uint64_t size = 0;
        std::int64_t time = 0;
        bool operator==(const Stamp&) const = default;
    };
    static Stamp StampOf(const std::string& path) {
        struct stat info {};
        if (::stat(path.c_str(), &info) != 0) return {};
        return {static_cast<std::uint64_t>(info.st_size), static_cast<std::int64_t>(info.st_mtime)};
    }
    static std::string Whole(const std::string& path, std::size_t most) {
        std::string data;
        std::FILE* file = std::fopen(path.c_str(), "rb");
        if (!file) return data;
        char buffer[1 << 14];
        for (std::size_t got; data.size() <= most && (got = std::fread(buffer, 1, sizeof(buffer), file)) > 0;)
            data.append(buffer, got);
        std::fclose(file);
        if (data.size() > most) data.clear();
        return data;
    }

    std::string shared_;
    void Walk(const fs::path& folder, const std::string& under, std::map<std::string, File>& out, int depth) {
        if (depth > 32 || stop) return;
        for (const auto& entry : Mods::ListFolder(folder)) {
            const std::string file = entry.path().filename().string(), name = under + Mods::Lower(file);
            if (Mods::IsFolder(entry)) Walk(entry.path(), name + "/", out, depth + 1);
            else if (out.size() >= 100000) continue;
            // A compressed file (mods_pack.h) is the one it stands for; a plain one beside it counts.
            else if (const auto packed = Packed::Parse(file)) {
                const auto [at, fresh] = out.try_emplace(under + Mods::Lower(packed->real), File{entry.path().string(), 0});
                if (!fresh && packed->sum.empty() && at->second.path.ends_with(Packed::kSharedEnding)) at->second.path = entry.path().string();
            }
            else out.insert_or_assign(name, File{entry.path().string(), 0});
        }
    }

    struct Parsed {
        Stamp stamp;
        Patch patch;
        std::map<std::string, std::vector<Write>> cheats;
    };
    const Parsed& Patched(const std::string& path, const std::string& extension) {
        Parsed& kept = parsed_[path];
        const Stamp stamp = StampOf(path);
        if (kept.stamp == stamp && stamp.time != 0) return kept;
        kept = {stamp, {}, {}};
        const std::string data = Whole(path, 16u << 20);
        if (extension == ".pchtxt") ParsePchtxt(data, kept.patch);
        else if (const std::string key = Mods::PatchKey(path); !key.empty()) ParseIps(data, kept.patch[ShortId(key)]);
        return kept;
    }
    const Parsed& CheatsOf(const std::string& path) {
        Parsed& kept = parsed_[path];
        const Stamp stamp = StampOf(path);
        if (kept.stamp == stamp && stamp.time != 0) return kept;
        kept = {stamp, {}, {}};
        Registers start = Registers::Start();
        for (const CheatCode& cheat : ParseCheatFile(Whole(path, 4u << 20))) {
            Registers registers = start;
            std::vector<Write>& writes = kept.cheats[cheat.name];
            ReadCheat(cheat.code, registers, writes);
            if (cheat.name.empty()) start = registers; // what the master code loads, the others see
        }
        return kept;
    }

    Contents Read(const Input& input) {
        Contents out;
        const auto cheat_file = [&](const fs::path& file) {
            const std::string id = ShortId(file.stem().string());
            for (const auto& [name, writes] : CheatsOf(file.string()).cheats) {
                auto& into = out.cheats[id][name];
                into.insert(into.end(), writes.begin(), writes.end());
            }
        };
        const auto patch_file = [&](const std::string& path) {
            const std::string extension = Mods::Lower(fs::path(path).extension().string());
            for (const auto& [id, ranges] : Patched(path, extension).patch) {
                auto& into = out.patches[id];
                into.insert(into.end(), ranges.begin(), ranges.end());
            }
        };
        for (const std::string& path : input.patches) patch_file(path);
        std::error_code error;
        if (!fs::is_directory(input.folder, error)) return out; // (a loose cheat file names no build)
        for (const auto& part : Mods::ListFolder(input.folder)) {
            if (!Mods::IsFolder(part)) continue;
            const std::string name = Mods::Lower(part.path().filename().string());
            if (name == "romfs" || name == "romfslite") Walk(part.path(), "", out.files, 0);
            else if (name == "romfs_ext") Walk(part.path(), "", out.extended, 0);
            else if (name == "exefs") {
                for (const auto& entry : Mods::ListFolder(part.path())) {
                    if (Mods::IsFolder(entry)) continue;
                    const std::string extension = Mods::Lower(entry.path().extension().string());
                    if (extension == ".ips" || extension == ".pchtxt") {
                        patch_file(entry.path().string());
                    } else {
                        out.programs.emplace(Mods::Lower(entry.path().filename().string()),
                                             File{entry.path().string(), 0});
                    }
                }
            } else if (name == "cheats" && input.run_cheats) {
                for (const auto& entry : Mods::ListFolder(part.path()))
                    if (!Mods::IsFolder(entry) && Mods::Lower(entry.path().extension().string()) == ".txt")
                        cheat_file(entry.path());
            }
        }
        return out;
    }

    // Whether two files hold the same: sizes first, then a sum of each, kept while it does not change.
    bool Same(const std::string& a, const std::string& b) {
        const Stamp x = StampOf(a), y = StampOf(b);
        const auto one = Packed::Parse(FileName(a)), two = Packed::Parse(FileName(b));
        if (one && two && !one->sum.empty() && !two->sum.empty()) return one->sum == two->sum;
        return RealSize(a, x) == RealSize(b, y) && Sum(a, x) == Sum(b, y);
    }
    static std::string_view FileName(std::string_view path) { return path.substr(path.find_last_of('/') + 1); }
    // A compressed file (mods_pack.h) is compared by what it holds.
    static std::uint64_t RealSize(const std::string& path, const Stamp& stamp) {
        const auto packed = Packed::Parse(FileName(path));
        return packed ? packed->size : stamp.size;
    }
    // Hands the content over, part by part.
    template <class Take> void Parts(const std::string& path, const Stamp& stamp, const Take& take) {
        const auto packed = Packed::Parse(FileName(path));
        const std::string from = packed && !packed->sum.empty() ? shared_ + "/" + Packed::Make(packed->sum, packed->size) : path;
        std::FILE* file = std::fopen(from.c_str(), "rb");
        if (!file) return;
        std::vector<unsigned char> buffer(1u << 16);
        if (packed) {
            buffer.resize(Packed::kFrame);
            Packed::Reader reader([file](void* data, std::size_t size, std::uint64_t offset) {
                return ::fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0 && std::fread(data, 1, size, file) == size;
            }, from == path ? stamp.size : StampOf(from).size, packed->size);
            std::uint64_t at = 0;
            for (std::size_t got; !stop && (got = reader.Read(buffer.data(), buffer.size(), at)) > 0; at += got) take(buffer.data(), got);
        } else {
            for (std::size_t got; !stop && (got = std::fread(buffer.data(), 1, buffer.size(), file)) > 0;) take(buffer.data(), got);
        }
        std::fclose(file);
    }
    std::pair<std::uint64_t, std::uint64_t> Sum(const std::string& path, const Stamp& stamp) {
        auto& kept = sums_[path];
        if (kept.first == stamp && stamp.time != 0) return kept.second;
        std::uint64_t one = 0xcbf29ce484222325ull, two = 0x9e3779b97f4a7c15ull;
        Parts(path, stamp, [&](const unsigned char* data, std::size_t size) {
            for (std::size_t i = 0; i < size; ++i) {
                one = (one ^ data[i]) * 0x100000001b3ull;
                two = (two + data[i] + 1) * 0xff51afd7ed558ccdull;
            }
        });
        kept = {stop ? Stamp{} : stamp, {one, two}}; // (a sum cut short is not kept)
        return kept.second;
    }

    // Kept per item: the certain one before a "may", else the first.
    void Note(const Input& who, const std::string& cheat, const Input& other, const std::string& other_cheat,
              bool certain, Kind kind, const std::string& detail, bool other_wins) {
        const auto key = std::make_pair(who.mod, cheat);
        const auto [at, fresh] = found_.try_emplace(key);
        Clash& kept = at->second;
        if (fresh || (certain && !kept.certain)) {
            auto others = std::move(kept.others);
            kept = {who.mod, cheat, other.mod, other_cheat, certain, kind, detail, other_wins, std::move(others)};
        }
        const std::pair<std::string, std::string> against{other.mod, other_cheat};
        if (certain && std::find(kept.others.begin(), kept.others.end(), against) == kept.others.end())
            kept.others.push_back(against);
    }
    // Both ways, for whichever of the two the other is on.
    void Pair(const Input& a, const std::string& a_cheat, bool a_on, const Input& b, const std::string& b_cheat,
              bool b_on, bool certain, Kind kind, const std::string& detail, int winner) { // winner: 1 a, 2 b, 0 neither
        if (b_on) Note(a, a_cheat, b, b_cheat, certain, kind, detail, winner == 2);
        if (a_on) Note(b, b_cheat, a, a_cheat, certain, kind, detail, winner == 1);
    }

    void Files(const std::vector<Input>& items, const std::vector<Contents>& all,
               std::map<std::string, File> Contents::*which, Kind kind) {
        std::map<std::string, std::vector<std::size_t>> by_path;
        for (std::size_t i = 0; i < all.size(); ++i)
            for (const auto& [path, file] : all[i].*which) by_path[path].push_back(i);
        for (const auto& [path, owners] : by_path) {
            if (owners.size() < 2) continue;
            // Against the ones that are on (the first of them by name is the one that counts).
            std::vector<std::size_t> on;
            for (const std::size_t i : owners)
                if (items[i].on) on.push_back(i);
            for (const std::size_t i : owners)
                for (const std::size_t j : on) {
                    if (i == j || Same((all[i].*which).at(path).path, (all[j].*which).at(path).path)) continue;
                    Note(items[i], {}, items[j], {}, true, kind, path, j < i);
                    break;
                }
        }
    }

    void PatchBytes(const std::vector<Input>& items, const std::vector<Contents>& all) {
        struct Byte {
            std::size_t item;
            std::uint8_t value;
        };
        // What the mods that are on put where, per build.
        std::map<std::string, std::map<std::uint64_t, std::vector<Byte>>> on;
        for (std::size_t i = 0; i < all.size(); ++i)
            if (items[i].on)
                for (const auto& [id, ranges] : all[i].patches)
                    for (const Range& range : ranges)
                        for (std::size_t k = 0; k < range.bytes.size() && k < (1u << 16); ++k)
                            on[id][range.at + k].push_back({i, range.bytes[k]});
        for (std::size_t i = 0; i < all.size(); ++i)
            for (const auto& [id, ranges] : all[i].patches) {
                const auto build = on.find(id);
                if (build == on.end()) continue;
                for (const Range& range : ranges)
                    for (std::size_t k = 0; k < range.bytes.size() && k < (1u << 16); ++k) {
                        const auto there = build->second.find(range.at + k);
                        if (there == build->second.end()) continue;
                        for (const Byte& byte : there->second)
                            if (byte.item != i && byte.value != range.bytes[k]) // later by name wins
                                Note(items[i], {}, items[byte.item], {}, true, Kind::patch, Hex(range.at + k), byte.item > i);
                    }
            }
    }

    static std::string Hex(std::uint64_t value) {
        char text[24];
        std::snprintf(text, sizeof(text), "0x%llX", static_cast<unsigned long long>(value));
        return text;
    }

    // The listed cheats of each mod, by the name both sides give them.
    void Names(const std::vector<Input>& items) {
        listed_.clear();
        for (const Input& input : items) {
            auto& names = listed_[&input];
            for (const auto& [name, on] : input.cheats) names.emplace(Eden::Cheats::Key(input.mod, name), std::make_pair(name, on));
        }
    }
    bool Chosen(const Input& input, const std::string& cheat) {
        if (!input.on) return false;
        // A mod with one cheat lists none: its switch is the cheat's. The master code runs with any
        // (the downloaded file's only with one that was chosen, cheats.h).
        if (cheat.empty() && input.mod == Eden::Cheats::kDatabaseMod)
            return std::any_of(input.cheats.begin(), input.cheats.end(), [](const auto& one) { return one.second; });
        if (input.cheats.empty() || cheat.empty()) return true;
        const auto& names = listed_[&input];
        const auto found = names.find(Eden::Cheats::Key(input.mod, cheat));
        return found != names.end() && found->second.second;
    }
    // The name the lists show: the mod's own when it lists no cheats one by one.
    std::string Shown(const Input& input, const std::string& cheat) {
        const auto& names = listed_[&input];
        const auto found = names.find(Eden::Cheats::Key(input.mod, cheat));
        return found == names.end() ? std::string{} : found->second.first;
    }

    static std::string Where(const Place& place) {
        static constexpr const char* kMemory[] = {"main", "heap", "alias", "aslr"};
        std::string out = kMemory[place.memory < 4 ? place.memory : 0];
        for (std::size_t i = 0; i < place.chain.size(); ++i) out += (i == 0 ? "+" : " > +") + Hex(place.chain[i]);
        return out;
    }

    void CheatWrites(const std::vector<Input>& items, const std::vector<Contents>& all) {
        struct Ref {
            std::size_t item;
            const std::string* shown;
            const Write* write;
        };
        // The writes of what is on, by build and the pointers that lead there, sorted by the last offset.
        using Key = std::pair<std::string, std::vector<std::uint64_t>>;
        const auto key_of = [](const std::string& id, const Place& place) {
            Key key{id, place.chain};
            key.second.back() = place.memory;
            return key;
        };
        std::map<Key, std::multimap<std::uint64_t, Ref>> on;
        for (std::size_t i = 0; i < all.size(); ++i)
            for (const auto& [id, cheats] : all[i].cheats)
                for (const auto& [name, writes] : cheats) {
                    if (!Chosen(items[i], name)) continue;
                    const std::string* shown = &*names_.insert(Shown(items[i], name)).first;
                    for (const Write& write : writes)
                        on[key_of(id, write.place)].emplace(write.place.chain.back(), Ref{i, shown, &write});
                }
        std::size_t budget = 4'000'000; // (files that write one place thousands of times)
        for (std::size_t i = 0; i < all.size(); ++i) {
            for (const auto& [id, cheats] : all[i].cheats) {
                // A mod that replaces the program: the codes were made for the one it replaces.
                for (std::size_t j = 0; j < all.size(); ++j) {
                    if (i == j || !all[j].programs.contains("main")) continue;
                    for (const auto& [name, writes] : cheats)
                        Pair(items[i], Shown(items[i], name), Chosen(items[i], name), items[j], {}, items[j].on, false,
                             Kind::replaced_program, "main", 0);
                }
                for (const auto& [name, writes] : cheats) {
                    const std::string shown = Shown(items[i], name);
                    const bool chosen = Chosen(items[i], name);
                    for (const Write& write : writes) {
                        const auto there = on.find(key_of(id, write.place));
                        if (there != on.end()) {
                            const std::uint64_t at = write.place.chain.back();
                            for (auto it = there->second.lower_bound(at >= 7 ? at - 7 : 0);
                                 it != there->second.end() && it->first < at + write.width && budget > 0; ++it, --budget) {
                                const Ref& ref = it->second;
                                // Not itself, and not the other cheats of its own file: its author's.
                                if (ref.item == i || it->first + ref.write->width <= at) continue;
                                if (Exclusive(write.when, ref.write->when) || SameBytes(write, *ref.write)) continue;
                                const bool certain = write.when.empty() && ref.write->when.empty() && write.value &&
                                                     ref.write->value;
                                Pair(items[i], shown, chosen, items[ref.item], *ref.shown, true,
                                     certain, Kind::cheat_write, Where(write.place), 0);
                            }
                        }
                        // Code a patch changes (main's first byte is 0x100 into the patched file).
                        if (write.place.memory != 0 || write.place.chain.size() != 1) continue;
                        const std::uint64_t begin = write.place.chain[0] + 0x100;
                        for (std::size_t j = 0; j < all.size(); ++j) {
                            if (j == i || (!chosen && !items[j].on)) continue;
                            const auto patch = all[j].patches.find(id);
                            if (patch == all[j].patches.end()) continue;
                            for (const Range& range : patch->second) {
                                bool differs = false;
                                for (unsigned k = 0; k < write.width; ++k) {
                                    const std::uint64_t byte = begin + k;
                                    if (byte < range.at || byte >= range.at + range.bytes.size()) continue;
                                    differs |= !write.value ||
                                               static_cast<std::uint8_t>(*write.value >> (8 * k)) != range.bytes[byte - range.at];
                                }
                                if (!differs) continue;
                                Pair(items[i], shown, chosen, items[j], {}, items[j].on,
                                     write.when.empty() && write.value.has_value(), Kind::cheat_patch,
                                     Where(write.place), 0);
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    // The same bytes where they overlap (both known).
    static bool SameBytes(const Write& a, const Write& b) {
        if (!a.value || !b.value) return false;
        const std::uint64_t x = a.place.chain.back(), y = b.place.chain.back();
        for (std::uint64_t at = std::max(x, y); at < std::min(x + a.width, y + b.width); ++at)
            if (static_cast<std::uint8_t>(*a.value >> (8 * (at - x))) != static_cast<std::uint8_t>(*b.value >> (8 * (at - y))))
                return false;
        return true;
    }

    std::map<std::string, Parsed> parsed_;
    std::map<const Input*, std::map<std::string, std::pair<std::string, bool>>> listed_;
    std::set<std::string> names_;
    std::map<std::string, std::pair<Stamp, std::pair<std::uint64_t, std::uint64_t>>> sums_;
    std::map<std::pair<std::string, std::string>, Clash> found_;
};

} // namespace Eden::Clashes
