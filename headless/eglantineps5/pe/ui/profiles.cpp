// EglantinePS5 - Launcher: who is playing: the corner at the top left, and the users' page (user_page.hpp) that opens
// from it and from Settings > Users.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/home_layout.hpp"
#include "pe/ui/launcher.hpp"
#include "pe/ui/shaped.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pe::ui
{

using audio::Cue;

namespace
{
constexpr float kCornerPicture = 48.0f, kCornerName = 176.0f; // the name's room
constexpr float kFlash = 1.6f;                                // the corner is lit after a switch

// "<...>/characters/emo/profile.jpg": emo.
std::string character_of_picture(const std::string &picture)
{
    const std::size_t end = picture.rfind('/'), start = end == std::string::npos || end == 0 ? std::string::npos : picture.rfind('/', end - 1);
    return start == std::string::npos ? std::string{} : picture.substr(start + 1, end - start - 1);
}
} // namespace

void Launcher::read_profiles()
{
    profiles_ = services_.profiles();
    playing_.clear();
    playing_picture_.clear();
    const std::string before = std::exchange(playing_character_, {});
    const int before_at = std::exchange(playing_at_, -1);
    for (const Profile &profile : profiles_)
        if (profile.playing)
        {
            playing_ = profile.name;
            playing_at_ = static_cast<int>(&profile - profiles_.data());
            if (profile.picture >= 0 && profile.picture < static_cast<int>(profile.pictures.size()))
                playing_picture_ = profile.pictures[static_cast<std::size_t>(profile.picture)];
            // (With a picture from elsewhere: the first one's, which is the character it has else.)
            const bool elsewhere = profile.own_picture && profile.picture + 1 == static_cast<int>(profile.pictures.size());
            playing_character_ = elsewhere ? character_of_picture(profile.pictures.front()) : character_of_picture(playing_picture_);
        }
    // Another character was chosen: its theme, unless the player had chosen another one than the character's own.
    if (playing_character_ != before && !before.empty() && playing_at_ == before_at)
    {
        prefs_ = services_.preferences();
        if (prefs_.surfaces == look_for({}, before))
            prefs_.surfaces.clear();
        apply_look();
    }
}

// Who is playing is not asked with one user to choose from: shown off, and as it was set when there is a second.
void Launcher::settle_ask(PageRow &row) const
{
    if (std::count_if(profiles_.begin(), profiles_.end(), [](const Profile &p) { return !p.hidden; }) > 1)
        return;
    row.enabled = row.on = row.changed = false;
    row.reason = tr("There is only one user to choose from.");
}

// The page's work, done by the services. A user's id here is their place in the list.
UserHost Launcher::user_host()
{
    const auto place = [](const std::string &id) { return id.empty() ? -1 : std::atoi(id.c_str()); };
    UserHost host;
    host.people = [this]
    {
        read_profiles();
        std::vector<UserPerson> people;
        for (std::size_t i = 0; i < profiles_.size(); ++i)
        {
            const Profile &from = profiles_[i];
            UserPerson person;
            person.id = std::to_string(i);
            person.name = from.name;
            person.character_name = from.character;
            if (from.picture >= 0 && from.picture < static_cast<int>(from.pictures.size()))
                person.picture = from.pictures[static_cast<std::size_t>(from.picture)];
            // (The first picture is the default one, which is one of the characters after it.)
            person.character = from.picture - 1;
            for (std::size_t at = 1; from.picture == 0 && at < from.pictures.size(); ++at)
                if (from.pictures[at] == from.pictures[0])
                    person.character = static_cast<int>(at) - 1;
            person.current = from.playing;
            person.hidden = from.hidden;
            for (const int other : from.left_out)
                person.left_out.push_back(std::to_string(other));
            people.push_back(std::move(person));
        }
        return people;
    };
    host.characters = [this, place](const std::string &id)
    {
        // (A new user has no picture of their own from elsewhere: only the characters.)
        const int at = place(id);
        const Profile *from = at >= 0 && at < static_cast<int>(profiles_.size()) ? &profiles_[static_cast<std::size_t>(at)] :
                              profiles_.empty()                                  ? nullptr :
                                                                                   &profiles_.front();
        if (from == nullptr || from->pictures.empty())
            return std::vector<std::string>{};
        return std::vector<std::string>(from->pictures.begin() + 1, from->pictures.end() - (at < 0 && from->own_picture ? 1 : 0));
    };
    host.change = [this, place](const std::string &id, int character) { return services_.choose_profile_picture(place(id), character + 1); };
    host.rename = [this, place](const std::string &id, const std::string &name, bool character)
    {
        switch (character ? services_.name_character(place(id), name) : services_.name_profile(place(id), name))
        {
        case NameResult::saved:
            return UserNamed::saved;
        case NameResult::cut:
            return UserNamed::cut;
        case NameResult::numbered:
            return UserNamed::numbered;
        case NameResult::empty:
            return UserNamed::empty;
        default:
            return UserNamed::failed;
        }
    };
    host.hide = [this, place](const std::string &id, bool hidden) { return services_.hide_profile(place(id), hidden); };
    host.leave_out = [this, place](const std::string &id, const std::string &other, bool out) {
        return services_.leave_out_profile(place(id), place(other), out);
    };
    host.remove = [this, place](const std::string &id) { return services_.remove_profile(place(id)); };
    host.make = [this](int character, const std::string &name) -> std::optional<std::string>
    {
        const int made = services_.add_profile();
        if (made < 0)
            return std::nullopt;
        (void)services_.choose_profile_picture(made, character + 1);
        if (!name.empty())
            (void)services_.name_profile(made, name);
        return std::to_string(made);
    };
    host.ask_name = [this](const std::string &initial, bool character, const std::atomic<bool> &stop)
    { return services_.ask_profile_name(initial, character, stop); };
    return host;
}

void Launcher::open_profiles(bool manage)
{
    UserRequest request;
    request.manage = manage;
    for (std::size_t i = 0; i < profiles_.size(); ++i)
        if (profiles_[i].playing)
            request.mark = std::to_string(i);
    if (!user_page_.open(user_host(), std::move(request)))
    {
        say(tr("Could not save. Please try again."), true);
        cue(Cue::error);
        return;
    }
    modal_ = modal_shown_ = Modal::profiles;
    message_.clear();
    cue(Cue::modal_open);
}

void Launcher::press_profiles(Key key)
{
    static constexpr std::pair<Key, UserKey> kKeys[] = {
        {Key::left, UserKey::left},   {Key::right, UserKey::right},   {Key::up, UserKey::up},
        {Key::down, UserKey::down},   {Key::cross, UserKey::cross},   {Key::circle, UserKey::circle},
        {Key::square, UserKey::square}, {Key::triangle, UserKey::triangle}, {Key::touchpad, UserKey::circle}};
    // (R1 goes back to the page bar's first page, which L1 came from.)
    if (key == Key::r1 && user_page_.page() == UserPage::Page::users)
        return user_did(user_page_.press(UserKey::circle));
    for (const auto &[from, to] : kKeys)
        if (from == key)
            return user_did(user_page_.press(to));
}

void Launcher::user_did(const UserResult &result)
{
    using What = UserResult::What;
    switch (result.what)
    {
    case What::nothing:
    case What::edge: // (press() has a bump for a move that went nowhere)
        return;
    case What::moved:
        return cue(Cue::focus);
    case What::opened:
        return cue(Cue::open);
    case What::back:
        return cue(Cue::back);
    case What::typing:
        return cue(Cue::select);
    case What::refused:
        return cue(Cue::error);
    case What::changed:
        read_profiles();
        return cue(Cue::saved);
    case What::without:
    case What::cancelled:
        close_modal();
        return;
    case What::chosen:
        close_modal();
        return play_as(std::atoi(result.id.c_str()));
    }
}

// Another user plays from now on: their settings and look, their recent games, play time and achievements.
void Launcher::play_as(int index)
{
    if (index < 0 || index >= static_cast<int>(profiles_.size()))
        return;
    if (!profiles_[static_cast<std::size_t>(index)].playing)
    {
        if (services_.room_status().phase != Eden::Multiplayer::Phase::Idle)
        {
            services_.leave_room();
            say(tr("Leaving the room. Choose the user again once you have left."));
            return;
        }
        if (!services_.choose_profile(index))
        {
            say(tr("Could not save. Please try again."), true);
            cue(Cue::error);
            return;
        }
        read_profiles();
        prefs_ = services_.preferences();
        apply_look();
        read_home();
        home_pick_ = 0;
        home_shown_ = 0;
        home_row_scroll_.snap(0.0f);
    }
    say(fill(tr("Playing as {0}"), {playing_}));
    corner_flash_ = kFlash;
    cue(Cue::toggle);
}

void Launcher::update_users(float dt)
{
    corner_flash_ = std::max(0.0f, corner_flash_ - dt);
    if (modal_ != Modal::profiles)
        return;
    user_did(user_page_.poll());
    user_page_.update(dt, motion() > 0.0f ? motion_spec::style().item_omega : 0.0f);
}

void Launcher::say_profile_arrival()
{
    const ProfileArrival arrival = services_.take_profile_arrival();
    if (arrival.what == ProfileArrival::What::made)
        say(fill(tr("{0} is a new user here, with save data of their own. The picture at the top left changes who plays."), {playing_}));
    else if (arrival.what == ProfileArrival::What::full)
        say(fill(tr("There are eight users already. {0} plays as {1}, with that user's save data."), {arrival.user, playing_}), true);
}

// ---- the corner: the picture and name of who is playing, before the page bar's names ----

float Launcher::draw_user_corner(Canvas &c, float x, float cy)
{
    gfx::DrawList &list = c.list;
    const bool here = page_bar_focus_ && top_level(screen_) && bar_page_ < 0;
    const float size = th().size_text, r = kCornerPicture * 0.5f;
    const std::string name = c.fonts.font->fit(c.fonts.font->drawable(playing_), text_size(size), kCornerName);
    const float named = c.fonts.font->measure(name, text_size(size));
    const float wide = kCornerPicture + 14.0f + named;
    // Marked as the bar's names are (tab_bar.cpp).
    const Rect at{x, cy - r, wide, kCornerPicture};
    if (here && painted())
    {
        const Rect paint{x - 22.0f, cy - 37.0f, wide + 30.0f, 74.0f};
        mark(c, paint, motion_spec::paint_laid());
        motion_spec::drawn(paint, 0.0f);
    }
    else if (here && crafted())
        focus_ring(c, nav_plate(), {x - 10.0f, cy - r - 4.0f, wide + 22.0f, kCornerPicture + 8.0f}, 1.0f);
    else if (here)
        list.rounded_rect({x - 8.0f, cy - r - 6.0f, wide + 20.0f, kCornerPicture + 12.0f}, r + 6.0f, th().text.with_alpha(0.16f));
    const OnMark ink(here && painted() ? motion_spec::paint_ink(at) : 0.0f);
    // After a switch it is lit for a moment, and lands with a small bounce.
    const float lit = tween::clamp01(corner_flash_ / kFlash);
    const float bounce = std::sin(3.14159265f * tween::clamp01((1.0f - lit) * 4.0f)) * (lit > 0.0f ? 1.0f : 0.0f) * motion();
    list.push_transform(1.0f + 0.16f * bounce, x + r, cy, 0.0f, 0.0f);
    if (lit > 0.0f)
        list.halo({x - 2.0f, cy - r - 2.0f, kCornerPicture + 4.0f, kCornerPicture + 4.0f}, r + 2.0f, 22.0f, th().accent.with_alpha(0.9f * lit));
    cover(c, playing_picture_, {x, cy - r, kCornerPicture, kCornerPicture}, r);
    list.pop_transform();
    text(c, name, x + kCornerPicture + 14.0f, baseline(kBarRow, TabBar::kHeight, size), size, here || lit > 0.0f || look_style() != nullptr ? th().title : th().copy);
    return wide;
}

// The character of a profile picture (characters/<id>/profile.jpg) whole; its picture alone until its figure is read, and for
// one that has none.
void Launcher::draw_user_figure(Canvas &c, const std::string &picture, float cx, float foot, float tall)
{
    if (picture != chosen_picture_)
    {
        chosen_picture_ = picture;
        chosen_character_ = character_of_picture(picture);
        chosen_figure_ = services_.figure_file(chosen_character_);
        chosen_still_ = chosen_figure_.empty() ? services_.character_picture(chosen_character_, "still") : std::string{};
    }
    // (Each at its own size on Home, all of them smaller by as much: a person is about 1.75 m.)
    const float per_metre = home::home_character(chosen_character_).per_metre * tall / (1.75f * 477.0f);
    const gfx::Figure::Shown figure = chosen_figure_.empty() ? gfx::Figure::Shown{} : textures_.figure(chosen_figure_, per_metre, motion() <= 0.0f);
    const float in = figure.texture != 0 ? tween::cubic_out(figure.in) : 0.0f;
    const Textures::Still &still = textures_.still(2, chosen_still_);
    if (still.texture != 0)
    {
        const float h = tall, w = still.width * h / std::max(1.0f, still.height);
        return c.list.image(still.texture, {std::round(cx - w * 0.5f), std::round(foot - h), w, h}, {0.0f, 0.0f, 1.0f, 1.0f}, Color{1.0f, 1.0f, 1.0f, 1.0f});
    }
    if (chosen_figure_.empty())
    {
        const float r = tall * 0.30f;
        cover(c, picture, {cx - r, foot - tall * 0.5f - r, 2.0f * r, 2.0f * r}, r);
    }
    if (figure.texture == 0)
        return;
    const float h = std::round(per_metre * figure.tall), w = h * figure.aspect;
    c.list.image(figure.texture, {std::round(cx - w * figure.middle), std::round(foot - h * (1.0f - figure.foot)), w, h}, {0.0f, 0.0f, 1.0f, 1.0f},
                 Color{1.0f, 1.0f, 1.0f, in});
}

void Launcher::draw_profiles(Canvas &c, float open)
{
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    // The theme's ground a little darker; with high contrast the blurred background, much darker.
    c.backdrop.draw(list, c.textures, look_style() != nullptr ? 0.25f : 0.58f, 0.0f);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, 16.0f * (1.0f - open) * motion());
    UserListPaint paint(list, *c.fonts.font, c.fonts.texture);
    paint.texture_of = [&c](const std::string &file, float side) { return c.textures.cover(file, side).texture; };
    if (look_style() != nullptr)
    {
        paint.corner_of = [](float radius) { return shaped::corner(shaped::Size::picture, 2.0f * radius); };
        paint.frame_of = [&list](const Rect &r, float radius, float alpha)
        {
            list.push_opacity(alpha);
            // (A row's is thin: the next row is 8 px on.)
            const bool row = r.w > 2.0f * r.h;
            shaped::drawn(list, r, radius, look_style()->mark_edge, row ? 1.0f : 5.0f, row ? 1.0f : 3.0f, row ? 2.5f : 4.0f);
            list.pop_opacity();
        };
        paint.hint_bar = [&c](const std::vector<UserHint> &keys)
        {
            constexpr Pad kPads[] = {Pad::leftright, Pad::leftright, Pad::updown, Pad::updown, Pad::cross, Pad::circle, Pad::triangle, Pad::square};
            std::vector<Hint> hints;
            for (const UserHint &key : keys)
                if (key.on)
                    hints.push_back({kPads[static_cast<std::size_t>(key.key)], key.text.c_str()}); // (in the language already)
            draw_hint_bar(c, hints);
        };
    }
    // A character is chosen by all of it, not by its face alone.
    paint.figure_of = [this, &c](const std::string &picture, float cx, float foot, float tall) { draw_user_figure(c, picture, cx, foot, tall); };
    const OnGround straight(Lies::ground);
    user_page_.draw(paint);
    list.pop_transform();
    list.pop_opacity();
}

} // namespace pe::ui
