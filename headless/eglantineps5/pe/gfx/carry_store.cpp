// EglantinePS5 - Heaps of trophies that were laid, kept on the disk: the next time they are there at once.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/carry_store.hpp"

#include "pe/core/file.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

namespace pe::gfx
{

namespace
{

constexpr char kMark[8] = {'E', 'G', 'H', 'E', 'A', 'P', '0', '1'};
constexpr const char *kName = ".heap";

template <typename T> void put(std::string &out, const T &value)
{
    out.append(reinterpret_cast<const char *>(&value), sizeof(value));
}

// The next value; false when the file ends before it.
template <typename T> bool next(const std::string &in, std::size_t &at, T *value)
{
    if (in.size() - at < sizeof(*value))
        return false;
    std::memcpy(value, in.data() + at, sizeof(*value));
    at += sizeof(*value);
    return true;
}

bool sane(const std::array<float, 16> &m)
{
    return std::all_of(m.begin(), m.end(), [](float v) { return std::isfinite(v) && std::fabs(v) < 10.0f; });
}

} // namespace

std::uint64_t content_key(const void *data, std::size_t size, std::uint64_t from)
{
    const auto *const bytes = static_cast<const unsigned char *>(data);
    for (std::size_t i = 0; i < size; ++i)
        from = (from ^ bytes[i]) * 1099511628211u;
    return from;
}

std::uint64_t CarryStore::of(const HeapWish &wish) const
{
    std::string all;
    put(all, key_);
    put(all, kLaid);
    put(all, wish.count);
    put(all, wish.room);
    put(all, wish.size);
    put(all, wish.whole_game);
    for (const Placed &piece : wish.held)
    {
        put(all, piece.level);
        put(all, piece.matrix);
    }
    return content_key(all.data(), all.size());
}

std::string CarryStore::file(const HeapWish &wish) const
{
    std::string name = folder_ + "/";
    for (const int count : wish.count)
        name += std::to_string(count) + "-";
    return name + std::to_string(wish.room) + (wish.whole_game ? "-whole" : "") + kName;
}

// The mark, what it was laid for, lift, dome, how many, each one's level and matrix; and at the end the key of all that.
bool CarryStore::read(const HeapWish &wish, Heap *heap) const
{
    std::string bytes;
    if (folder_.empty() || !read_file(file(wish), &bytes, kMost))
        return false;
    std::size_t at = 0;
    std::uint64_t was = 0, whole = 0;
    char mark[sizeof(kMark)];
    std::uint32_t pieces = 0;
    Heap out;
    if (!next(bytes, at, &mark) || std::memcmp(mark, kMark, sizeof(kMark)) != 0 || !next(bytes, at, &was) || was != of(wish) ||
        !next(bytes, at, &out.lift) || !next(bytes, at, &out.inside) || !next(bytes, at, &pieces) || !std::isfinite(out.lift) || !sane(out.inside))
        return false;
    std::array<int, CarryFile::kLevels> count{};
    for (std::uint32_t i = 0; i < pieces; ++i)
    {
        Placed piece;
        std::uint8_t level = 0;
        std::array<float, 12> m{};
        if (!next(bytes, at, &level) || level >= count.size() || !next(bytes, at, &m))
            return false;
        piece.level = level;
        for (std::size_t column = 0; column < 4; ++column)
            for (std::size_t row = 0; row < 3; ++row)
                piece.matrix[column * 4 + row] = m[column * 3 + row];
        piece.matrix[15] = 1.0f;
        if (!sane(piece.matrix))
            return false;
        ++count[level];
        out.pieces.push_back(piece);
    }
    const std::size_t end = at;
    if (!next(bytes, at, &whole) || at != bytes.size() || whole != content_key(bytes.data(), end) || count != wish.count)
        return false;
    std::error_code error; // (used now: it goes last)
    std::filesystem::last_write_time(file(wish), std::filesystem::file_time_type::clock::now(), error);
    *heap = std::move(out);
    return true;
}

void CarryStore::write(const HeapWish &wish, const Heap &heap) const
{
    namespace fs = std::filesystem;
    if (folder_.empty() || heap.pieces.empty())
        return;
    std::string bytes(kMark, sizeof(kMark));
    put(bytes, of(wish));
    put(bytes, heap.lift);
    put(bytes, heap.inside);
    put(bytes, static_cast<std::uint32_t>(heap.pieces.size()));
    for (const Placed &piece : heap.pieces)
    {
        std::array<float, 12> m{};
        for (std::size_t column = 0; column < 4; ++column)
            for (std::size_t row = 0; row < 3; ++row)
                m[column * 3 + row] = piece.matrix[column * 4 + row];
        put(bytes, static_cast<std::uint8_t>(piece.level));
        put(bytes, m);
    }
    put(bytes, content_key(bytes.data(), bytes.size()));
    if (bytes.size() > kMost)
        return;
    std::error_code error;
    fs::create_directories(folder_, error);
    const std::string path = file(wish), staged = path + ".new";
    std::FILE *const out = std::fopen(staged.c_str(), "wb");
    if (out == nullptr)
        return;
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
    if (std::fclose(out) != 0 || !written || std::rename(staged.c_str(), path.c_str()) != 0)
    {
        (void)std::remove(staged.c_str());
        return;
    }
    // Only the last few stay, and nothing that was left half written.
    std::vector<std::pair<fs::file_time_type, fs::path>> kept;
    for (fs::directory_iterator each(folder_, error), end; !error && each != end; each.increment(error))
    {
        std::error_code none;
        if (each->path().extension() == ".new")
            fs::remove(each->path(), none);
        else if (each->path().extension() == kName && each->path() != fs::path(path))
            kept.emplace_back(each->last_write_time(none), each->path());
    }
    std::sort(kept.begin(), kept.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    for (std::size_t i = kFiles - 1; i < kept.size(); ++i)
        fs::remove(kept[i].second, error);
}

} // namespace pe::gfx
