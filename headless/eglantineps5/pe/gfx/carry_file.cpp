// EglantinePS5 - Reads what a figure carries: her trophies, how she stands with them, and the armfuls.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/carry_file.hpp"

#include "pe/gfx/carry_store.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>
#include <stdexcept>

namespace pe::gfx
{

namespace
{

constexpr char kMark[] = "EGCARRY2";

void need(bool condition, const char *why)
{
    if (!condition)
        throw std::runtime_error(why);
}

// Goes through the bytes from the front; a read past the end refuses the file.
class Walk
{
  public:
    explicit Walk(std::span<const char> bytes, std::size_t at = 0) : bytes_(bytes), at_(at) {}

    template <class T> T next()
    {
        T value;
        take(&value, sizeof(T));
        return value;
    }
    float real(float most = 1000.0f)
    {
        const float value = next<float>();
        need(std::isfinite(value) && std::fabs(value) <= most, "a value is not a sensible number");
        return value;
    }
    std::size_t whole(std::size_t most)
    {
        const std::size_t value = next<std::uint32_t>();
        need(value <= most, "a number is too large");
        return value;
    }
    template <class T> std::vector<T> list(std::size_t count)
    {
        need(count <= (bytes_.size() - at_) / sizeof(T), "it is cut off");
        std::vector<T> out(count);
        take(out.data(), count * sizeof(T));
        return out;
    }
    // Runs of the same byte: how many, which.
    std::vector<std::uint8_t> runs(std::size_t count)
    {
        std::vector<std::uint8_t> out;
        out.reserve(count);
        while (out.size() < count)
        {
            const std::size_t many = next<std::uint16_t>();
            const std::uint8_t value = next<std::uint8_t>();
            need(many > 0 && many <= count - out.size(), "a floor is damaged");
            out.insert(out.end(), many, value);
        }
        return out;
    }
    std::size_t at() const
    {
        return at_;
    }
    std::size_t left() const
    {
        return bytes_.size() - at_;
    }

  private:
    void take(void *out, std::size_t size)
    {
        need(size <= bytes_.size() - at_, "it is cut off");
        if (size > 0)
            std::memcpy(out, bytes_.data() + at_, size);
        at_ += size;
    }

    std::span<const char> bytes_;
    std::size_t at_;
};

std::array<float, 4> turn(Walk &in)
{
    std::array<float, 4> out{};
    float length = 0.0f;
    for (float &part : out)
    {
        part = static_cast<float>(in.next<std::int16_t>()) / 32767.0f;
        length += part * part;
    }
    need(length > 0.5f && length < 2.0f, "a turn is not one");
    for (float &part : out)
        part /= std::sqrt(length);
    return out;
}

CarryFile::Trophy read_trophy(Walk &in)
{
    CarryFile::Trophy out;
    const std::size_t points = in.whole(20000), order = in.whole(60000);
    out.parts = static_cast<std::uint32_t>(in.whole(255));
    need(points > 0 && order > 0 && order % 3 == 0, "a trophy is damaged");
    struct Stored
    {
        std::int16_t place[3];
        std::int8_t direction[3];
        std::uint8_t colour, part, none;
    };
    static_assert(sizeof(Stored) == 12);
    for (const Stored &p : in.list<Stored>(points))
    {
        need(p.colour < 17 && p.part < out.parts, "a trophy is damaged");
        CarryFile::Trophy::Point point{};
        for (std::size_t k = 0; k < 3; ++k)
        {
            point.place[k] = static_cast<float>(p.place[k]) * 0.00001f;
            point.direction[k] = p.direction[k];
        }
        point.what = {p.colour, p.part, 0, 0};
        out.points.push_back(point);
    }
    out.order = in.list<std::uint16_t>(order);
    for (const std::uint16_t point : out.order)
        need(point < points, "a trophy is damaged");
    return out;
}

CarryFile::State read_state(Walk &in, std::size_t own)
{
    CarryFile::State out;
    const std::vector<char> name = in.list<char>(12);
    out.move.assign(name.begin(), std::find(name.begin(), name.end(), '\0'));
    for (float &side : out.window)
        side = in.real(4.0f);
    for (float &side : out.deep)
        side = in.real(4.0f);
    need(out.window[1] > out.window[0] + 0.01f && out.window[3] > out.window[2] + 0.01f && out.deep[1] > out.deep[0], "a state has no size");
    const std::size_t kind = in.whole(3); // 0 stands, 1 kneels, 2 and 3 buried: one arm, both
    out.kind = kind == 0 ? CarryFile::State::Kind::stands : kind == 1 ? CarryFile::State::Kind::kneels : CarryFile::State::Kind::buried;
    out.left_arm = kind != 2;
    for (float &side : out.knee)
        side = in.real(4.0f);
    for (float &side : out.load)
        side = in.real(4.0f);
    for (std::array<float, 2> &hand : out.hands)
        for (float &side : hand)
            side = in.real(4.0f);
    out.places = in.list<std::array<std::int16_t, 3>>(own);
    out.directions = in.list<std::array<std::int8_t, 3>>(own);
    CarryFile::Floor &floor = out.floor;
    floor.x = in.real(4.0f);
    floor.y = in.real(4.0f);
    floor.cell = in.real(0.1f);
    floor.wide = static_cast<int>(in.whole(1000));
    floor.deep = static_cast<int>(in.whole(1000));
    need(floor.cell > 0.001f && floor.wide > 10 && floor.deep > 10, "a floor is damaged");
    const std::size_t cells = static_cast<std::size_t>(floor.wide) * static_cast<std::size_t>(floor.deep);
    floor.shoe = in.runs(cells);
    floor.leg = in.runs(cells);
    floor.low = in.runs(cells);
    if (kind >= 2)
        floor.high = in.runs(cells);
    return out;
}

void read(std::string bytes, std::size_t points, std::size_t order, std::size_t bones, CarryFile &carry)
{
    Walk in{bytes};
    const std::vector<char> mark = in.list<char>(sizeof(kMark) - 1);
    need(std::equal(mark.begin(), mark.end(), kMark), "it is another kind of file");
    for (float &part : carry.middle)
        part = in.real(4.0f);
    for (std::size_t &part : carry.parts)
        part = in.whole(order);
    need(std::accumulate(carry.parts.begin(), carry.parts.end(), std::size_t{0}) == order, "it is for another figure");
    carry.load = in.whole(bones - 1);
    for (std::size_t &finger : carry.fingers)
        finger = in.whole(bones - 1);
    for (std::array<float, 3> &colour : carry.palette)
        for (float &part : colour)
            part = static_cast<float>(in.next<std::uint8_t>()) / 255.0f;
    const std::size_t spans = in.whole(10000);
    for (std::size_t i = 0; i < spans; ++i)
    {
        const std::size_t first = in.whole(points - 1), count = in.whole(points - first);
        carry.own.emplace_back(static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(count));
        carry.own_count += count;
    }
    need(carry.own_count > 0 && carry.own_count <= points, "it is for another figure");
    for (CarryFile::Trophy &trophy : carry.trophies)
        trophy = read_trophy(in);
    const std::size_t states = in.whole(32);
    need(states > 0, "it has no way to stand");
    for (std::size_t i = 0; i < states; ++i)
        carry.states.push_back(read_state(in, carry.own_count));
    const std::size_t armfuls = in.whole(20000);
    struct Head
    {
        std::uint8_t state, count[4], pieces;
        std::uint16_t dents;
        float size;
    };
    static_assert(sizeof(Head) == 12);
    std::size_t at = 0;
    for (const Head &head : in.list<Head>(armfuls))
    {
        need(head.state > 0 && head.state < states && head.pieces > 0 && head.dents <= carry.own_count && head.size > 0.1f && head.size < 2.0f,
             "an armful is damaged");
        CarryFile::Armful armful;
        armful.state = head.state;
        std::copy(std::begin(head.count), std::end(head.count), armful.count.begin());
        need(armful.count[0] + armful.count[1] + armful.count[2] + armful.count[3] == head.pieces, "an armful is damaged");
        armful.size = head.size;
        armful.pieces = head.pieces;
        armful.dents = head.dents;
        armful.at = at;
        at += armful.pieces * 15 + CarryFile::kFingers * 8 + armful.dents * 7;
        carry.armfuls.push_back(armful);
    }
    need(in.left() == at, "it is cut off");
    carry.bytes = bytes.substr(in.at());
}

} // namespace

CarryFile::Held CarryFile::held(const Armful &armful) const
{
    // (Its bytes are all there: read_carry() has counted them. A damaged turn leaves it empty.)
    Held out;
    try
    {
        Walk in{bytes, armful.at};
        for (std::size_t i = 0; i < armful.pieces; ++i)
        {
            Piece piece;
            piece.level = in.next<std::uint8_t>();
            need(piece.level < static_cast<int>(kLevels), "an armful is damaged");
            piece.turn = turn(in);
            for (float &part : piece.place)
                part = static_cast<float>(in.next<std::int16_t>()) * 0.00005f;
            out.pieces.push_back(piece);
        }
        for (std::array<float, 4> &finger : out.fingers)
            finger = turn(in);
        for (std::size_t i = 0; i < armful.dents; ++i)
        {
            const std::uint32_t point = in.next<std::uint32_t>();
            need(point < own_count, "an armful is damaged");
            std::array<float, 3> by{};
            for (float &part : by)
                part = static_cast<float>(in.next<std::int8_t>()) * 0.00015f;
            out.dents.emplace_back(point, by);
        }
    }
    catch (const std::exception &)
    {
        return {};
    }
    return out;
}

bool read_carry(std::string bytes, std::size_t points, std::size_t order, std::size_t bones, CarryFile *carry, std::string *error)
{
    *carry = CarryFile{};
    try
    {
        need(points > 0 && bones > 0, "there is no figure for it");
        const std::uint64_t key = content_key(bytes.data(), bytes.size());
        read(std::move(bytes), points, order, bones, *carry);
        carry->key = key;
        return true;
    }
    catch (const std::exception &e) // also when there is no memory for it
    {
        *error = e.what();
    }
    *carry = CarryFile{};
    return false;
}

} // namespace pe::gfx
