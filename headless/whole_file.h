// SPDX-License-Identifier: GPL-3.0-or-later
// Whether a file is whole, as far as it says itself what it holds. `damaged` only where its own numbers cannot be true:
// it is shorter than it says, or its content does not match the checksum it carries. What is not known is `good`.
//
// Content: a mod's files (Yaz0, zstd, SARC, BYAML). Container: a game, update or DLC (.nsp, .xci, .nup): its tables, and
// with `sums` everything in a .nup, against the checksums in its table. (Not against the names of a .nsp's or .xci's
// parts, which are checksums too: whoever makes such files changes parts and leaves their names, and the games run.)
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <zstd.h>

#include "byaml_lists.h"
#include "disk_files.h"
#include "nup_slim.h"
#include "package_kind.h"
#include "update_check/self_update_sha256.h"

namespace Eden::WholeFile {

enum class State {
    good,
    damaged,
    unread,  // it could not be read: nothing is said about it
    stopped,
};
struct Source {
    std::uint64_t size = 0;
    std::function<bool(void*, std::size_t, std::uint64_t)> read; // all of it, or false
    std::function<bool()> stop{};
    std::function<void(std::uint64_t)> passed{}; // bytes just read
};

namespace detail {
inline constexpr std::size_t kStep = 1u << 20;
inline std::uint32_t Number(const unsigned char* at, int size, bool little) {
    std::uint32_t value = 0;
    for (int i = 0; i < size; ++i) value |= std::uint32_t{at[i]} << 8 * (little ? i : size - 1 - i);
    return value;
}
inline std::uint64_t Long(const unsigned char* at) { return Number(at, 4, true) | std::uint64_t{Number(at + 4, 4, true)} << 32; }

// One byte after the other.
class Stream {
public:
    Stream(const Source& from, std::uint64_t at) : from_(from), at_(at) {}
    // -1: no more (state says why).
    int Next() {
        if (place_ == held_.size() && !Fill()) return -1;
        return held_[place_++];
    }
    State state() const { return state_; } // damaged: the file has ended

private:
    bool Fill() {
        if (state_ != State::good) return false;
        if (from_.stop && from_.stop()) return state_ = State::stopped, false;
        const std::size_t size = static_cast<std::size_t>(std::min<std::uint64_t>(kStep, from_.size - std::min(at_, from_.size)));
        if (size == 0) return state_ = State::damaged, false;
        held_.resize(size);
        place_ = 0;
        if (!from_.read(held_.data(), size, at_)) return held_.clear(), state_ = State::unread, false;
        at_ += size;
        if (from_.passed) from_.passed(size);
        return true;
    }
    const Source& from_;
    std::uint64_t at_;
    std::vector<unsigned char> held_;
    std::size_t place_ = 0;
    State state_ = State::good;
};

// The commands are followed to the length the header gives; nothing is unpacked.
inline State Yaz0(const Source& from, const unsigned char* head) {
    const std::uint64_t length = Number(head + 4, 4, false);
    Stream in(from, 16);
    for (std::uint64_t made = 0; made < length;) {
        const int group = in.Next();
        for (int bit = 7; group >= 0 && bit >= 0 && made < length; --bit) {
            const int one = in.Next();
            if (group >> bit & 1) {
                ++made;
                continue;
            }
            (void)in.Next();
            made += one >> 4 ? static_cast<std::uint64_t>(one >> 4) + 2 : static_cast<std::uint64_t>(in.Next()) + 0x12;
            if (in.state() != State::good) break;
        }
        if (in.state() != State::good) return in.state();
    }
    return State::good;
}

// From block to block, by their headers.
inline State Zstd(const Source& from) {
    for (std::uint64_t at = 0; at < from.size;) {
        std::array<unsigned char, 18> head{};
        const std::size_t size = static_cast<std::size_t>(std::min<std::uint64_t>(head.size(), from.size - at));
        if (!from.read(head.data(), size, at)) return State::unread;
        const std::uint32_t magic = Number(head.data(), 4, true);
        if (size >= 8 && (magic & 0xFFFFFFF0) == 0x184D2A50) { // (a frame to be skipped)
            at += 8 + std::uint64_t{Number(head.data() + 4, 4, true)};
            if (at > from.size) return State::damaged;
            continue;
        }
        if (size < 5 || magic != 0xFD2FB528) return at == 0 && size < 5 ? State::damaged : State::good; // (something else behind it)
        const unsigned char kind = head[4];
        static constexpr int kDictionary[] = {0, 1, 2, 4}, kLength[] = {0, 2, 4, 8};
        const bool single = kind >> 5 & 1;
        at += 5 + (single ? 0 : 1) + static_cast<std::uint64_t>(kDictionary[kind & 3]) + static_cast<std::uint64_t>(kind >> 6 || !single ? kLength[kind >> 6] : 1);
        for (bool last = false; !last;) {
            if (from.stop && from.stop()) return State::stopped;
            unsigned char block[3];
            if (at + 3 > from.size) return State::damaged;
            if (!from.read(block, 3, at)) return State::unread;
            const std::uint32_t word = Number(block, 3, true), type = word >> 1 & 3;
            if (type == 3) return State::damaged;
            last = word & 1;
            at += 3 + (type == 1 ? 1 : word >> 3);
        }
        at += kind >> 2 & 1 ? 4 : 0;
        if (at > from.size) return State::damaged;
    }
    return State::good;
}

inline State Sarc(const Source& from, const unsigned char* head) {
    const bool little = head[6] == 0xFF;
    const std::uint64_t header = Number(head + 4, 2, little), data = Number(head + 12, 4, little);
    if (header != 0x14 || from.size < 0x20) return from.size < 0x20 ? State::damaged : State::good;
    if (Number(head + 8, 4, little) > from.size || data > from.size) return State::damaged;
    unsigned char files[12];
    if (!from.read(files, sizeof(files), header)) return State::unread;
    if (std::memcmp(files, "SFAT", 4) != 0) return State::good;
    std::vector<unsigned char> nodes(16 * std::size_t{Number(files + 6, 2, little)});
    if (header + 12 + nodes.size() > from.size) return State::damaged;
    if (!nodes.empty() && !from.read(nodes.data(), nodes.size(), header + 12)) return State::unread;
    for (std::size_t at = 0; at < nodes.size(); at += 16)
        if (data + Number(nodes.data() + at + 12, 4, little) > from.size) return State::damaged;
    return State::good;
}

inline bool Ends(std::string_view name, std::initializer_list<std::string_view> endings) {
    return std::any_of(endings.begin(), endings.end(), [&](std::string_view ending) { return name.ends_with(ending); });
}
} // namespace detail

// name: as the game knows it, in small letters.
inline State Content(const Source& from, std::string_view name) {
    using namespace detail;
    // (An empty file of another kind may be meant: some mods take something away with one.)
    if (from.size == 0) return Ends(name, {".szs", ".sarc", ".pack", ".zs", ".byaml", ".byml", ".bfres"}) ? State::damaged : State::good;
    std::array<unsigned char, 20> head{};
    if (!from.read(head.data(), static_cast<std::size_t>(std::min<std::uint64_t>(head.size(), from.size)), 0)) return State::unread;
    const auto is = [&](const char* magic) { return from.size >= 4 && std::memcmp(head.data(), magic, 4) == 0; };
    if (is("Yaz0")) return from.size < 16 ? State::damaged : Yaz0(from, head.data());
    if (is("\x28\xB5\x2F\xFD")) return Zstd(from);
    if (is("SARC")) return from.size < 16 ? State::damaged : Sarc(from, head.data());
    // (Room made for a copy that never came.)
    if (Ends(name, {".szs", ".zs", ".byaml", ".byml"}) && std::all_of(head.begin(), head.end(), [](unsigned char byte) { return byte == 0; })) return State::damaged;
    if (Ends(name, {".byaml", ".byml", ".bgyml"}) && Byaml::Is(head.data(), head.size()) && from.size <= 64u << 20) {
        Byaml::Bytes bytes(static_cast<std::size_t>(from.size));
        if (!from.read(bytes.data(), bytes.size(), 0)) return State::unread;
        if (from.passed) from.passed(bytes.size());
        return Byaml::File(std::move(bytes)).Whole() ? State::good : State::damaged;
    }
    return State::good;
}

namespace detail {
struct Part {
    std::string name;
    std::uint64_t offset = 0, size = 0; // in the package
};
// The parts of a PFS0 or HFS0 at `at`. known: false when there is none.
inline State Parts(const Source& from, std::uint64_t at, std::vector<Part>& parts, bool* known) {
    unsigned char head[16];
    if (at + sizeof(head) > from.size) return State::damaged;
    if (!from.read(head, sizeof(head), at)) return State::unread;
    const bool hashed = std::memcmp(head, "HFS0", 4) == 0;
    *known = hashed || std::memcmp(head, "PFS0", 4) == 0;
    const std::uint64_t count = Number(head + 4, 4, true), names = Number(head + 8, 4, true), entry = hashed ? 0x40 : 0x18;
    if (!*known || count > 65536 || names > 64u << 20) return *known = false, State::good;
    std::vector<unsigned char> table(static_cast<std::size_t>(count * entry + names));
    const std::uint64_t data = at + sizeof(head) + table.size();
    if (data > from.size) return State::damaged;
    if (!table.empty() && !from.read(table.data(), table.size(), at + sizeof(head))) return State::unread;
    for (std::uint64_t i = 0; i < count; ++i) {
        const unsigned char* const one = table.data() + i * entry;
        const std::uint64_t name = count * entry + Number(one + 16, 4, true);
        Part part{{}, data + Long(one), Long(one + 8)};
        for (std::uint64_t c = name; c < table.size() && table[c] != 0; ++c) part.name += static_cast<char>(table[c]);
        // (A game card's own parts may be named without being there: only what is in them counts.)
        parts.push_back(std::move(part));
    }
    return State::good;
}
inline State Inside(const Source& from, const std::vector<Part>& parts) {
    return std::all_of(parts.begin(), parts.end(), [&](const Part& part) { return part.offset <= from.size && part.size <= from.size - part.offset; }) ?
               State::good : State::damaged;
}
// The parts of a .nsp or .xci that hold the game.
inline State Listed(const Source& from, Package::Kind kind, std::vector<Part>& parts) {
    bool known = false;
    std::uint64_t at = 0;
    if (kind == Package::Kind::xci) {
        std::uint64_t card = 0;
        unsigned char head[0x40];
        for (const std::uint64_t begin : {std::uint64_t{0}, std::uint64_t{0x1000}}) { // (some have the card's keys before it)
            if (begin + 0x140 > from.size) return State::good;
            if (!from.read(head, sizeof(head), begin + 0x100)) return State::unread;
            if (std::memcmp(head, "HEAD", 4) == 0) {
                card = begin + 1;
                break;
            }
        }
        if (card == 0) return State::good;
        std::vector<Part> areas;
        const State state = Parts(from, card - 1 + Long(head + 0x30), areas, &known);
        if (state != State::good || !known) return state;
        const auto secure = std::find_if(areas.begin(), areas.end(), [](const Part& area) { return area.name == "secure"; });
        if (secure == areas.end()) return State::good;
        at = secure->offset;
    }
    const State state = Parts(from, at, parts, &known);
    return state != State::good ? state : Inside(from, parts);
}

// `size` bytes at `offset`, piece by piece.
inline State Each(const Source& from, std::uint64_t offset, std::uint64_t size, const std::function<bool(const unsigned char*, std::size_t)>& take) {
    std::vector<unsigned char> buffer(kStep);
    for (std::uint64_t done = 0; done < size;) {
        if (from.stop && from.stop()) return State::stopped;
        const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), size - done));
        if (!from.read(buffer.data(), now, offset + done)) return State::unread;
        if (!take(buffer.data(), now)) return State::damaged;
        done += now;
        if (from.passed) from.passed(now);
    }
    return State::good;
}
struct Sum {
    self_update_sha256 hash;
    Sum() { self_update_sha256_start(&hash); }
    void Add(const void* data, std::size_t size) { self_update_sha256_add(&hash, data, size); }
    std::array<unsigned char, 32> End() {
        std::array<unsigned char, 32> out;
        self_update_sha256_finish(&hash, out.data());
        return out;
    }
};
inline State NupSums(const Source& from, const NupSlim::Toc& toc) {
    const std::unique_ptr<ZSTD_DCtx, std::size_t (*)(ZSTD_DCtx*)> unpacker(ZSTD_createDCtx(), ZSTD_freeDCtx);
    if (!unpacker) return State::unread;
    std::vector<unsigned char> made(ZSTD_DStreamOutSize());
    std::set<std::pair<std::uint64_t, std::array<std::uint8_t, 32>>> seen; // (equal files are kept once)
    for (const NupSlim::File& file : toc.files) {
        if (file.size == 0 || !seen.insert({file.extent_offset, file.sha256}).second) continue;
        Sum sum;
        std::uint64_t length = 0;
        ZSTD_DCtx_reset(unpacker.get(), ZSTD_reset_session_only);
        const State state = Each(from, file.extent_offset, file.extent_size, [&](const unsigned char* data, std::size_t size) {
            if (file.codec == 0) return length += size, sum.Add(data, size), true;
            for (ZSTD_inBuffer in{data, size, 0};;) {
                ZSTD_outBuffer out{made.data(), made.size(), 0};
                if (ZSTD_isError(ZSTD_decompressStream(unpacker.get(), &out, &in))) return false;
                sum.Add(made.data(), out.pos);
                length += out.pos;
                if (in.pos == in.size && out.pos < out.size) return true;
            }
        });
        if (state != State::good) return state;
        if (length != file.size || sum.End() != file.sha256) return State::damaged;
    }
    return State::good;
}
} // namespace detail

// sums: all of a .nup's content too.
inline State Container(const std::string& path, bool sums, const std::function<bool()>& stop = {}, const std::function<void(std::uint64_t)>& passed = {}) {
    using namespace detail;
    const Disk::Handle file(::open(path.c_str(), O_RDONLY));
    struct stat info {};
    if (!file || ::fstat(file.get(), &info) != 0) return State::unread;
    const Source from{static_cast<std::uint64_t>(info.st_size),
                      [&](void* data, std::size_t size, std::uint64_t offset) { return Disk::ReadAt(file.get(), data, size, offset); }, stop, passed};
    if (from.size == 0) return State::damaged;
    const Package::Kind kind = Package::ByName(path);
    if (kind == Package::Kind::nup) {
        NupSlim::Superblock super{};
        if (from.size < sizeof(super)) return State::damaged;
        if (!from.read(&super, sizeof(super), 0)) return State::unread;
        if (std::memcmp(super.magic, "NUP\1", 4) != 0) return State::good;
        if (super.file_size > from.size) return State::damaged;
        if (NupSlim::Toc toc; sums && toc.Load(file.get(), from.size)) return NupSums(from, toc);
        return State::good;
    }
    if (kind == Package::Kind::none) return State::good;
    std::vector<Part> parts;
    return Listed(from, kind, parts);
}

} // namespace Eden::WholeFile
