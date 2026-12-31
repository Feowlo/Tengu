// SPDX-License-Identifier: GPL-3.0-or-later
// An archive in several parts, known by its files' names: name.part1.rar ..., name.rar with
// name.r00 ..., name.7z.001 ... (or .zip.001), and name.z01 ... with name.zip. All of them are
// needed before anything is unpacked.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace Eden::ModParts {

// none: one whole file. rar: volumes, read one after the other. joined: pieces of one file.
enum class Scheme { none, rar, joined };

struct Part {
    Scheme scheme = Scheme::none;
    std::string key; // the same for all parts of one archive, lower case
    int number = 0;  // its place; kLast: the piece that closes it (name.zip of name.z01)
};
inline constexpr int kLast = 1 << 20;

inline bool Digits(const std::string& text) {
    return !text.empty() && text.size() <= 4 &&
           std::all_of(text.begin(), text.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
}

inline std::string Lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// A file's place among parts, by its own name. A plain .zip or .rar says nothing by itself: it is
// part of a set only when the others are there (SetOf).
inline Part PartOf(const std::string& name) {
    const std::string low = Lower(name);
    const std::size_t dot = low.find_last_of('.');
    if (dot == std::string::npos) return {};
    const std::string stem = low.substr(0, dot), end = low.substr(dot + 1);
    if (end == "rar") {
        const std::size_t before = stem.find_last_of('.');
        if (before != std::string::npos && stem.compare(before + 1, 4, "part") == 0 && Digits(stem.substr(before + 5)))
            return {Scheme::rar, stem.substr(0, before) + ".part.rar", std::stoi(stem.substr(before + 5))};
        return {};
    }
    if (end.size() == 3 && end[0] == 'r' && Digits(end.substr(1)))
        return {Scheme::rar, stem + ".rar", std::stoi(end.substr(1)) + 2};
    if (end.size() == 3 && end[0] == 'z' && Digits(end.substr(1)))
        return {Scheme::joined, stem + ".zip", std::stoi(end.substr(1))};
    if (end.size() == 3 && Digits(end)) return {Scheme::joined, stem, std::stoi(end)};
    return {};
}

struct Set {
    Scheme scheme = Scheme::none;
    std::vector<std::size_t> files; // in the order they are read
    std::string missing;            // the name of the first part that is not in the list
};

// The set the file at `chosen` belongs to, among the names of one list.
inline Set SetOf(const std::vector<std::string>& names, std::size_t chosen) {
    Part wanted = PartOf(names[chosen]);
    if (wanted.scheme == Scheme::none) { // name.rar or name.zip that opens or closes a set
        const std::string self = Lower(names[chosen]);
        for (const std::string& other : names)
            if (const Part part = PartOf(other); part.scheme != Scheme::none && part.key == self) wanted = part;
        if (wanted.scheme == Scheme::none) return {Scheme::none, {chosen}, {}};
    }
    const bool z = wanted.scheme == Scheme::joined && wanted.key.ends_with(".zip") &&
                   std::any_of(names.begin(), names.end(), [&](const std::string& name) {
                       const Part part = PartOf(name);
                       const std::string low = Lower(name);
                       return part.key == wanted.key && low.size() > 3 && low[low.size() - 3] == 'z';
                   });
    std::map<int, std::size_t> found;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const Part part = PartOf(names[i]);
        if (part.scheme == wanted.scheme && part.key == wanted.key) found.emplace(part.number, i);
        else if (part.scheme == Scheme::none && Lower(names[i]) == wanted.key)
            found.emplace(wanted.scheme == Scheme::rar ? 1 : kLast, i);
    }
    Set set{wanted.scheme, {}, {}};
    // What a part of this set is called, for the one that is missing.
    const auto named = [&](int number) {
        const std::string& like = names[chosen];
        const std::string stem = like.substr(0, like.find_last_of('.'));
        const std::string digits = std::to_string(number);
        if (wanted.key.ends_with(".part.rar"))
            return stem.substr(0, stem.find_last_of('.')) + ".part" + digits + ".rar";
        if (wanted.scheme == Scheme::rar) {
            if (number == 1) return stem + ".rar";
            return stem + (number < 12 ? ".r0" : ".r") + std::to_string(number - 2);
        }
        if (number == kLast) return stem + ".zip";
        if (z) return stem + (number < 10 ? ".z0" : ".z") + digits;
        return stem + "." + std::string(digits.size() < 3 ? 3 - digits.size() : 0, '0') + digits;
    };
    int next = 1;
    for (const auto& [number, index] : found) {
        if (number != kLast && number != next && set.missing.empty()) set.missing = named(next);
        next = number + 1;
        set.files.push_back(index);
    }
    if (z && !found.contains(kLast) && set.missing.empty()) set.missing = named(kLast);
    return set;
}

} // namespace Eden::ModParts
