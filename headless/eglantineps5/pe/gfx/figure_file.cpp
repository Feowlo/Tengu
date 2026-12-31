// EglantinePS5 - Reads a figure: a binary glTF file made by the characters' own tools.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/figure_file.hpp"

#include "pe/core/file.hpp"
#include "pe/gfx/figure_tuning.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace pe::gfx
{

namespace
{

using namespace figure_tuning;

// What is wrong with a file ends its reading from wherever it is noticed; it never leaves read_figure().
[[noreturn]] void refuse(const std::string &why)
{
    throw std::runtime_error(why);
}

void need(bool condition, const char *why)
{
    if (!condition)
        refuse(why);
}

// ---- the file's text (JSON) ----
struct Json
{
    enum class Kind : std::uint8_t
    {
        nothing,
        truth,
        number,
        text,
        list,
        fields,
    };
    Kind kind = Kind::nothing;
    bool truth = false;
    double number = 0.0;
    std::string text;
    std::vector<Json> items;        // of a list, or the values of fields
    std::vector<std::string> names; // of the fields

    const Json *find(std::string_view name) const
    {
        for (std::size_t i = 0; i < names.size(); ++i)
            if (names[i] == name)
                return &items[i];
        return nullptr;
    }
    const Json &at(std::string_view name) const
    {
        const Json *found = find(name);
        if (found == nullptr)
            refuse("its text lacks \"" + std::string(name) + "\"");
        return *found;
    }
    const Json &list(std::string_view name) const
    {
        const Json &found = at(name);
        need(found.kind == Kind::list, "a list in its text is something else");
        return found;
    }
    // A whole number from 0, below `end`.
    std::size_t whole(std::size_t end) const
    {
        need(kind == Kind::number && number >= 0.0 && number < static_cast<double>(end) && number == std::floor(number),
             "a number in its text is out of range");
        return static_cast<std::size_t>(number);
    }
    std::size_t whole(std::string_view name, std::size_t end) const
    {
        return at(name).whole(end);
    }
    std::size_t whole_or(std::string_view name, std::size_t end, std::size_t other) const
    {
        const Json *found = find(name);
        return found != nullptr ? found->whole(end) : other;
    }
    float real() const
    {
        need(kind == Kind::number && std::fabs(number) < 1.0e6, "a number in its text is out of range");
        return static_cast<float>(number);
    }
    const std::string &word() const
    {
        need(kind == Kind::text && text.size() <= 64, "a name in its text is not one");
        return text;
    }
};

class Reader
{
  public:
    explicit Reader(std::string_view text) : text_(text) {}

    Json read()
    {
        Json value = element(0);
        space();
        need(at_ == text_.size(), "its text goes on after the end");
        return value;
    }

  private:
    void space()
    {
        while (at_ < text_.size() && (text_[at_] == ' ' || text_[at_] == '\n' || text_[at_] == '\r' || text_[at_] == '\t'))
            ++at_;
    }
    char next()
    {
        space();
        need(at_ < text_.size(), "its text is cut off");
        return text_[at_];
    }
    void expect(char c)
    {
        need(next() == c, "its text is damaged");
        ++at_;
    }
    bool word(std::string_view w)
    {
        if (text_.substr(at_, w.size()) != w)
            return false;
        at_ += w.size();
        return true;
    }
    std::string string()
    {
        expect('"');
        std::string out;
        for (;;)
        {
            need(at_ < text_.size(), "its text is cut off");
            const char c = text_[at_++];
            if (c == '"')
                return out;
            need(static_cast<unsigned char>(c) >= 32, "its text is damaged");
            if (c != '\\')
            {
                out += c;
                continue;
            }
            need(at_ < text_.size(), "its text is cut off");
            const char e = text_[at_++];
            switch (e)
            {
            case '"':
            case '\\':
            case '/':
                out += e;
                break;
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            case 'u': // the names that matter are plain; another letter only has to be passed over
                need(text_.size() - at_ >= 4, "its text is cut off");
                at_ += 4;
                out += '?';
                break;
            case 'b':
            case 'f':
            case 'r':
                break;
            default:
                refuse("its text is damaged");
            }
        }
    }
    // (By hand: this console's library has no std::from_chars for these, and strtod() follows the player's language.)
    double number()
    {
        const auto digit = [this] { return at_ < text_.size() && text_[at_] >= '0' && text_[at_] <= '9'; };
        const bool minus = word("-");
        double value = 0.0;
        int point = 0, power = 0;
        need(digit(), "a number in its text is damaged");
        for (; digit(); ++at_)
            value = value * 10.0 + (text_[at_] - '0');
        if (word("."))
        {
            need(digit(), "a number in its text is damaged");
            for (; digit(); ++at_, --point)
                value = value * 10.0 + (text_[at_] - '0');
        }
        if (word("e") || word("E"))
        {
            const bool less = word("-");
            if (!less)
                (void)word("+");
            need(digit(), "a number in its text is damaged");
            for (; digit(); ++at_)
                power = std::min(power * 10 + (text_[at_] - '0'), 1000);
            power = less ? -power : power;
        }
        value *= std::pow(10.0, point + power);
        need(std::isfinite(value), "a number in its text is damaged");
        return minus ? -value : value;
    }
    Json element(int depth)
    {
        need(depth < 24 && ++count_ < 400000, "its text is too deep or too long");
        Json value;
        const char c = next();
        if (c == '{' || c == '[')
        {
            const bool fields = c == '{';
            const char end = fields ? '}' : ']';
            value.kind = fields ? Json::Kind::fields : Json::Kind::list;
            ++at_;
            if (next() == end)
            {
                ++at_;
                return value;
            }
            for (;;)
            {
                if (fields)
                {
                    value.names.push_back(string());
                    expect(':');
                }
                value.items.push_back(element(depth + 1));
                const char then = next();
                ++at_;
                if (then == end)
                    return value;
                need(then == ',', "its text is damaged");
                space();
            }
        }
        if (c == '"')
        {
            value.kind = Json::Kind::text;
            value.text = string();
        }
        else if (word("true") || word("false"))
        {
            value.kind = Json::Kind::truth;
            value.truth = c == 't';
        }
        else if (!word("null"))
        {
            value.kind = Json::Kind::number;
            value.number = number();
        }
        return value;
    }

    std::string_view text_;
    std::size_t at_ = 0;
    std::size_t count_ = 0;
};

// ---- the file's numbers ----
constexpr int kByte = 5120, kUByte = 5121, kShort = 5122, kUShort = 5123, kUInt = 5125, kFloat = 5126;

struct Column
{
    const std::uint8_t *first = nullptr;
    std::size_t count = 0;
    std::size_t step = 0;
    int kind = 0;
    int wide = 0;

    template <class T> T get(std::size_t row, int part) const
    {
        T value;
        std::memcpy(&value, first + row * step + static_cast<std::size_t>(part) * sizeof(T), sizeof(T));
        return value;
    }
    float real(std::size_t row, int part) const
    {
        const float value = get<float>(row, part);
        need(std::isfinite(value) && std::fabs(value) < 1.0e4f, "a value is not a sensible number");
        return value;
    }
    std::uint32_t whole(std::size_t row, int part) const
    {
        return kind == kUByte    ? get<std::uint8_t>(row, part) :
               kind == kUShort ? get<std::uint16_t>(row, part) :
                                 get<std::uint32_t>(row, part);
    }
};

class File
{
  public:
    File(const Json &text, std::span<const std::uint8_t> data) : text_(text), data_(data) {}

    std::span<const std::uint8_t> view(std::size_t index, std::size_t *step = nullptr) const
    {
        const Json &views = text_.list("bufferViews");
        need(index < views.items.size(), "a part it names is missing");
        const Json &v = views.items[index];
        const std::size_t start = v.whole_or("byteOffset", data_.size() + 1, 0);
        const std::size_t size = v.whole("byteLength", data_.size() + 1);
        need(size <= data_.size() - start, "a part goes past its end");
        if (step != nullptr)
            *step = v.whole_or("byteStride", 256, 0);
        return data_.subspan(start, size);
    }

    const Json &accessor(std::size_t index) const
    {
        const Json &all = text_.list("accessors");
        need(index < all.items.size(), "a table it names is missing");
        return all.items[index];
    }

    static int parts(const std::string &type)
    {
        const std::pair<const char *, int> known[] = {{"SCALAR", 1}, {"VEC2", 2}, {"VEC3", 3}, {"VEC4", 4}, {"MAT4", 16}};
        for (const auto &[name, count] : known)
            if (type == name)
                return count;
        refuse("a table is of a kind it should not have");
    }

    static std::size_t bytes_of(int kind)
    {
        switch (kind)
        {
        case kByte:
        case kUByte:
            return 1;
        case kShort:
        case kUShort:
            return 2;
        case kUInt:
        case kFloat:
            return 4;
        default:
            refuse("a table holds numbers of an unknown kind");
        }
    }

    Column table(std::span<const std::uint8_t> bytes, std::size_t offset, std::size_t step, std::size_t count, int kind,
                 int wide) const
    {
        const std::size_t row = bytes_of(kind) * static_cast<std::size_t>(wide);
        if (step == 0)
            step = row;
        need(step >= row && count > 0 && offset <= bytes.size(), "a table is damaged");
        const std::size_t room = bytes.size() - offset;
        need(room >= row && count - 1 <= (room - row) / step, "a table goes past its end");
        return {bytes.data() + offset, count, step, kind, wide};
    }

    // A table of `wide` numbers a row; `kinds`: what they may be.
    Column column(std::size_t index, int wide, std::initializer_list<int> kinds, std::size_t most) const
    {
        const Json &a = accessor(index);
        need(a.find("sparse") == nullptr, "a table is stored in a way it should not be");
        const int kind = static_cast<int>(a.whole("componentType", 10000));
        need(std::find(kinds.begin(), kinds.end(), kind) != kinds.end(), "a table holds numbers of the wrong kind");
        need(parts(a.at("type").word()) == wide, "a table has the wrong width");
        std::size_t step = 0;
        const auto bytes = view(a.whole("bufferView", 1u << 20), &step);
        return table(bytes, a.whole_or("byteOffset", bytes.size() + 1, 0), step, a.whole("count", most + 1), kind, wide);
    }

  private:
    const Json &text_;
    std::span<const std::uint8_t> data_;
};

std::array<float, 3> three(const Json &list)
{
    need(list.kind == Json::Kind::list && list.items.size() == 3, "a place in its text is not one");
    return {list.items[0].real(), list.items[1].real(), list.items[2].real()};
}

std::array<float, 3> colour(const Json &value)
{
    const std::string &text = value.word();
    need(text.size() == 7 && text[0] == '#', "a colour in its text is not one");
    std::array<float, 3> out{};
    for (std::size_t i = 0; i < 3; ++i)
    {
        int part = 0;
        const char *first = text.data() + 1 + i * 2;
        const auto [end, error] = std::from_chars(first, first + 2, part, 16);
        need(error == std::errc{} && end == first + 2, "a colour in its text is not one");
        out[i] = static_cast<float>(part) / 255.0f;
    }
    return out;
}

void read_points(const File &file, const Json &attributes, std::size_t bones, FigureFile &figure)
{
    const auto column = [&](const char *name, int wide, std::initializer_list<int> kinds)
    { return file.column(attributes.whole(name, 1u << 20), wide, kinds, kPointsMost); };
    const Column place = column("POSITION", 3, {kFloat});
    const Column direction = column("NORMAL", 3, {kByte});
    const Column at = column("TEXCOORD_0", 2, {kUShort});
    const Column light = column("TEXCOORD_1", 2, {kUShort});
    const Column joints = column("JOINTS_0", 4, {kUByte});
    const Column shares = column("WEIGHTS_0", 4, {kUByte});
    const Column toon = column("_TOON", 4, {kUByte});
    const Column piece = column("_PIECE", 1, {kUShort, kUInt});
    for (const Column *c : {&direction, &at, &light, &joints, &shares, &toon, &piece})
        need(c->count == place.count, "its tables have different lengths");
    need(figure.points.size() + place.count <= kPointsMost, "it has too many points");
    figure.points.reserve(figure.points.size() + place.count);
    for (std::size_t i = 0; i < place.count; ++i)
    {
        FigureFile::Point p{};
        for (int k = 0; k < 3; ++k)
        {
            p.place[static_cast<std::size_t>(k)] = place.real(i, k);
            p.direction[static_cast<std::size_t>(k)] = direction.get<std::int8_t>(i, k);
        }
        for (int k = 0; k < 2; ++k)
        {
            p.colour[static_cast<std::size_t>(k)] = at.get<std::uint16_t>(i, k);
            p.light[static_cast<std::size_t>(k)] = light.get<std::uint16_t>(i, k);
        }
        for (int k = 0; k < 4; ++k)
        {
            const std::size_t part = static_cast<std::size_t>(k);
            p.bones[part] = joints.get<std::uint8_t>(i, k);
            p.shares[part] = shares.get<std::uint8_t>(i, k);
            p.toon[part] = toon.get<std::uint8_t>(i, k);
            need(p.bones[part] < bones, "a point hangs on a bone that is not there");
        }
        p.piece = piece.whole(i, 0);
        need(p.piece < 8192, "a piece's number is too large");
        figure.points.push_back(p);
    }
}

void read_order(const File &file, const Json &part, std::size_t first, std::size_t count, std::vector<std::uint32_t> &out)
{
    const Column order = file.column(part.whole("indices", 1u << 20), 1, {kUShort, kUInt}, kOrderMost);
    need(order.count % 3 == 0 && out.size() + order.count <= kOrderMost, "its triangles are damaged");
    out.reserve(out.size() + order.count);
    for (std::size_t i = 0; i < order.count; ++i)
    {
        const std::uint32_t point = order.whole(i, 0);
        need(point < count, "a triangle uses a point that is not there");
        out.push_back(static_cast<std::uint32_t>(first + point));
    }
}

FigureFile::Shape read_shape(const File &file, const Json &target, std::string name, std::size_t first, std::size_t count)
{
    const Json &a = file.accessor(target.whole("POSITION", 1u << 20));
    need(a.whole("count", kPointsMost + 1) == count, "a face's change has the wrong length");
    const Json &sparse = a.at("sparse");
    const std::size_t changed = sparse.whole("count", count + 1);
    const Json &where = sparse.at("indices"), &by = sparse.at("values");
    const int kind = static_cast<int>(where.whole("componentType", 10000));
    need(kind == kUShort || kind == kUInt, "a face's change is damaged");
    const auto points = file.view(where.whole("bufferView", 1u << 20)), values = file.view(by.whole("bufferView", 1u << 20));
    const Column at = file.table(points, 0, 0, changed, kind, 1), shift = file.table(values, 0, 0, changed, kFloat, 3);
    FigureFile::Shape shape;
    shape.name = std::move(name);
    shape.points.reserve(changed);
    shape.by.reserve(changed);
    for (std::size_t i = 0; i < changed; ++i)
    {
        const std::uint32_t point = at.whole(i, 0);
        need(point < count, "a face's change moves a point that is not there");
        shape.points.push_back(static_cast<std::uint32_t>(first + point));
        shape.by.push_back({shift.real(i, 0), shift.real(i, 1), shift.real(i, 2)});
    }
    return shape;
}

FigureFile::Move read_move(const File &file, const Json &animation, std::size_t bones, std::size_t face, std::size_t shapes)
{
    FigureFile::Move move;
    move.name = animation.at("name").word();
    if (const Json *extras = animation.find("extras"); extras != nullptr)
    {
        if (const Json *loop = extras->find("loop"); loop != nullptr)
            move.loop = loop->truth;
        if (const Json *add = extras->find("add"); add != nullptr)
            move.add = add->truth;
    }
    const Json &samplers = animation.list("samplers"), &channels = animation.list("channels");
    need(channels.items.size() <= bones * 2 + 1, "a move has too many parts");
    std::vector<std::size_t> known; // the time tables already read
    std::size_t numbers = 0;
    for (const Json &channel : channels.items)
    {
        const std::size_t which = channel.whole("sampler", 1u << 20);
        need(which < samplers.items.size(), "a move names something that is not there");
        const Json &sampler = samplers.items[which];
        const std::size_t input = sampler.whole("input", 1u << 20);
        FigureFile::Track track;
        const auto found = std::find(known.begin(), known.end(), input);
        track.times = static_cast<std::uint32_t>(found - known.begin());
        if (found == known.end())
        {
            const Column times = file.column(input, 1, {kFloat}, kKeysMost);
            std::vector<float> list(times.count);
            for (std::size_t i = 0; i < times.count; ++i)
            {
                list[i] = times.real(i, 0);
                need(list[i] >= 0.0f && list[i] <= 600.0f && (i == 0 || list[i] > list[i - 1]), "a move's times are not in order");
            }
            move.seconds = std::max(move.seconds, list.back());
            known.push_back(input);
            move.times.push_back(std::move(list));
        }
        const std::size_t keys = move.times[track.times].size();
        const Json &target = channel.at("target");
        const std::size_t node = target.whole("node", 1u << 20);
        const std::string &path = target.at("path").word();
        std::size_t wide = 0;
        Column values;
        const std::size_t output = sampler.whole("output", 1u << 20);
        if (path == "weights")
        {
            need(node == face, "a move changes a face that is not there");
            track.path = FigureFile::Path::shapes;
            wide = shapes;
            values = file.column(output, 1, {kFloat}, kKeysMost * kShapesMost);
            need(shapes > 0 && values.count == keys * shapes, "a move's values have the wrong length");
        }
        else
        {
            const bool turn = path == "rotation";
            need((turn || path == "translation") && node < bones, "a move moves something that is not a bone");
            track.path = turn ? FigureFile::Path::turn : FigureFile::Path::shift;
            track.bone = static_cast<std::uint32_t>(node);
            wide = turn ? 4 : 3;
            values = turn ? file.column(output, 4, {kShort, kFloat}, kKeysMost) : file.column(output, 3, {kFloat}, kKeysMost);
            need(values.count == keys, "a move's values have the wrong length");
        }
        numbers += keys * wide;
        need(numbers <= 8000000, "a move is too long");
        track.values.reserve(keys * wide);
        for (std::size_t i = 0; i < values.count; ++i)
        {
            float length = 0.0f;
            for (int k = 0; k < values.wide; ++k)
            {
                const float value = values.kind == kShort ? std::max(-1.0f, static_cast<float>(values.get<std::int16_t>(i, k)) / 32767.0f) :
                                                            values.real(i, k);
                length += value * value;
                track.values.push_back(value);
            }
            need(track.path != FigureFile::Path::turn || (length > 0.5f && length < 2.0f), "a turn in a move is not one");
        }
        move.tracks.push_back(std::move(track));
    }
    need(move.seconds > 0.0f, "a move has no length");
    return move;
}

void read(std::span<const std::uint8_t> bytes, FigureFile &figure)
{
    const auto word = [&bytes](std::size_t at)
    {
        std::uint32_t value = 0;
        std::memcpy(&value, bytes.data() + at, 4);
        return static_cast<std::size_t>(value);
    };
    need(bytes.size() >= 28 && std::memcmp(bytes.data(), "glTF", 4) == 0 && word(4) == 2, "it is not a figure");
    need(word(8) == bytes.size(), "it is cut off");
    const std::size_t text_size = word(12);
    need(std::memcmp(bytes.data() + 16, "JSON", 4) == 0 && text_size <= kTextMost && text_size <= bytes.size() - 28, "its text is cut off");
    const std::size_t after = 20 + text_size;
    need(after % 4 == 0 && std::memcmp(bytes.data() + after + 4, "BIN\0", 4) == 0 && word(after) <= bytes.size() - after - 8, "its data is cut off");
    const Json text = Reader({reinterpret_cast<const char *>(bytes.data()) + 20, text_size}).read();
    need(text.kind == Json::Kind::fields, "its text is damaged");
    const File file{text, bytes.subspan(after + 8, word(after))};

    // The bones come first among the nodes, each after its parent.
    const Json &nodes = text.list("nodes"), &skins = text.list("skins"), &meshes = text.list("meshes");
    need(skins.items.size() == 1 && meshes.items.size() == 2, "it is not built as a figure is");
    const std::size_t bones = skins.items[0].list("joints").items.size();
    need(bones > 0 && bones <= kBonesMost && nodes.items.size() == bones + 2, "it has too many bones, or none");
    figure.bones.resize(bones);
    const Column back = file.column(skins.items[0].whole("inverseBindMatrices", 1u << 20), 16, {kFloat}, kBonesMost);
    need(back.count == bones, "its bones are incomplete");
    for (std::size_t i = 0; i < bones; ++i)
    {
        need(skins.items[0].list("joints").items[i].whole(nodes.items.size()) == i, "its bones are out of order");
        figure.bones[i].at = three(nodes.items[i].at("translation"));
        for (int k = 0; k < 16; ++k)
            figure.bones[i].back[static_cast<std::size_t>(k)] = back.real(i, k);
        if (const Json *children = nodes.items[i].find("children"); children != nullptr)
            for (const Json &child : children->items)
            {
                const std::size_t c = child.whole(bones);
                need(c > i && figure.bones[c].parent < 0, "its bones are out of order");
                figure.bones[c].parent = static_cast<int>(i);
            }
    }
    for (std::size_t i = 1; i < bones; ++i)
        need(figure.bones[i].parent >= 0, "a bone hangs on nothing");

    // The body's points and the face's in one table, their triangles in two groups.
    std::vector<std::uint32_t> top;
    for (std::size_t m = 0; m < 2; ++m)
    {
        const Json &parts = meshes.items[m].list("primitives");
        need(!parts.items.empty() && parts.items.size() <= 4, "it is not built as a figure is");
        const std::size_t first = figure.points.size();
        if (m == 1)
            figure.face_first = first;
        read_points(file, parts.items[0].at("attributes"), bones, figure);
        const std::size_t count = figure.points.size() - first;
        for (const Json &part : parts.items)
            read_order(file, part, first, count, part.whole("material", 16) > 0 ? top : figure.order);
        const Json *targets = parts.items[0].find("targets");
        if (m == 0 || targets == nullptr)
            continue;
        const Json &names = meshes.items[m].at("extras").list("targetNames");
        need(targets->items.size() == names.items.size() && names.items.size() <= kShapesMost, "its faces are damaged");
        for (std::size_t i = 0; i < names.items.size(); ++i)
            figure.shapes.push_back(read_shape(file, targets->items[i], names.items[i].word(), first, count));
    }
    figure.top_first = figure.order.size();
    figure.order.insert(figure.order.end(), top.begin(), top.end());
    need(figure.top_first > 0, "it has nothing to draw");

    const Json &animations = text.list("animations");
    need(animations.items.size() <= kMovesMost, "it has too many moves");
    for (const Json &animation : animations.items)
        figure.moves.push_back(read_move(file, animation, bones, bones + 1, figure.shapes.size()));

    // The pictures: shade, middle, light, and the directions.
    const Json &images = text.list("images");
    need(images.items.size() == 4, "a picture is missing");
    std::array<Image, 4> pictures;
    for (std::size_t i = 0; i < pictures.size(); ++i)
        need(read_png(file.view(images.items[i].whole("bufferView", 1u << 20)), kPictureMost, &pictures[i]), "a picture is damaged");
    need(pictures[0].width == pictures[1].width && pictures[2].width == pictures[1].width &&
             pictures[0].height == pictures[1].height && pictures[2].height == pictures[1].height,
         "its tones have different sizes");
    // Shade and light differ from the middle only in the first rows (a face's pictures are the same
    // in all three): one short picture holds those.
    const std::size_t stride = static_cast<std::size_t>(pictures[1].width) * 4;
    int rows = pictures[1].height;
    const auto same = [&](int row)
    {
        const std::size_t at = static_cast<std::size_t>(row) * stride;
        return std::memcmp(&pictures[0].rgba[at], &pictures[1].rgba[at], stride) == 0 &&
               std::memcmp(&pictures[2].rgba[at], &pictures[1].rgba[at], stride) == 0;
    };
    while (rows > 1 && same(rows - 1))
        --rows;
    need(rows * 3 <= kPictureMost * 3, "its tones have different sizes");
    figure.tones.width = pictures[1].width;
    figure.tones.height = rows * 3;
    for (std::size_t i = 0; i < 3; ++i)
        figure.tones.rgba.insert(figure.tones.rgba.end(), pictures[i].rgba.begin(),
                                 pictures[i].rgba.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(rows) * stride));
    figure.colour = std::move(pictures[1]);
    figure.direction = std::move(pictures[3]);

    const Json &extras = text.at("extras");
    figure.unit = extras.at("unit").real();
    need(figure.unit > 0.01f && figure.unit < 100.0f, "its unit is damaged");
    figure.sun = three(extras.at("light"));
    figure.ink = colour(extras.at("ink"));
    figure.hair_ink = colour(extras.at("hairInk"));
}

} // namespace

const FigureFile::Move *FigureFile::move(std::string_view name) const
{
    for (const Move &m : moves)
        if (m.name == name)
            return &m;
    return nullptr;
}

bool read_figure(std::span<const std::uint8_t> bytes, FigureFile *figure, std::string *error)
{
    *figure = FigureFile{};
    try
    {
        read(bytes, *figure);
        return true;
    }
    catch (const std::exception &e) // also when there is no memory for it
    {
        *error = e.what();
    }
    *figure = FigureFile{};
    return false;
}

bool load_figure(const std::string &path, FigureFile *figure, std::string *error)
{
    std::string bytes;
    if (!read_file(path, &bytes, kFileMost))
    {
        *figure = FigureFile{};
        *error = "it is missing, unreadable or too large";
        return false;
    }
    return read_figure({reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()}, figure, error);
}

} // namespace pe::gfx
