// SPDX-License-Identifier: GPL-3.0-or-later
// What kind of game package a file is: by its name's extension first (the fast path), else by
// its first bytes, so that a package whose name lost its extension ("KC8D DLC unlocker", as some
// downloads come) is read as what it is:
//   NSP (also NSZ): a PFS0 partition, "PFS0" at offset 0;
//   XCI (also XCZ): a card image, "HEAD" at offset 0x100.
// A NUP is only told by its extension (its readers know its own layout). Nothing here needs the
// emulator; metadata_bridge.cpp and the core's ExternalContentProvider (registered_cache.cpp) make
// the same check on their own files.
#pragma once
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace Eden::Package {

enum class Kind { none, nsp, xci, nup };

inline std::string LowerExtension(std::string_view name) {
    const std::size_t slash = name.find_last_of('/');
    const std::size_t dot = name.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    std::string extension(name.substr(dot + 1));
    for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return extension;
}

// By the name alone; none when its extension is not a package's.
inline Kind ByName(std::string_view name) {
    const std::string extension = LowerExtension(name);
    if (extension == "nsp" || extension == "nsz") return Kind::nsp;
    if (extension == "xci" || extension == "xcz") return Kind::xci;
    if (extension == "nup") return Kind::nup;
    return Kind::none;
}

// By the first bytes (at most 0x104 of them are read).
inline Kind ByMagic(const unsigned char* head, std::size_t size) {
    if (size >= 4 && std::memcmp(head, "PFS0", 4) == 0) return Kind::nsp;
    if (size >= 0x104 && std::memcmp(head + 0x100, "HEAD", 4) == 0) return Kind::xci;
    return Kind::none;
}

inline Kind Sniff(const std::string& path) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return Kind::none;
    unsigned char head[0x104];
    const std::size_t size = std::fread(head, 1, sizeof(head), file);
    std::fclose(file);
    return ByMagic(head, size);
}

// The extension when it names a package, else the file's first bytes. Files whose extension says
// what they are not (pictures, text, NCAs) are not opened.
inline bool Unopened(std::string_view extension) {
    static constexpr std::string_view kOthers[] = {"txt", "json", "jpg", "jpeg", "png", "tga", "bmp", "webp", "ini", "md",
                                                   "nfo", "nca", "ncz", "tik", "cert", "xml", "zip", "7z", "rar", "part",
                                                   "tmp", "new", "crdownload"};
    for (const std::string_view other : kOthers)
        if (extension == other) return true;
    return false;
}
inline Kind Of(const std::string& path) {
    if (const Kind named = ByName(path); named != Kind::none) return named;
    if (Unopened(LowerExtension(path))) return Kind::none;
    return Sniff(path);
}

} // namespace Eden::Package
