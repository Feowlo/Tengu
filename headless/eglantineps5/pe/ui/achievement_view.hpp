// SPDX-License-Identifier: GPL-3.0-or-later
// What the achievements' screens show of a game's list, without any drawing: the counts, the two groups
// ("Confirmed" and "Not confirmed yet"), the order and the filter, and the saves of one game. Templates over the item, so that the host test
// (tools/check-achievement-screens.py) builds it with nothing else of the launcher.
// An item has: tier (a string), earned, time, value, target (0: no progress), confirmed, after_cheats,
// unavailable (a string), aside (the player set it aside: a third group, not counted), id, save (which of the game's
// saves it is of).
#pragma once
#include <algorithm>
#include <array>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "pe/core/strings.hpp"

namespace pe::ui::achievement_view
{

constexpr int kTiers = 4; // bronze, silver, gold, platinum
inline int tier_of(std::string_view tier)
{
    return tier == "silver" ? 1 : tier == "gold" ? 2 : tier == "platinum" ? 3 : 0;
}

enum class Sort : int { level, list_order, earned_first, closest };
enum class Filter : int { all, earned, to_earn };
constexpr int kSorts = 4, kFilters = 3;

struct Tally
{
    int earned = 0, total = 0;
    std::array<int, kTiers> tier_earned{}, tier_total{};
};
struct Counts
{
    Tally confirmed, unconfirmed;
    // The header's "12 of 38": the confirmed ones; a game with none of those shows the others (and says so).
    const Tally &headline() const
    {
        return confirmed.total > 0 ? confirmed : unconfirmed;
    }
    bool headline_confirmed() const
    {
        return confirmed.total > 0 || unconfirmed.total == 0;
    }
};

template <class Item> Counts count(const std::vector<Item> &items)
{
    Counts counts;
    for (const Item &item : items)
    {
        if (item.aside && !item.earned)
            continue;
        Tally &tally = item.confirmed ? counts.confirmed : counts.unconfirmed;
        const auto tier = static_cast<std::size_t>(tier_of(item.tier));
        ++tally.total;
        ++tally.tier_total[tier];
        // One earned after cheats is shown as earned, with its mark, and not counted (as the engine counts).
        if (item.earned && !item.after_cheats)
        {
            ++tally.earned;
            ++tally.tier_earned[tier];
        }
    }
    return counts;
}

// How near an item not earned is: 0..1; -1 without progress to show; -2 one that cannot be earned here.
template <class Item> double closeness(const Item &item)
{
    if (!item.unavailable.empty())
        return -2.0;
    if (!(item.target > 0))
        return -1.0;
    return std::clamp(item.value / item.target, 0.0, 1.0);
}

// The achievements of several saves of one game as one list, each once: earned when it is in any of them (the first time
// it was, and rather one earned without cheats), else the one that is furthest.
template <class Item> std::vector<Item> together(const std::vector<Item> &items)
{
    const auto better = [](const Item &a, const Item &b) {
        if (a.earned != b.earned)
            return static_cast<bool>(a.earned);
        if (a.earned)
            return a.after_cheats != b.after_cheats ? !a.after_cheats : a.time > 0 && (b.time <= 0 || a.time < b.time);
        if (a.aside != b.aside)
            return !a.aside;
        return closeness(a) > closeness(b);
    };
    std::vector<Item> out;
    std::unordered_map<std::string, std::size_t> places;
    for (const Item &item : items)
    {
        const auto [place, fresh] = places.emplace(item.id, out.size());
        if (fresh)
            out.push_back(item);
        else if (better(item, out[place->second]))
            out[place->second] = item;
    }
    return out;
}

template <class Item> std::vector<Item> of_save(const std::vector<Item> &items, int save)
{
    std::vector<Item> out;
    std::copy_if(items.begin(), items.end(), std::back_inserter(out), [save](const Item &item) { return item.save == save; });
    return out;
}

// One row of the page: a group's heading (heading 0 Confirmed, 1 Not confirmed yet, 2 Can't be earned any more, from kSaves
// on a save's name; item -1) or an item.
constexpr int kSaves = 3;
struct Entry
{
    int heading = -1;
    int item = -1;
    int under = -1; // a save's name: the heading of its first group, which stands in the same row
};

// The page's rows: the confirmed group first, each group under its heading (left out when the filter leaves it
// empty), sorted within the group. "Highest rank first": platinum down to bronze. "Earned first": the earned ones newest first, then the rest as listed.
// "Closest to done": those still to earn by their progress, then those without any, then those that cannot be
// earned here, then the earned ones. Equal ones keep the list's order. With several saves, one after another, each under its
// name (left out as a group's heading is).
template <class Item> std::vector<Entry> entries(const std::vector<Item> &items, Sort sort, Filter filter, int saves = 1)
{
    std::vector<Entry> out;
    int named = -1;
    for (int part = 0; part < 3 * saves; ++part)
    {
        const int group = part % 3, save = part / 3;
        std::vector<int> shown;
        for (int i = 0; i < static_cast<int>(items.size()); ++i)
        {
            const Item &item = items[static_cast<std::size_t>(i)];
            const bool aside = item.aside && !item.earned;
            if (saves > 1 && item.save != save)
                continue;
            if (aside != (group == 2) || (!aside && item.confirmed != (group == 0)))
                continue;
            if ((filter == Filter::to_earn && aside) || (filter == Filter::earned && !item.earned) || (filter == Filter::to_earn && item.earned))
                continue;
            shown.push_back(i);
        }
        const auto before = [&items, sort](int a, int b) {
            const Item &x = items[static_cast<std::size_t>(a)];
            const Item &y = items[static_cast<std::size_t>(b)];
            if (sort == Sort::level)
                return tier_of(x.tier) > tier_of(y.tier);
            if (sort == Sort::earned_first)
            {
                if (x.earned != y.earned)
                    return static_cast<bool>(x.earned);
                return x.earned && x.time > y.time;
            }
            if (sort == Sort::closest)
            {
                if (x.earned != y.earned)
                    return !x.earned;
                return !x.earned && closeness(x) > closeness(y);
            }
            return false;
        };
        std::stable_sort(shown.begin(), shown.end(), before);
        if (shown.empty())
            continue;
        if (saves > 1 && named != save)
            out.push_back({kSaves + save, -1, group});
        else
            out.push_back({group, -1});
        named = save;
        for (const int i : shown)
            out.push_back({-1, i});
    }
    return out;
}

// With everything shown, the earned ones of one save stand first, newest first, under a heading of their own, which can be
// folded: then it stands alone. Those still to earn follow in their groups.
constexpr int kEarned = -2;
template <class Item> std::vector<Entry> earned_on_top(const std::vector<Item> &items, Sort sort, bool folded)
{
    std::vector<Entry> out;
    std::vector<int> won;
    for (int i = 0; i < static_cast<int>(items.size()); ++i)
        if (items[static_cast<std::size_t>(i)].earned)
            won.push_back(i);
    std::stable_sort(won.begin(), won.end(), [&items](int a, int b) { return items[static_cast<std::size_t>(a)].time > items[static_cast<std::size_t>(b)].time; });
    if (!won.empty())
        out.push_back({kEarned, -1});
    // (Folded with nothing left to earn there would be no row to stand on.)
    if (!folded || won.size() == items.size())
        for (const int i : won)
            out.push_back({-1, i});
    const std::vector<Entry> all = entries(items, sort, Filter::all);
    for (std::size_t i = 0; i < all.size(); ++i)
    {
        if (all[i].item >= 0)
        {
            if (!items[static_cast<std::size_t>(all[i].item)].earned)
                out.push_back(all[i]);
            continue;
        }
        bool left = false;
        for (std::size_t j = i + 1; j < all.size() && all[j].item >= 0; ++j)
            left = left || !items[static_cast<std::size_t>(all[j].item)].earned;
        if (left)
            out.push_back(all[i]);
    }
    return out;
}

// The row of the next item from `row`, `step` rows on (-1 or 1), past the headings; `wrap` goes round the ends.
// `row` itself when there is none.
inline int step_item(const std::vector<Entry> &rows, int row, int step, bool wrap)
{
    const int count = static_cast<int>(rows.size());
    int at = row;
    for (int tries = 0; tries < count; ++tries)
    {
        at += step;
        if (at < 0 || at >= count)
        {
            if (!wrap)
                return row;
            at = at < 0 ? count - 1 : 0;
        }
        if (rows[static_cast<std::size_t>(at)].item >= 0)
            return at;
    }
    return row;
}

// The first item of the save before or after the one `row` is in; `row` itself when there is none.
inline int step_save(const std::vector<Entry> &rows, int row, int step)
{
    const int count = static_cast<int>(rows.size());
    const auto name = [&](int at) { return rows[static_cast<std::size_t>(at)].heading >= kSaves; };
    int at = std::min(row, count - 1);
    while (at >= 0 && !name(at))
        --at;
    if (at < 0)
        return row;
    do
        at += step;
    while (at >= 0 && at < count && !name(at));
    return at < 0 || at >= count ? row : step_item(rows, at, 1, false);
}

// Whether a version's name says which game it is: it begins with the game's name or with its initials ("KC8D v4" of
// "Kart Carnival 8 Deluxe"). The game's name is not put before it then.
inline bool says_the_game(std::string_view version, std::string_view game)
{
    const auto low = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    const auto begins = [&](std::string_view with) {
        const auto same = [&](char a, char b) { return low(a) == low(b); };
        return !with.empty() && version.size() >= with.size() && std::equal(with.begin(), with.end(), version.begin(), same) &&
               (version.size() == with.size() || version[with.size()] == ' ' || version[with.size()] == ':' || version[with.size()] == ',');
    };
    std::string initials;
    char before = ' ';
    for (const char c : game)
    {
        if (before == ' ' && ((low(c) >= 'a' && low(c) <= 'z') || (c >= '0' && c <= '9')))
            initials += c;
        before = c;
    }
    return begins(game) || (initials.size() >= 2 && begins(initials));
}

// Why an item cannot be earned here, in plain words (the engine's detail, achievements.cpp, is for the log).
// Returns the English text, to be shown with tr().
inline const char *plain_reason(std::string_view why)
{
    if (why == "not available on this game version" || why == "the list does not fit the current version of the game")
        return TR("Not available on this game version");
    if (why.find("encrypted") != std::string_view::npos)
        return TR("Not available yet: this game's save cannot be read");
    return TR("Not available: " EDEN_APP_NAME " cannot check this one");
}

} // namespace pe::ui::achievement_view
