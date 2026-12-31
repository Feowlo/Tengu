// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: the lists of Xbyak's LabelManager, without a heap node for each entry (xbyak.h takes other containers through the three
// macros at the end; dynarmic/backend/x64/xbyak.h and common/x64/xbyak.h, its two wrappers, must agree on them).
//
// Every jump to a label that is not placed yet was a node of a hash map: 9 of the 13 heap allocations of a compiled block, freed again
// with the block. The labels and the Label objects were entries of flat hash maps. Here the entries lie in one array that keeps its
// storage from block to block. A few of them are alive at a time (a block's own labels), the newest are asked for most: a search from
// the end. No order of entries is promised by either, and the label manager relies on none. Only what xbyak.h uses is here.
#pragma once

#include <cstddef>
#include <type_traits>
#include <utility>
#include <vector>

namespace Eden::XbyakLists {

template<typename Entry, bool Unique>
class List {
public:
    using value_type = Entry;
    using iterator = typename std::vector<Entry>::iterator;
    using const_iterator = typename std::vector<Entry>::const_iterator;

    iterator begin() { return entries.begin(); }
    iterator end() { return entries.end(); }
    const_iterator begin() const { return entries.begin(); }
    const_iterator end() const { return entries.end(); }
    bool empty() const { return entries.empty(); }
    std::size_t size() const { return entries.size(); }
    void clear() { entries.clear(); }

    template<typename Key>
    iterator find(const Key& key) {
        return entries.begin() + (std::as_const(*this).find(key) - entries.cbegin());
    }
    template<typename Key>
    const_iterator find(const Key& key) const {
        for (std::size_t i = entries.size(); i-- > 0;)
            if (KeyOf(entries[i]) == key) return entries.begin() + static_cast<std::ptrdiff_t>(i);
        return entries.end();
    }
    std::pair<iterator, bool> insert(const Entry& entry) {
        if constexpr (Unique) {
            if (const iterator at = find(KeyOf(entry)); at != entries.end()) return {at, false};
        }
        entries.push_back(entry);
        return {entries.end() - 1, true};
    }
    // The last entry takes the place of the one that goes.
    void erase(iterator at) {
        if (at != entries.end() - 1) *at = std::move(entries.back());
        entries.pop_back();
    }
    template<typename Key>
        requires(!std::is_convertible_v<const Key&, iterator>)
    std::size_t erase(const Key& key) {
        const iterator at = find(key);
        if (at == entries.end()) return 0;
        erase(at);
        return 1;
    }

protected:
    static const auto& KeyOf(const Entry& entry) {
        if constexpr (requires { entry.second; }) return entry.first;
        else return entry;
    }
    std::vector<Entry> entries;
};

// (xbyak.h writes the value of the undefined labels' lists as `const JmpLabel`: kept without the const, so that an entry can move.)
template<typename Key, typename Value>
class Map : public List<std::pair<Key, std::remove_const_t<Value>>, true> {
public:
    Value& operator[](const Key& key) {
        return this->insert({key, std::remove_const_t<Value>()}).first->second;
    }
};
template<typename Key, typename Value>
class MultiMap : public List<std::pair<Key, std::remove_const_t<Value>>, false> {};
template<typename Key>
class Set : public List<Key, true> {};

} // namespace Eden::XbyakLists

#define XBYAK_STD_UNORDERED_SET ::Eden::XbyakLists::Set
#define XBYAK_STD_UNORDERED_MAP ::Eden::XbyakLists::Map
#define XBYAK_STD_UNORDERED_MULTIMAP ::Eden::XbyakLists::MultiMap
