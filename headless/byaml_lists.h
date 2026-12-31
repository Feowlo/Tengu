// SPDX-License-Identifier: GPL-3.0-or-later
// BYAML, the tables many games keep their data in: whether one is whole, what is in it, and entries added to a list of
// its top folder. What is added goes behind the end and nothing that was there moves; only the numbers of texts change,
// since the table of texts has to be in the order of its bytes: a game reads a file whose table is not as an empty one
// (a track had no road and no laps then).
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Eden::Byaml {

using Bytes = std::vector<unsigned char>;

struct Node {
    std::uint8_t type = 0xFF;
    std::uint32_t value = 0; // of a list, dictionary: where it is
    bool List() const { return type == 0xC0; }
    bool Dictionary() const { return type == 0xC1; }
    bool Number() const { return type == 0xD1 || type == 0xD3; } // (signed, unsigned)
};

inline bool Is(const unsigned char* head, std::size_t size) {
    return size >= 4 && ((head[0] == 'Y' && head[1] == 'B') || (head[0] == 'B' && head[1] == 'Y'));
}

class File {
public:
    explicit File(Bytes bytes) : bytes_(std::move(bytes)) { open_ = Open(); }
    // Its header and its tables of names fit.
    explicit operator bool() const { return open_; }
    const Bytes& bytes() const { return bytes_; }
    Node Root() const { return root_; }

    std::size_t Count(const Node& node) const { return node.List() || node.Dictionary() ? U24(node.value + 1) : 0; }
    Node At(const Node& list, std::size_t i) const {
        const std::size_t values = list.value + 4 + (Count(list) + 3) / 4 * 4;
        return {bytes_[list.value + 4 + i], U32(values + 4 * i)};
    }
    std::pair<std::string_view, Node> Entry(const Node& dictionary, std::size_t i) const {
        const std::size_t at = dictionary.value + 4 + 8 * i;
        return {Name(keys_, U24(at)), {bytes_[at + 3], U32(at + 4)}};
    }
    std::optional<Node> Get(const Node& dictionary, std::string_view key) const {
        if (!dictionary.Dictionary()) return std::nullopt;
        for (std::size_t i = 0; i < Count(dictionary); ++i)
            if (const auto [name, node] = Entry(dictionary, i); name == key) return node;
        return std::nullopt;
    }
    std::optional<std::string_view> Text(const Node& node) const {
        if (node.type != 0xA0 || node.value >= Names(strings_)) return std::nullopt;
        return Name(strings_, node.value);
    }
    // Every list and dictionary lies inside the file, and names what is there. To be asked before anything is read of
    // it. (Kinds of entries this does not know are taken as right.)
    bool Whole() const {
        if (!open_) return false;
        if (root_.type == 0xFF) return true; // (an empty one)
        std::set<std::uint32_t> seen;
        std::vector<Node> todo{root_};
        while (!todo.empty()) {
            const Node node = todo.back();
            todo.pop_back();
            if (node.type == 0xA0 && node.value >= Names(strings_)) return false;
            if (!node.List() && !node.Dictionary()) continue;
            if (!Fits(node.value, 4) || bytes_[node.value] != node.type) return false;
            if (!seen.insert(node.value).second) continue;
            const std::size_t count = Count(node);
            if (!Fits(node.value, node.List() ? 4 + (count + 3) / 4 * 4 + 4 * count : 4 + 8 * count)) return false;
            for (std::size_t i = 0; i < count; ++i) {
                if (node.Dictionary() && U24(node.value + 4 + 8 * i) >= Names(keys_)) return false;
                todo.push_back(node.List() ? At(node, i) : Entry(node, i).second);
            }
        }
        return true;
    }

    // Its tables of names are in the order games ask for.
    bool Sorted() const {
        for (const std::uint32_t table : {keys_, strings_})
            for (std::uint32_t i = 1; i < Names(table); ++i)
                if (Name(table, i - 1) >= Name(table, i)) return false;
        return true;
    }

    // With these at the end of the list of texts `names`, and those in the list of numbers `numbers` (which goes from
    // high to low), both in the top dictionary. Empty: it has no such lists.
    Bytes With(std::string_view names, const std::vector<std::string>& added, std::string_view numbers,
               const std::vector<std::uint32_t>& more) const {
        const auto texts = Get(root_, names), figures = Get(root_, numbers);
        if (!Whole() || !Sorted()) return {};
        if (!texts || !texts->List() || !figures || !figures->List()) return {};
        File out(*this);
        out.Pad();
        if (!added.empty()) {
            std::vector<Node> list;
            for (std::size_t i = 0; i < Count(*texts); ++i) list.push_back(At(*texts, i));
            std::vector<std::string> strings;
            for (std::size_t i = 0; i < Names(strings_); ++i) strings.emplace_back(Name(strings_, static_cast<std::uint32_t>(i)));
            const std::vector<std::string> before = strings;
            for (const std::string& text : added)
                if (const auto at = std::lower_bound(strings.begin(), strings.end(), text); at == strings.end() || *at != text) strings.insert(at, text);
            const auto number = [&](const std::string& text) {
                return static_cast<std::uint32_t>(std::lower_bound(strings.begin(), strings.end(), text) - strings.begin());
            };
            if (strings.size() != before.size()) {
                std::vector<std::uint32_t> now;
                for (const std::string& text : before) now.push_back(number(text));
                if (!out.Renumber(now)) return {};
                for (Node& node : list)
                    if (node.type == 0xA0) node.value = now[node.value];
                out.Put32(8, out.PutStrings(strings));
            }
            for (const std::string& text : added) list.push_back({0xA0, number(text)});
            out.Point(names, out.PutList(list));
        }
        if (!more.empty()) {
            std::vector<Node> list;
            for (std::size_t i = 0; i < Count(*figures); ++i) list.push_back(At(*figures, i));
            for (const std::uint32_t number : more)
                list.insert(std::find_if(list.begin(), list.end(), [&](const Node& node) { return node.value < number; }),
                            {list.empty() ? std::uint8_t{0xD1} : list.front().type, number});
            out.Point(numbers, out.PutList(list));
        }
        return out.bytes_;
    }

    // Whether two hold the same, but for these entries of the top dictionary.
    static bool Same(const File& a, const File& b, const std::set<std::string_view>& but) { return Same(a, a.root_, b, b.root_, &but); }

private:
    bool Fits(std::uint64_t at, std::uint64_t size) const { return at <= bytes_.size() && size <= bytes_.size() - at; }
    std::uint32_t Read(std::size_t at, int size) const {
        std::uint32_t value = 0;
        for (int i = 0; i < size; ++i) value |= std::uint32_t{bytes_[at + static_cast<std::size_t>(i)]} << 8 * (little_ ? i : size - 1 - i);
        return value;
    }
    std::uint32_t U24(std::size_t at) const { return Read(at, 3); }
    std::uint32_t U32(std::size_t at) const { return Read(at, 4); }
    std::size_t Names(std::uint32_t table) const { return table == 0 ? 0 : U24(table + 1); }
    std::string_view Name(std::uint32_t table, std::uint32_t i) const {
        return reinterpret_cast<const char*>(bytes_.data()) + table + U32(table + 4 + 4 * std::size_t{i});
    }
    bool Table(std::uint32_t table) const {
        if (table == 0) return true;
        if (!Fits(table, 4) || bytes_[table] != 0xC2 || !Fits(table, 8 + 4 * std::uint64_t{U24(table + 1)})) return false;
        for (std::size_t i = 0; i < Names(table); ++i) {
            const std::uint64_t at = std::uint64_t{table} + U32(table + 4 + 4 * i);
            if (at >= bytes_.size() || !std::memchr(bytes_.data() + at, 0, bytes_.size() - at)) return false;
        }
        return true;
    }
    bool Open() {
        if (bytes_.size() < 16 || !Is(bytes_.data(), bytes_.size())) return false;
        little_ = bytes_[0] == 'Y';
        const std::uint32_t version = Read(2, 2);
        keys_ = U32(4);
        strings_ = U32(8);
        if (!Table(keys_) || !Table(strings_)) return false;
        std::uint32_t top = U32(12);
        // (The first version may have a table of paths before its top.)
        if (version == 1 && (top == 0 || (Fits(top, 1) && bytes_[top] == 0xC3))) {
            if (bytes_.size() < 20) return top == 0;
            top = U32(16);
        }
        if (top == 0) return true;
        if (!Fits(top, 4)) return false;
        root_ = {bytes_[top], top};
        return root_.List() || root_.Dictionary() || (root_.type >= 0x20 && root_.type < 0x30);
    }

    void Pad() { while (bytes_.size() % 4 != 0) bytes_.push_back(0); }
    void Put(std::size_t at, std::uint32_t value, int size) {
        if (bytes_.size() < at + static_cast<std::size_t>(size)) bytes_.resize(at + static_cast<std::size_t>(size));
        for (int i = 0; i < size; ++i) bytes_[at + static_cast<std::size_t>(i)] = static_cast<unsigned char>(value >> 8 * (little_ ? i : size - 1 - i));
    }
    void Put32(std::size_t at, std::uint32_t value) { Put(at, value, 4); }
    std::uint32_t PutStrings(const std::vector<std::string>& strings) {
        const std::size_t table = bytes_.size();
        bytes_.push_back(0xC2);
        Put(table + 1, static_cast<std::uint32_t>(strings.size()), 3);
        bytes_.resize(table + 8 + 4 * strings.size());
        for (std::size_t i = 0; i <= strings.size(); ++i) {
            Put32(table + 4 + 4 * i, static_cast<std::uint32_t>(bytes_.size() - table));
            if (i < strings.size()) bytes_.insert(bytes_.end(), strings[i].c_str(), strings[i].c_str() + strings[i].size() + 1);
        }
        Pad();
        return static_cast<std::uint32_t>(table);
    }
    std::uint32_t PutList(const std::vector<Node>& list) {
        const std::size_t at = bytes_.size();
        bytes_.push_back(0xC0);
        Put(at + 1, static_cast<std::uint32_t>(list.size()), 3);
        for (const Node& node : list) bytes_.push_back(node.type);
        Pad();
        for (const Node& node : list) Put32(bytes_.size(), node.value);
        return static_cast<std::uint32_t>(at);
    }
    // Every text's number is the one `now` has for it. False: it holds a kind of list this does not know.
    bool Renumber(const std::vector<std::uint32_t>& now) {
        std::set<std::uint32_t> seen;
        std::vector<Node> todo{root_};
        while (!todo.empty()) {
            const Node node = todo.back();
            todo.pop_back();
            if (!seen.insert(node.value).second) continue;
            const std::size_t count = Count(node), values = node.value + 4 + (count + 3) / 4 * 4;
            for (std::size_t i = 0; i < count; ++i) {
                const std::size_t at = node.List() ? values + 4 * i : node.value + 4 + 8 * i + 4;
                const Node one = node.List() ? At(node, i) : Entry(node, i).second;
                if (one.type == 0xA0) Put32(at, now.at(one.value));
                else if (one.List() || one.Dictionary()) todo.push_back(one);
                else if (one.type > 0xA0 && one.type < 0xD0 && one.type != 0xA1) return false;
            }
        }
        return true;
    }
    void Point(std::string_view key, std::uint32_t to) {
        for (std::size_t i = 0; i < Count(root_); ++i)
            if (Entry(root_, i).first == key) return Put32(root_.value + 4 + 8 * i + 4, to);
    }
    static bool Same(const File& a, const Node& x, const File& b, const Node& y, const std::set<std::string_view>* but, int depth = 0) {
        if (x.type != y.type || depth > 64) return false;
        if (x.type == 0xA0) return a.Text(x) == b.Text(y);
        if (!x.List() && !x.Dictionary()) return x.value == y.value;
        if (a.Count(x) != b.Count(y)) return false;
        for (std::size_t i = 0; i < a.Count(x); ++i) {
            if (x.List()) {
                if (!Same(a, a.At(x, i), b, b.At(y, i), nullptr, depth + 1)) return false;
                continue;
            }
            const auto [name, one] = a.Entry(x, i);
            const auto [other, two] = b.Entry(y, i);
            if (name != other || (!(but && but->contains(name)) && !Same(a, one, b, two, nullptr, depth + 1))) return false;
        }
        return true;
    }

    Bytes bytes_;
    bool little_ = true, open_ = false;
    std::uint32_t keys_ = 0, strings_ = 0;
    Node root_;
};

} // namespace Eden::Byaml
