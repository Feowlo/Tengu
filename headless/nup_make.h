// SPDX-License-Identifier: GPL-3.0-or-later
// For the checks of nup_slim.h, nup_join.h and the reader: a made-up .nup file, as the format has it.
#pragma once
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "nup_slim.h"

namespace Eden::NupMake {
using namespace Eden::NupSlim;

using Bytes = std::vector<std::uint8_t>;
using Files = std::map<std::string, Bytes>;
struct Part {
    int kind;
    std::uint32_t version;
    Files exefs, romfs; // "a/b": in folders
    std::uint64_t title = 0x77;
    Bytes meta = {}; // its records; empty: one that says nothing
};
inline std::mt19937_64 dice(7);
inline Bytes Random(std::size_t size) {
    Bytes out(size);
    for (auto& byte : out) byte = static_cast<std::uint8_t>(dice());
    return out;
}
inline Bytes ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
inline void WriteFile(const std::string& path, const Bytes& data) {
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}
template <class T> inline void Put(Bytes& out, const T& value) {
    const auto* from = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(), from, from + sizeof(value));
}

// Writes a .nup as the format has it.
inline void Make(const std::string& path, const std::vector<Part>& parts, bool joined = false) {
    std::string pool;
    std::vector<Dir> dirs;
    std::vector<File> files;
    std::vector<std::uint32_t> children;
    std::vector<Package> packages;
    Bytes blob;
    const auto name = [&](auto& record, const std::string& text) {
        record.name_offset = static_cast<std::uint32_t>(pool.size());
        record.name_length = static_cast<std::uint32_t>(text.size());
        pool += text;
    };
    const auto put = [&](const Bytes& data) {
        blob.resize((blob.size() + 15) / 16 * 16);
        const std::uint64_t at = blob.size();
        blob.insert(blob.end(), data.begin(), data.end());
        return at;
    };
    // (a child that is a file has kFile added until the number of folders is known)
    constexpr std::uint32_t kFile = 0x80000000;
    struct Tree {
        std::map<std::string, Tree> folders;
        std::map<std::string, const Bytes*> files;
    };
    const std::function<std::uint32_t(const std::string&, const Tree&)> folder = [&](const std::string& called, const Tree& tree) {
        const std::uint32_t index = static_cast<std::uint32_t>(dirs.size());
        dirs.emplace_back();
        std::vector<std::uint32_t> inside;
        for (const auto& [below, more] : tree.folders) inside.push_back(folder(below, more));
        for (const auto& [file_name, data] : tree.files) {
            File file{};
            name(file, file_name);
            file.size = file.extent_size = data->size();
            if (!data->empty()) file.extent_offset = put(*data);
            Toc::Digest(*data, file.sha256.data());
            inside.push_back(kFile | static_cast<std::uint32_t>(files.size()));
            files.push_back(file);
        }
        Dir dir{};
        name(dir, called);
        dir.first_child = static_cast<std::uint32_t>(children.size());
        dir.child_count = static_cast<std::uint32_t>(inside.size());
        children.insert(children.end(), inside.begin(), inside.end());
        dirs[index] = dir;
        return index;
    };
    for (const Part& part : parts) {
        std::uint32_t made[2];
        for (const Files* content : {&part.exefs, &part.romfs}) {
            Tree tree;
            for (const auto& [path_in, data] : *content) {
                Tree* at = &tree;
                std::size_t from = 0;
                for (std::size_t slash; (slash = path_in.find('/', from)) != std::string::npos; from = slash + 1) at = &at->folders[path_in.substr(from, slash - from)];
                at->files[path_in.substr(from)] = &data;
            }
            const bool code = content == &part.exefs;
            made[code ? 0 : 1] = folder(code ? "exefs" : "romfs", tree);
        }
        const std::uint32_t root = static_cast<std::uint32_t>(dirs.size());
        Dir top{};
        name(top, "package");
        top.first_child = static_cast<std::uint32_t>(children.size());
        top.child_count = 2;
        children.insert(children.end(), {made[0], made[1]});
        dirs.push_back(top);
        Bytes meta = part.meta;
        if (meta.empty()) { // one record, of the name of what it was made from
            meta = Random(40);
            const std::uint32_t record[2]{8, 32};
            std::memcpy(meta.data(), record, sizeof(record));
        }
        Package package{};
        package.title_id = part.title;
        package.root_dir = root;
        package.exefs_dir = made[0];
        package.romfs_dir = made[1];
        package.version = part.version;
        package.kind = static_cast<std::uint8_t>(part.kind);
        package.meta_offset = put(meta);
        package.meta_size = static_cast<std::uint32_t>(meta.size());
        packages.push_back(package);
    }
    for (std::uint32_t& child : children)
        if (child & kFile) child = (child & ~kFile) + static_cast<std::uint32_t>(dirs.size());
    TocHeader header{};
    header.magic = 0x01434F54;
    header.package_count = static_cast<std::uint32_t>(packages.size());
    header.dir_count = dirs.size();
    header.file_count = files.size();
    header.pool_offset = sizeof(header) + packages.size() * sizeof(Package) + dirs.size() * sizeof(Dir) +
                         files.size() * sizeof(File) + children.size() * 4;
    header.pool_size = pool.size();
    const std::uint64_t start = (sizeof(Superblock) + header.pool_offset + pool.size() + 15) / 16 * 16;
    Bytes toc;
    Put(toc, header);
    for (Package& p : packages) p.meta_offset += start, Put(toc, p);
    for (const Dir& d : dirs) Put(toc, d);
    for (File& f : files) {
        if (f.size != 0) f.extent_offset += start;
        Put(toc, f);
    }
    for (const std::uint32_t c : children) Put(toc, c);
    toc.insert(toc.end(), pool.begin(), pool.end());
    Superblock super{};
    std::memcpy(super.magic, "NUP\1", 4);
    super.header_size = 128;
    super.header_version = 1;
    super.toc_offset = 128;
    super.toc_size = toc.size();
    Toc::Digest(toc, super.toc_sha256);
    super.blob_offset = start;
    super.file_size = start + blob.size();
    super.package_count = header.package_count;
    if (joined) std::memcpy(super.reserved, "joined1", 8);
    Bytes all;
    Put(all, super);
    all.insert(all.end(), toc.begin(), toc.end());
    all.resize(start);
    all.insert(all.end(), blob.begin(), blob.end());
    WriteFile(path, all);
}

} // namespace Eden::NupMake
