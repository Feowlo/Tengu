// SPDX-License-Identifier: GPL-3.0-or-later
#include "pe/ui/user_page.hpp"

#include "pe/core/strings.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <utility>

namespace pe::ui
{

using What = UserResult::What;
using Kind = UserPage::Item::Kind;

// ---------------------------------------------------------------- what the page does

bool UserPage::open(const UserHost &host, UserRequest request)
{
    close();
    host_ = host;
    request_ = std::move(request);
    hidden_shown_ = request_.everyone || request_.manage;
    removing_ = false;
    message_ = nullptr;
    load();
    if (!request_.edit.empty())
    {
        subject_ = request_.edit;
        if (subject() == nullptr)
            return false;
        go(Page::characters, subject()->character);
    }
    else if (request_.only_add)
    {
        if (!can_add())
            return false;
        go(Page::new_character, 0);
    }
    else
    {
        page_ = Page::users;
        lay_out();
        if (items_.empty())
            return false;
        to_users(request_.mark);
    }
    open_ = !items_.empty();
    settle();
    return open_;
}

void UserPage::close()
{
    if (stop_)
        *stop_ = true;
    if (typing_.valid())
        typing_.wait();
    typing_ = {};
    stop_.reset();
    open_ = false;
}

void UserPage::load()
{
    people_ = host_.people();
    ++loads_;
}

const UserPerson *UserPage::subject() const
{
    const auto at = std::find_if(people_.begin(), people_.end(), [&](const UserPerson &p) { return p.id == subject_; });
    return at == people_.end() ? nullptr : &*at;
}

bool UserPage::can_add() const
{
    return request_.add && static_cast<int>(people_.size()) < kMost;
}

void UserPage::lay_out()
{
    items_.clear();
    if (page_ == Page::characters || page_ == Page::new_character)
    {
        for (int i = 0; i < static_cast<int>(characters_.size()); ++i)
            items_.push_back({Kind::character, i});
        return;
    }
    const auto taken = [&](const UserPerson &p) {
        return std::find(request_.taken.begin(), request_.taken.end(), p.id) != request_.taken.end();
    };
    // Not in this user's games: a game is not offered them, unless they play already.
    const auto playing = std::find_if(people_.begin(), people_.end(), [](const UserPerson &p) { return p.current; });
    const auto left_out = [&](const UserPerson &p) {
        return request_.everyone && !p.current && p.player == 0 && playing != people_.end() &&
               std::find(playing->left_out.begin(), playing->left_out.end(), p.id) != playing->left_out.end();
    };
    // (Whoever is playing is always there.)
    const auto away = [](const UserPerson &p) { return p.hidden && !p.current && p.player == 0; };
    bool more = false;
    for (const bool hidden : {false, true})
        for (int i = 0; i < static_cast<int>(people_.size()); ++i)
        {
            const UserPerson &p = people_[static_cast<std::size_t>(i)];
            if (taken(p) || left_out(p) || away(p) != hidden)
                continue;
            if (!hidden || hidden_shown_)
                items_.push_back({Kind::user, i});
            else
                more = true;
        }
    if (can_add())
        items_.push_back({Kind::add, 0});
    if (more)
        items_.push_back({Kind::show_hidden, 0});
    // A game that has nobody else to choose, and none to add, is not left without an answer.
    if (items_.empty())
        for (int i = 0; i < static_cast<int>(people_.size()); ++i)
            if (!taken(people_[static_cast<std::size_t>(i)]))
                items_.push_back({Kind::user, i});
}

void UserPage::go(Page page, int cursor)
{
    page_ = page;
    removing_ = false;
    if (page == Page::characters)
        characters_ = host_.characters(subject_);
    else if (page == Page::new_character)
        characters_ = host_.characters("");
    ++loads_;
    lay_out();
    cursor_ = std::clamp(cursor, 0, std::max(count() - 1, 0));
    at_.snap(static_cast<float>(cursor_));
}

void UserPage::to_users(const std::string &mark)
{
    load();
    int cursor = 0;
    page_ = Page::users;
    lay_out();
    for (int i = 0; i < static_cast<int>(items_.size()); ++i)
        if (items_[static_cast<std::size_t>(i)].kind == Kind::user &&
            people_[static_cast<std::size_t>(items_[static_cast<std::size_t>(i)].index)].id == mark)
            cursor = i;
    go(Page::users, cursor);
}

std::vector<UserPage::Row> UserPage::rows() const
{
    std::vector<Row> out{Row::name, Row::character, Row::character_name, Row::hidden};
    if (host_.leave_out && people_.size() > 1)
        out.push_back(Row::others);
    if (request_.manage && host_.remove && subject() != nullptr && !subject()->current && people_.size() > 1)
        out.push_back(Row::remove);
    return out;
}

int UserPage::row_of(Row row) const
{
    const std::vector<Row> list = rows();
    return static_cast<int>(std::find(list.begin(), list.end(), row) - list.begin());
}

std::vector<const UserPerson *> UserPage::others() const
{
    std::vector<const UserPerson *> out;
    for (const UserPerson &p : people_)
        if (p.id != subject_)
            out.push_back(&p);
    return out;
}

int UserPage::count() const
{
    return page_ == Page::user    ? static_cast<int>(rows().size()) :
           page_ == Page::others  ? static_cast<int>(others().size()) :
           page_ == Page::restart ? 2 :
                                    static_cast<int>(items_.size());
}

UserResult UserPage::switch_other()
{
    const UserPerson *owner = subject();
    const std::string other = others()[static_cast<std::size_t>(cursor_)]->id;
    const bool out = std::find(owner->left_out.begin(), owner->left_out.end(), other) == owner->left_out.end();
    message_ = nullptr;
    if (!host_.leave_out(subject_, other, out))
    {
        tell(TR("Could not save. Please try again."), true);
        return {What::refused, {}};
    }
    const bool in_their_game = (request_.running || request_.everyone) && owner->current;
    load();
    if (in_their_game)
        tell(TR("Some games show it only after their next start."));
    return {What::changed, subject_};
}

void UserPage::tell(const char *english, bool warning, std::string with)
{
    message_ = english;
    message_warning_ = warning;
    message_with_ = std::move(with);
}

UserResult UserPage::press(UserKey key)
{
    if (!open_ || typing_.valid())
        return {};
    const bool list = page_ == Page::user || page_ == Page::others;
    const int step = key == (list ? UserKey::up : UserKey::left) ? -1 : key == (list ? UserKey::down : UserKey::right) ? 1 : 0;
    if (step != 0)
    {
        if (cursor_ + step < 0 || cursor_ + step >= count())
            return {What::edge, {}};
        cursor_ += step;
        removing_ = false;
        message_ = nullptr;
        return {What::moved, {}};
    }
    if (key == UserKey::circle)
    {
        message_ = nullptr;
        switch (page_)
        {
        case Page::users:
            if (request_.must)
                return {};
            open_ = false;
            return {What::cancelled, {}};
        case Page::characters:
            if (!request_.edit.empty())
            {
                open_ = false;
                return {What::cancelled, {}};
            }
            go(Page::user, 1);
            return {What::back, {}};
        case Page::new_character:
            if (request_.only_add)
            {
                open_ = false;
                return {What::cancelled, {}};
            }
            to_users({});
            for (int i = 0; i < static_cast<int>(items_.size()); ++i)
                if (items_[static_cast<std::size_t>(i)].kind == Kind::add)
                    go(Page::users, i);
            return {What::back, {}};
        case Page::others:
            go(Page::user, row_of(Row::others));
            return {What::back, {}};
        default:
            to_users(subject_);
            return {What::back, {}};
        }
    }
    if (page_ == Page::others)
        return key == UserKey::cross ? switch_other() : UserResult{};
    if (page_ == Page::user)
        return key == UserKey::cross ? press_row(rows()[static_cast<std::size_t>(cursor_)]) : UserResult{};
    if (page_ == Page::restart)
    {
        if (key != UserKey::cross)
            return {};
        if (cursor_ == 0)
        {
            to_users(subject_);
            return {What::back, {}};
        }
        open_ = false;
        return {What::chosen, subject_};
    }
    if (key == UserKey::square && page_ == Page::users && request_.skip)
    {
        open_ = false;
        return {What::without, {}};
    }
    const Item item = items_[static_cast<std::size_t>(cursor_)];
    if (key == UserKey::cross)
        return choose(item);
    if (key == UserKey::triangle && item.kind == Kind::user)
    {
        subject_ = people_[static_cast<std::size_t>(item.index)].id;
        message_ = nullptr;
        go(Page::user, 0);
        return {What::opened, {}};
    }
    return {};
}

UserResult UserPage::choose(const Item &item)
{
    message_ = nullptr;
    switch (item.kind)
    {
    case Kind::add:
        go(Page::new_character, 0);
        return {What::opened, {}};
    case Kind::show_hidden:
    {
        // The mark goes to the first of them.
        const auto first = std::find_if(people_.begin(), people_.end(), [](const UserPerson &p) { return p.hidden && !p.current && p.player == 0; });
        hidden_shown_ = true;
        to_users(first == people_.end() ? std::string{} : first->id);
        return {What::opened, {}};
    }
    case Kind::user:
    {
        const UserPerson &person = people_[static_cast<std::size_t>(item.index)];
        subject_ = person.id;
        if (request_.manage)
        {
            go(Page::user, 0);
            return {What::opened, {}};
        }
        if (request_.running && person.current)
        {
            open_ = false;
            return {What::cancelled, {}};
        }
        if (request_.running)
        {
            go(Page::restart, 0);
            return {What::opened, {}};
        }
        open_ = false;
        return {What::chosen, person.id};
    }
    case Kind::character:
        break;
    }
    if (page_ == Page::new_character)
        return type(false);
    if (!host_.change(subject_, item.index))
    {
        tell(TR("Could not save. Please try again."), true);
        return {What::refused, {}};
    }
    if (!request_.edit.empty())
    {
        open_ = false;
        return {What::chosen, subject_};
    }
    load();
    go(Page::user, 1);
    if (request_.running || request_.everyone)
        tell(TR("Some games show it only after their next start."));
    return {What::changed, subject_};
}

UserResult UserPage::press_row(Row row)
{
    const UserPerson person = *subject();
    const bool sure = std::exchange(removing_, false);
    message_ = nullptr;
    switch (row)
    {
    case Row::name:
        return type(false);
    case Row::character_name:
        return type(true);
    case Row::character:
        go(Page::characters, person.character);
        return {What::opened, {}};
    case Row::hidden:
        if (!person.hidden && std::count_if(people_.begin(), people_.end(), [](const UserPerson &p) { return !p.hidden; }) < 2)
        {
            tell(TR("At least one user must stay visible."), true);
            return {What::refused, {}};
        }
        if (!host_.hide(person.id, !person.hidden))
            break;
        load();
        if (!person.hidden)
            tell(TR("Hidden. Everything is kept; \"Show hidden users\" at the end of the row brings it back."));
        return {What::changed, person.id};
    case Row::others:
        go(Page::others, 0);
        return {What::opened, {}};
    case Row::remove:
        if (!sure)
        {
            removing_ = true;
            tell(TR("Press again to take {0} off the list. The save data stays on the console."), true, person.name);
            return {What::opened, {}};
        }
        if (!host_.remove(person.id))
            break;
        to_users({});
        tell(TR("Removed from the list. The save data stays on the console."));
        return {What::changed, {}};
    }
    tell(TR("Could not save. Please try again."), true);
    return {What::refused, {}};
}

UserResult UserPage::type(bool character)
{
    std::string initial;
    if (const UserPerson *person = page_ == Page::user ? subject() : nullptr)
        initial = character ? person->character_name : person->name;
    typing_character_ = character;
    stop_ = std::make_shared<std::atomic<bool>>(false);
    try
    {
        typing_ = std::async(std::launch::async, [ask = host_.ask_name, initial, character, stop = stop_] { return ask(initial, character, *stop); });
    }
    catch (const std::exception &)
    {
        typing_ = {};
        if (page_ == Page::new_character)
            return typed({}); // (a name is found for them)
        tell(TR("The keyboard could not be opened."), true);
        return {What::refused, {}};
    }
    return {What::typing, {}};
}

UserResult UserPage::poll()
{
    if (!open_ || !typing_.valid() || typing_.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
        return {};
    std::optional<std::string> name;
    bool failed = false;
    try
    {
        name = typing_.get();
    }
    catch (const std::exception &)
    {
        failed = true;
    }
    typing_ = {};
    if (failed && page_ == Page::new_character)
        return typed({});
    if (failed)
    {
        tell(TR("The keyboard could not be opened."), true);
        return {What::refused, {}};
    }
    return name ? typed(*name) : UserResult{What::back, {}};
}

UserResult UserPage::typed(const std::string &name)
{
    if (page_ == Page::new_character)
    {
        const auto made = host_.make(cursor_, name);
        if (!made)
        {
            tell(TR("Could not save. Please try again."), true);
            return {What::refused, {}};
        }
        // Over a game nobody was asked in, and in the settings, adding is not switching.
        if (!request_.running && !request_.manage)
        {
            open_ = false;
            return {What::chosen, *made};
        }
        to_users(*made);
        if (request_.running)
            tell(TR("Added. The game's own list of users has them now; some games only after they start again."));
        return {What::changed, *made};
    }
    const UserNamed named = host_.rename(subject_, name, typing_character_);
    if (named == UserNamed::failed || named == UserNamed::empty)
    {
        tell(named == UserNamed::empty ? TR("That can't be a name, so the old one stays.") : TR("Could not save. Please try again."), true);
        return {What::refused, {}};
    }
    load();
    if (named == UserNamed::cut)
        tell(TR("The name was too long and was shortened."));
    else if (named == UserNamed::numbered && subject() != nullptr)
        tell(TR("Another user has that name. This one is now {0}."), false, subject()->name);
    return {What::changed, subject_};
}

void UserPage::update(float dt, float omega)
{
    if (omega <= 0.0f)
        return settle();
    tween::kick(at_, static_cast<float>(cursor_), omega);
    at_.update(dt, omega);
}

void UserPage::settle()
{
    at_.snap(static_cast<float>(cursor_));
}

} // namespace pe::ui
