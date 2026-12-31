// SPDX-License-Identifier: GPL-3.0-or-later
// The names of a mod's compressed files (packed_file.h, mods_pack.h), so a listing tells the real name and size
// without opening any:
//   <name>.<real size, hex>.tzs            the compressed file itself, in the folder the plain one was in
//   <name>.<real size, hex>.<SHA-256>.tzr  only says which file of kShared, the folder beside mods/, it is
//   <SHA-256>.<real size, hex>.tzs         such a file: one for the same content in several mods
// A mod with such files has kMark in its folder; only there does a name mean this.
#pragma once
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include <sys/stat.h>

namespace Eden::Packed {

inline constexpr std::string_view kEnding = ".tzs", kSharedEnding = ".tzr";
inline constexpr const char* kMark = "compressed-files.txt";
inline constexpr const char* kShared = "mods-shared";
inline constexpr std::size_t kSum = 64; // a SHA-256's digits
inline constexpr std::size_t kLongest = 160; // the longest name that still leaves room for a sum

struct Name {
    std::string real;
    std::uint64_t size = 0;
    std::string sum = {}; // set: the content is in kShared
};
inline bool IsSum(std::string_view text) {
    return text.size() == kSum && text.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
inline std::optional<Name> Parse(std::string_view file) {
    std::string sum;
    if (file.ends_with(kSharedEnding)) {
        file.remove_suffix(kSharedEnding.size());
        if (file.size() <= kSum + 1 || file[file.size() - kSum - 1] != '.' || !IsSum(file.substr(file.size() - kSum))) return std::nullopt;
        sum = file.substr(file.size() - kSum);
        file.remove_suffix(kSum + 1);
    } else if (file.ends_with(kEnding)) {
        file.remove_suffix(kEnding.size());
    } else {
        return std::nullopt;
    }
    const std::size_t dot = file.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0 || file.size() - dot - 1 == 0 || file.size() - dot - 1 > 15) return std::nullopt;
    Name name{std::string(file.substr(0, dot)), 0, std::move(sum)};
    for (const char c : file.substr(dot + 1)) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0) return std::nullopt;
        name.size = name.size << 4 | static_cast<std::uint64_t>(digit);
    }
    if (name.size == 0) return std::nullopt;
    return name;
}
// sum: for one that says which shared file it is.
inline std::string Make(const std::string& real, std::uint64_t size, const std::string& sum = {}) {
    char number[32];
    std::snprintf(number, sizeof(number), ".%llx", static_cast<unsigned long long>(size));
    return real + number + (sum.empty() ? std::string(kEnding) : "." + sum + std::string(kSharedEnding));
}
// The folder of the shared files that belongs to a mods folder.
inline std::string SharedFolder(const std::string& mods) {
    const std::size_t slash = mods.find_last_of('/');
    return (slash == std::string::npos ? std::string{"."} : mods.substr(0, slash)) + "/" + kShared;
}

// Whether a mod's folder may have compressed files.
inline bool Marked(const std::string& mod_folder) {
    struct stat info {};
    return !mod_folder.empty() && ::stat((mod_folder + "/" + kMark).c_str(), &info) == 0;
}

} // namespace Eden::Packed
