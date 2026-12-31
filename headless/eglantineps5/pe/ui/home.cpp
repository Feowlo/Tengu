// EglantinePS5 - Launcher home: the chosen game on a card over its art, the other games beside it.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/home_layout.hpp"
#include "pe/ui/paint_page.hpp"
#include "pe/ui/shaped.hpp"
#include "pe/gfx/paint.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace pe::ui
{

using audio::Cue;
using namespace home;

namespace
{

const Color kWhite{1.0f, 1.0f, 1.0f, 1.0f};
const Color kBlack{0.0f, 0.0f, 0.0f, 1.0f};

// Home is one game at a time (the redesign's concept C), as the PS5's home screen: one row of every
// game on the console, the most recently played first (Services::play_time; the order does not
// change while Home shows). The focused game IS the big card at the row's start: its key art whole,
// in its own shape; the games after it trail to its right as small squares. Left and Right slide
// the whole row (home_row_scroll_): the card shrinks into a square and leaves at the left while the
// next square grows into the card (Left the other way). The card is the game's wide picture, or a larger square (Settings >
// Appearance > Game pictures on Home). Behind all, the card's game's clean wide picture; at the lower left its name, how much
// it was played, Play, Game settings and what was won in it (home_parts.cpp).
// Items, by home_focus_: 0 Play, 1 Game settings, 2 the card (the row), 3 the trophies.
constexpr float kBanner = 460.0f / 215.0f; // the wide picture's shape, as SteamGridDB has them: shown whole, never cut
constexpr float kCardMinAspect = 1.5f;
constexpr float kCardMaxAspect = 2.15f; // SteamGridDB's 920x430: the widest card, whole
constexpr float kSmallLine = 40.0f;   // to a small line
constexpr float kButtonsAfter = 42.0f; // the last line's baseline to the buttons' top
constexpr float kChosenLift = 6.0f;   // the card rises this much while a button has the focus
constexpr float kButtonWidth = 240.0f;
constexpr float kSettingsWidth = 288.0f;
constexpr float kButtonWidest = 360.0f;
constexpr float kButtonHeight = 72.0f;
constexpr float kButtonGap = 32.0f; // (the light ring of the one with the focus stays clear of its neighbours)
// (A character's look: larger words, 45 from one to the next, and buttons of 84.)
float small_pitch()
{
    return look_style() != nullptr ? 45.0f : kSmallLine;
}
float button_height()
{
    return look_style() != nullptr ? 84.0f : kButtonHeight;
}
// A cover filling r (cropped to r's shape, never stretched), faded in as it loads.
void cover_fill(Canvas &c, const std::string &path, const Rect &r, float radius, float edge)
{
    const Cover image = c.textures.cover(path, 256.0f);
    const float fade = image.texture != 0 ? tween::cubic_out(image.age / 0.22f) : 0.0f;
    if (fade < 1.0f)
    {
        // A dark square until the cover is ready; the app's mark when the game has none.
        c.list.gradient_rect(r, radius, th().cover_top, th().cover_bottom);
        if (image.missing && c.textures.brand() != 0)
        {
            const float side = std::min(r.w, r.h);
            c.list.rounded_image(c.textures.brand(), {r.x + (r.w - side) * 0.5f, r.y + (r.h - side) * 0.5f, side, side},
                                 {0.0f, 0.0f, 1.0f, 1.0f}, radius, kWhite.with_alpha(0.92f));
        }
    }
    if (image.texture != 0)
    {
        const float shape = r.w / std::max(1.0f, r.h);
        Rect uv{0.0f, 0.0f, 1.0f, 1.0f};
        if (shape > 1.0f)
        {
            uv.h = 1.0f / shape;
            uv.y = (1.0f - uv.h) * 0.5f;
        }
        else
        {
            uv.w = shape;
            uv.x = (1.0f - uv.w) * 0.5f;
        }
        c.list.rounded_image(image.texture, r, uv, radius, kWhite.with_alpha(fade));
    }
    // (`edge`: its hairline gives way to the focus ring on the game being the card.)
    if (edge > 0.01f)
        c.list.bordered_rect(r, radius, kWhite.with_alpha(0.0f), 1.0f, kWhite.with_alpha(0.10f * edge));
}

// A button's own colour, without the focus.
void button_rest(Canvas &c, const Rect &r, bool primary)
{
    if (look_style() != nullptr)
        shaped::drawn(c.list, {r.x, r.y, r.w, r.h - 6.0f}, 20.0f, primary ? look_style()->mark_edge : shaped::kCream, 5.0f, 5.0f, 4.0f, primary ? 1 : 2);
    else
        plate_rest(c, button_plate(), r);
}
// A cover in its rim.
void cover_plate(Canvas &c, const std::string &path, const Rect &r)
{
    shaped::picture_rim(c, r, 0.0f);
    cover_fill(c, path, r, shaped::corner(shaped::Size::picture, r.h), 0.0f);
}
// The picture of the game on the card, in r with its rim (`focus` 0..1); `texture` 0: not there yet.
void card_picture(Canvas &c, const Rect &r, std::uint32_t texture, float aspect, float focus)
{
    shaped::picture_rim(c, r, focus);
    const float corner = shaped::corner(shaped::Size::picture, r.h);
    if (texture == 0)
        return c.list.rounded_rect(r, corner, look_style()->raised);
    const Rect whole = gfx::cover_place(r, aspect, {0.0f, 0.5f}); // (as card_art)
    c.list.rounded_image(texture, r, {(r.x - whole.x) / whole.w, (r.y - whole.y) / whole.h, r.w / whole.w, r.h / whole.h}, corner, kWhite);
}

// How many of a game's settings are its own (-1 is "as Settings").
int own_settings(const GameSettings &game)
{
    int count = 0;
    for (int value : {game.renderer, game.resolution, game.filter, game.refresh, game.hud, game.frame_gen,
                      game.frame_gen_type, game.frame_gen_target, game.volume, game.mute,
                      game.vibration, game.language, game.controller, game.memory_size, game.anti_aliasing,
                      game.anisotropy})
        count += value >= 0 ? 1 : 0;
    for (int value : game.performance)
        count += value >= 0 ? 1 : 0;
    count += game.own_mapping ? 1 : 0;
    count += game.rng_seed >= 0 ? 1 : 0;
    return count;
}

// Key art fills the card. Wider than the card, as most of it is, it loses its right end: the logo stands at the left or in
// the middle of such pictures, and is never cut. Art far from a banner's shape is shown whole inside the card instead.
void card_art(gfx::DrawList &list, std::uint32_t texture, float aspect, const Rect &r, float radius, Color tint,
              Color fill)
{
    const float shape = r.w / std::max(1.0f, r.h);
    if (aspect <= 0.0f)
        aspect = shape;
    if (aspect >= kCardMinAspect - 0.02f && aspect <= kCardMaxAspect + 0.02f)
    {
        Rect uv{0.0f, 0.0f, 1.0f, 1.0f};
        if (aspect > shape)
        {
            uv.w = shape / aspect;
        }
        else
        {
            uv.h = aspect / shape;
            uv.y = (1.0f - uv.h) * 0.5f;
        }
        list.rounded_image(texture, r, uv, radius, tint);
        return;
    }
    list.rounded_rect(r, radius, fill.with_alpha(fill.a * tint.a));
    const float w = std::min(r.w, r.h * aspect);
    const float h = w / aspect;
    list.rounded_image(texture, {r.x + (r.w - w) * 0.5f, r.y + (r.h - h) * 0.5f, w, h}, {0.0f, 0.0f, 1.0f, 1.0f},
                       radius * 0.6f, tint);
}

// The four controllers, small in the page bar before the clock (launcher.cpp), as the console's
// own status icons are.
constexpr float kPadsRight = 1656.0f;
Rect pad_rect(int player)
{
    return {kPadsRight - 4.0f * 52.0f + 8.0f + 52.0f * static_cast<float>(player), 57.0f, 44.0f, 31.0f};
}

} // namespace

void Launcher::open_library_at_last()
{
    open_library_at(home_.last_file);
}

void Launcher::open_library_at(const std::string &file)
{
    go_to(Screen::library, true);
    for (int i = 0; i < static_cast<int>(games_.size()); ++i)
    {
        if (games_[static_cast<std::size_t>(i)].file == file)
        {
            library_.reset(library_.count, i);
            refresh_selected_game();
            break;
        }
    }
}

void Launcher::open_home_game_settings(const std::string &file)
{
    // Over Home: the game is chosen in the Library's list (whose game the settings are), and
    // Circle comes back here.
    finish_scan(!games_loaded_);
    home_summary_file_.clear(); // read again when they close: they may have changed
    for (std::size_t i = 0; i < games_.size(); ++i)
        if (games_[i].file == file)
        {
            library_.reset(static_cast<int>(games_.size()), static_cast<int>(i));
            refresh_selected_game();
            open_game_settings();
            return;
        }
    cue(Cue::error);
}

const Game *Launcher::game_of(const std::string &file) const
{
    if (file.empty())
        return nullptr;
    for (const Game &game : games_)
        if (game.file == file)
            return &game;
    return nullptr;
}

const std::vector<Launcher::HomeEntry> &Launcher::home_entries() const
{
    if (home_cache_valid_)
        return home_cache_;
    home_cache_valid_ = true;
    home_cache_.clear();
    if (!home_.setup_ready)
        return home_cache_;
    // Every game on the console (one on a download source is the Library's to fetch), each once:
    // by its file, and by its title (two versions of a game are the game).
    struct Ranked
    {
        HomeEntry entry;
        std::int64_t last;  // its play time's last session (0: none kept)
        int recent;         // its place among the recent games (before play time was kept)
    };
    std::vector<Ranked> ranked;
    const auto add = [&](const std::string &file, const std::string &title, const std::string &cover, int recent, std::uint64_t title_id)
    {
        if (file.empty())
            return;
        HomeEntry entry{file, title, cover, title_id};
        if (const Game *game = game_of(file))
            entry.title_id = game->title_id;
        else if (file == home_.last_file)
            entry.title_id = home_.last_title_id;
        for (const Ranked &in : ranked)
            if (in.entry.file == file || (entry.title_id != 0 && in.entry.title_id == entry.title_id))
                return;
        const std::int64_t last = entry.title_id != 0 ? services_.play_time(entry.title_id).last : 0;
        ranked.push_back({std::move(entry), last, recent});
    };
    if (home_.last_exists)
        add(home_.last_file, home_.last_title, home_.last_cover, 0, 0);
    for (std::size_t i = 0; i < home_.recents.size(); ++i)
        add(home_.recents[i].file, home_.recents[i].title, home_.recents[i].cover, 1 + static_cast<int>(i), home_.recents[i].title_id);
    for (const Game &game : games_)
        if (!game.remote)
            add(game.file, game.name, game.cover, 1 << 20, game.title_id);
    // The most recently played first; then the recent games played before play time was kept;
    // then the ones never played, by name.
    std::stable_sort(ranked.begin(), ranked.end(), [](const Ranked &a, const Ranked &b) {
        if (a.last != b.last)
            return a.last > b.last;
        if (a.recent != b.recent)
            return a.recent < b.recent;
        return std::lexicographical_compare(a.entry.title.begin(), a.entry.title.end(), b.entry.title.begin(),
                                            b.entry.title.end(), [](unsigned char x, unsigned char y)
                                            { return std::tolower(x) < std::tolower(y); });
    });
    home_cache_.reserve(ranked.size());
    for (Ranked &r : ranked)
        home_cache_.push_back(std::move(r.entry));
    return home_cache_;
}

std::string Launcher::played_line(std::uint64_t title_id)
{
    const PlayRecord record = title_id != 0 ? services_.play_time(title_id) : PlayRecord{};
    if (record.last <= 0 && record.seconds == 0)
        return tr("Not played yet");
    const auto count = [](long long n, const char *one, const char *many)
    { return n == 1 ? std::string{one} : fill(many, {std::to_string(n)}); };
    // When: just now, minutes, hours, yesterday, days, months, years.
    const long long ago = std::max<long long>(0, services_.now() - record.last);
    std::string when;
    if (record.last <= 0)
        when.clear();
    else if (ago < 60)
        when = tr("Played just now");
    else if (ago < 3600)
        when = count(ago / 60, tr("Played 1 minute ago"), tr("Played {0} minutes ago"));
    else if (ago < 86400)
        when = count(ago / 3600, tr("Played 1 hour ago"), tr("Played {0} hours ago"));
    else if (ago < 2 * 86400)
        when = tr("Played yesterday");
    else if (ago < 30 * 86400)
        when = fill(tr("Played {0} days ago"), {std::to_string(ago / 86400)});
    else if (ago < 365 * 86400)
        when = count(ago / (30 * 86400), tr("Played 1 month ago"), tr("Played {0} months ago"));
    else
        when = count(ago / (365 * 86400), tr("Played 1 year ago"), tr("Played {0} years ago"));
    // How long in all: minutes under an hour, hours and minutes under ten hours, then hours.
    const long long minutes = static_cast<long long>(record.seconds / 60);
    std::string total;
    if (minutes < 1)
        total = tr("Under a minute in total");
    else if (minutes < 60)
        total = fill(tr("{0} min in total"), {std::to_string(minutes)});
    else if (minutes < 600 && minutes % 60 != 0)
        total = fill(tr("{0} h {1} min in total"), {std::to_string(minutes / 60), std::to_string(minutes % 60)});
    else
        total = fill(tr("{0} h in total"), {std::to_string(minutes / 60)});
    return when.empty() ? total : when + "  /  " + total;
}

const Game *Launcher::home_focused_game() const
{
    const std::vector<HomeEntry> &entries = home_entries();
    const int count = static_cast<int>(entries.size());
    if (count == 0)
        return nullptr;
    return game_of(entries[static_cast<std::size_t>(std::clamp(home_shown_, 0, count - 1))].file);
}

void Launcher::toggle_home_tile(const Game &game)
{
    std::string result;
    const bool changed = services_.set_home_tile(game, !services_.home_tile(game.file), &result);
    game_home_ = services_.home_tile(game.file);
    home_tiles_ = services_.home_tiles();
    say(result, !changed);
    cue(changed ? Cue::toggle : Cue::error);
}

std::vector<Rect> Launcher::home_items() const
{
    const HomeLayout layout = home_layout(prefs_.home_wide());
    const int count = static_cast<int>(home_entries().size());
    std::vector<Rect> items(kHomeItems);
    const bool ready = home_.setup_ready;
    const auto measure = [this](const char *value, float size)
    { return fonts_.font != nullptr ? fonts_.font->measure(value, text_size(size)) : 0.0f; };
    // The card is as wide as its game's art makes it (gliding as the row slides); Play and Game
    // settings under the lines, as wide as their words need.
    const float card_w = home_card_width_.value > 0.0f ? home_card_width_.value : layout.card_h * 16.0f / 9.0f;
    const float top = home_buttons_top_.value > 0.0f ? home_buttons_top_.value :
                                                       layout.first_line + 2.0f * small_pitch() + kButtonsAfter + 14.0f;
    const char *first = count > 0 ? tr("Play") : ready ? tr("Open library") : tr("Open settings");
    // (A character's look: larger letters, and room for its ends.)
    const float letters = look_style() != nullptr ? 30.0f : th().size_text, round = look_style() != nullptr ? 90.0f : 80.0f;
    const float play = std::clamp(measure(first, letters) + round, kButtonWidth, kButtonWidest);
    const float settings = std::clamp(measure(tr("Game settings"), letters) + round, kSettingsWidth,
                                      kButtonWidest + 48.0f);
    items[0] = {kLeft, top, play, button_height()};
    if (count > 0)
    {
        items[1] = {kLeft + play + kButtonGap, top, settings, button_height()};
        items[2] = {kLeft, layout.card_top, card_w, layout.card_h};
        if (home_tally() != nullptr)
            items[3] = {items[1].x + settings + kButtonGap, top, home_trophies_width(), button_height()};
    }
    return items;
}

const std::string &Launcher::home_summary(const std::string &file, std::uint64_t title_id)
{
    // Read once per game shown (the game's own settings come from its file on the console).
    if (file == home_summary_file_)
        return home_summary_;
    home_summary_file_ = file;
    home_summary_.clear();
    home_summary_own_ = 0;
    if (title_id == 0)
        return home_summary_;
    home_summary_ = services_.docked(title_id) ? tr("Docked") : tr("Handheld");
    home_summary_own_ = own_settings(services_.game_settings(title_id));
    return home_summary_;
}

void Launcher::show_home_game(int index)
{
    if (index == home_shown_)
        return;
    // The card and the art behind change over: the next comes in over the one shown.
    home_shown_before_ = home_shown_;
    home_shown_ = index;
    home_shown_mix_ = motion() > 0.0f || painted() ? 0.0f : 1.0f; // (paint fades where nothing may move)
}

void Launcher::slide_home_row(int index)
{
    // The row slides so the game is on the card, on its way at once (tok::kHomeRowSlide); a press while it slides carries on
    // from where it is.
    home_row_scroll_.fly(static_cast<float>(index), tok::kHomeRowSlide);
    home_pick_ = index;
    show_home_game(index);
    motion_spec::art_refocused(); // a new game on the card: its focus frame arrives again
}

void Launcher::press_home(Key key)
{
    const std::vector<HomeEntry> &entries = home_entries();
    const int count = static_cast<int>(entries.size());
    home_pick_ = std::clamp(home_pick_, 0, std::max(0, count - 1));
    const std::vector<Rect> items = home_items();
    const int card = 2;
    // An item that went away (a game removed) gives the focus back to the card (or the button).
    if (home_focus_ < 0 || home_focus_ >= static_cast<int>(items.size()) ||
        items[static_cast<std::size_t>(home_focus_)].w <= 0.0f)
        home_focus_ = count > 0 ? card : 0;
    const bool on_buttons = home_focus_ != card;
    const int before = home_focus_;
    const int before_pick = home_pick_;
    const auto focus = [&](int item) { home_focus_ = item; };
    // (Copies: starting a game or its settings may read the games again, and the row with them.)
    const auto play = [&](int index)
    {
        const HomeEntry entry = entries[static_cast<std::size_t>(index)];
        launch(entry.file, entry.title, entry.cover);
    };

    switch (key)
    {
    case Key::left:
    case Key::right:
    {
        // On the card: the row slides to the next game (or the one before), stopping at its ends
        // (nothing wraps); between the two buttons and the trophies beside them.
        const bool right = key == Key::right;
        if (on_buttons)
        {
            static constexpr std::array<int, 3> kAcross{0, 1, 3};
            const int at = home_focus_ == 3 ? 2 : home_focus_, next = at + (right ? 1 : -1);
            if (next >= 0 && next < 3 && items[static_cast<std::size_t>(kAcross[static_cast<std::size_t>(next)])].w > 0.0f)
                focus(kAcross[static_cast<std::size_t>(next)]);
        }
        else
        {
            const int next = home_pick_ + (right ? 1 : -1);
            if (next < 0 || next >= count)
            {
                cue(Cue::error);
                return;
            }
            slide_home_row(next);
        }
        break;
    }
    case Key::up:
    case Key::down:
    {
        // The page bar, the card, the buttons.
        const bool down = key == Key::down;
        if (count > 0 && on_buttons && !down)
            focus(card);
        else if (!on_buttons && down)
            focus(0);
        else if (!down)
            return to_page_bar(key);
        break;
    }
    case Key::circle:
        return to_page_bar(key);
    case Key::triangle:
        if (const Game *game = home_focused_game())
            open_home_game_settings(std::string{game->file});
        return;
    case Key::square:
        // Its achievements, as in the Library.
        if (const Game *game = home_focused_game(); game != nullptr && !game->remote)
            open_game_achievements(*game);
        return;
    case Key::r2:
        // The focused game's tile on the PS5 home screen, where tiles can be made.
        if (const Game *game = home_focused_game(); game != nullptr && !game->remote && home_tiles_.available)
            toggle_home_tile(*game);
        return;
    case Key::cross:
        press_ = 1.0f;
        home_hl_.press();
        if (!home_.setup_ready)
            go_to(Screen::settings, true); // the setup is not finished: Settings says what is missing
        else if (count == 0)
            go_to(Screen::library, true);
        else if (home_focus_ == 3)
        {
            if (const Game *game = home_focused_game())
                open_game_achievements(*game); // (Circle there comes back to them)
        }
        else if (home_focus_ == 1)
            open_home_game_settings(std::string{entries[static_cast<std::size_t>(home_pick_)].file});
        else
            play(home_pick_);
        return;
    default:
        return;
    }
    if (home_focus_ != before || home_pick_ != before_pick)
        cue(Cue::focus);
}


void Launcher::update_controllers(float dt)
{
    const unsigned now = services_.controllers() & 0xfu;
    bool joined = false;
    bool left = false;
    for (int player = 0; player < 4; ++player)
    {
        const std::size_t index = static_cast<std::size_t>(player);
        const bool on = (now >> player & 1u) != 0;
        controller_lit_[index].target = on ? 1.0f : 0.0f;
        if (!controllers_known_)
        {
            controller_lit_[index].snap(controller_lit_[index].target);
        }
        else if (on != ((controllers_ >> player & 1u) != 0))
        {
            (on ? joined : left) = true;
            if (on)
                controller_pop_[index] = 1.0f;
        }
        controller_lit_[index].update(dt, 10.0f);
        controller_pop_[index] = std::max(0.0f, controller_pop_[index] - dt / 0.5f);
    }
    // One sound however many changed at once; none while a game is starting.
    if ((joined || left) && selected_game_.empty())
        cue(joined ? Cue::saved : Cue::modal_close);
    controllers_ = now;
    controllers_known_ = true;
}

void Launcher::draw_controllers(Canvas &c)
{
    if (textures_.controller() == 0)
        return;
    for (int player = 0; player < 4; ++player)
    {
        const std::size_t index = static_cast<std::size_t>(player);
        const Rect r = pad_rect(player);
        const float lit = tween::clamp01(controller_lit_[index].value);
        // A controller that joins lands with a small bounce.
        const float pop = controller_pop_[index];
        const float bounce = std::sin(3.14159265f * (1.0f - pop)) * pop * motion();
        c.list.push_transform(1.0f + 0.34f * bounce, r.x + r.w * 0.5f, r.y + r.h * 0.5f, 0.0f,
                              -5.0f * bounce);
        controller_icon(c, r, lit);
        c.list.pop_transform();
    }
}

float Launcher::home_shown_share() const
{
    float shown = screen_ == Screen::home ? 1.0f : 0.0f;
    if (transition_.running && (screen_ == Screen::home) != (leaving_ == Screen::home))
    {
        const float e = tween::cubic_out(transition_.progress());
        shown = screen_ == Screen::home ? e : 1.0f - e;
    }
    return shown * tween::cubic_out((intro_ - 0.05f) / 0.5f);
}

// The shown game's own wide picture over the ground, where there is one (not its cover blurred): darker in the corner where
// the words are, behind the page bar and the hints.
void Launcher::draw_look_art(Canvas &c, const LookStyle &look, float page)
{
    look_art_ = 0.0f;
    shaped::set_bright_top(false);
    const std::vector<HomeEntry> &entries = home_entries();
    const int count = static_cast<int>(entries.size());
    if (page <= 0.01f || count == 0)
        return;
    const auto art = [&](int index, float alpha) -> float
    {
        if (index < 0 || index >= count || alpha <= 0.01f)
            return 0.0f;
        const HomeEntry &entry = entries[static_cast<std::size_t>(index)];
        const std::string path = services_.background(entry.title_id, {});
        if (path.empty() || path.find("/blur-") != std::string::npos)
            return 0.0f;
        const Cover image = textures_.background(path);
        if (image.missing || image.texture == 0)
            return 0.0f;
        const float in = alpha * std::clamp(image.age / 0.25f, 0.0f, 1.0f);
        c.list.image(image.texture, {0.0f, 0.0f, 1920.0f, 1080.0f}, {0.0f, 0.0f, 1.0f, 1.0f}, Color{1.0f, 1.0f, 1.0f, in * page});
        return in;
    };
    const float mix = tween::cubic_out(home_art_mix_);
    const bool changing = mix < 1.0f && home_art_before_ != home_art_now_;
    const float before = changing ? art(home_art_before_, 1.0f - mix) : 0.0f;
    look_art_ = std::max(before, art(home_art_now_, changing ? mix : 1.0f)) * page;
    if (look_art_ <= 0.0f)
        return;
    corner_veil(c.list, gfx::mix(look.panel_fill, kBlack, 0.25f), look_art_);
    if (home_art_now_ >= 0 && home_art_now_ < count)
        shaped::set_bright_top(top_light(services_.background(entries[static_cast<std::size_t>(home_art_now_)].title_id, {})) > 0.58f);
    shaped::home_veil(c.list, look_art_);
}

void Launcher::draw_home_art(Canvas &c)
{
    // Behind the page bar and the page: the shown game's clean wide picture over the whole screen
    // (Game::background; without one, its card or cover blurred past reading), darkened toward the
    // text as the concept is. It comes and goes with Home as the pages slide.
    if (const LookStyle *l = look_style(); l != nullptr)
    {
        draw_look_art(c, *l, home_shown_share());
        return;
    }
    const float shown = home_shown_share();
    if (shown <= 0.01f)
        return;
    const std::vector<HomeEntry> entries = home_entries();
    if (entries.empty())
        return;
    gfx::DrawList &list = c.list;
    const Color base = th().base;
    const int count = static_cast<int>(entries.size());
    const auto art = [&](int index, float alpha) // true when it is there whole
    {
        if (index < 0 || index >= count || alpha <= 0.01f)
            return false;
        const HomeEntry &entry = entries[static_cast<std::size_t>(index)];
        const auto nothing = [&] // no picture: the plain ground, not the one of the game before
        {
            list.rounded_rect({0, 0, 1920, 1080}, 0.0f, base.with_alpha(base.a * alpha));
            return alpha >= 1.0f;
        };
        const Cover image = textures_.background(services_.background(entry.title_id, entry.cover));
        if (image.missing)
            return nothing();
        const float in = alpha * std::clamp(image.age / 0.25f, 0.0f, 1.0f);
        if (image.texture != 0)
            list.image(image.texture, {0.0f, 0.0f, 1920.0f, 1080.0f}, {0.0f, 0.0f, 1.0f, 1.0f},
                       Color{1.0f, 1.0f, 1.0f, in});
        return image.texture != 0 && in >= 1.0f;
    };
    c.art_shown = shown;
    list.push_opacity(shown);
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, base);
    // The one shown before stays whole under the next as it fades in (no dip to dark between).
    const float mix = tween::cubic_out(home_art_mix_);
    if (mix < 1.0f && home_art_before_ != home_art_now_)
        art(home_art_before_, 1.0f);
    art(home_art_now_, home_art_before_ >= 0 && home_art_before_ != home_art_now_ ? mix : 1.0f);
    // Dark at the top (the page bar), in the corner with the words, and at the foot (the hints).
    list.gradient_rect({0, 0, 1920, 380}, 0.0f, base.with_alpha(0.72f), base.with_alpha(0.0f));
    corner_veil(list, base, 1.0f);
    list.gradient_rect({0, 900, 1920, 180}, 0.0f, base.with_alpha(0.0f), base.with_alpha(0.85f));
    list.pop_opacity();
}

std::string Launcher::home_second_line(const HomeEntry &entry, bool *warning) const
{
    const bool last = entry.file == home_.last_file && home_.last_exists;
    if (!home_.status.empty())
    {
        *warning = home_.launch_failed;
        return home_.status;
    }
    // The automatic art choice was not sure for this game: said quietly, never in the way.
    // Game settings opens on its Art category.
    if (services_.art_needs_choice(entry.title_id) && !(last && home_.last_caption_warning))
        return tr("Choose its art in Game settings > Art");
    if (!last || home_.last_caption.empty())
        return {};
    *warning = home_.last_caption_warning;
    return home_.last_caption;
}

// How much of the row's last square may lie behind the character.
constexpr float kLastUnder = 0.35f;

// A last square the character covers only a bit of is shown too, unless Appearance says otherwise: by how much.
float Launcher::over_last(float tile) const
{
    return look_style() != nullptr && prefs_.home_last_game ? kLastUnder * tile : 0.0f;
}

void Launcher::draw_home(Canvas &c)
{
    gfx::DrawList &list = c.list;
    const bool paint = painted(); // (the same page: what it lies on is paint, and the focus is the bright stroke)
    c.flat = !paint;
    const PlainType type;
    const bool ready = home_.setup_ready;
    const std::vector<HomeEntry> &entries = home_entries();
    const int count = static_cast<int>(entries.size());
    home_pick_ = std::clamp(home_pick_, 0, std::max(0, count - 1));
    home_shown_ = std::clamp(home_shown_, 0, std::max(0, count - 1));
    home_art_now_ = std::clamp(home_art_now_, 0, std::max(0, count - 1));
    const HomeLayout layout = home_layout(prefs_.home_wide());
    const bool bar = page_bar_focus_;
    if (home_focus_ < 0 || home_focus_ >= static_cast<int>(kHomeItems) || (count == 0 && home_focus_ > 0) || (home_focus_ == 3 && home_tally() == nullptr))
        home_focus_ = count > 0 ? 2 : 0;
    const float card_foot = layout.card_top + layout.card_h;

    // ---- where things go: the row's slide, the card's width (its art's shape), the buttons ----
    const auto key_art = [&](int index, Cover *art)
    {
        const HomeEntry &entry = entries[static_cast<std::size_t>(index)];
        const std::string path = prefs_.home_wide() ? services_.card(entry.title_id) : std::string{};
        if (!path.empty())
            *art = textures_.background(path);
        return !path.empty() && !art->missing; // (one that cannot be read is none)
    };
    const auto width_of = [&](int index)
    {
        Cover art;
        if (!key_art(index, &art))
            return layout.card_h;
        return layout.card_h * (art.aspect > 0.0f ? std::clamp(art.aspect, 1.6f, 2.4f) : kBanner); // (the player's own may have another)
    };
    const LookStyle *const styled = look_style();
    const bool shorter = (styled != nullptr || !prefs_.home_last_game) && home_someone_here();
    const HomeCharacter &who = home_character(home_figure_of_);
    const float clear = styled != nullptr ? who.full_clear : who.clear;
    std::string second;   // a small line under the play time: a setup or launch problem, else what is wrong with the game
    bool second_warning = false;
    if (count > 0)
    {
        // The row's place follows the game on the card (a game removed, a launch: at once).
        if (home_row_scroll_.target != static_cast<float>(home_pick_))
            home_row_scroll_.to(static_cast<float>(home_pick_));
        if (intro_ < 1.0f || std::fabs(home_row_scroll_.value - home_row_scroll_.target) > 8.0f)
            home_row_scroll_.snap(home_row_scroll_.target);
        // The card's width: the two games either side of the slide, mixed by how far it has gone.
        const float scroll = std::clamp(home_row_scroll_.value, 0.0f, static_cast<float>(count - 1));
        const int lo = static_cast<int>(std::floor(scroll));
        const int hi = std::min(lo + 1, count - 1);
        const float part = scroll - static_cast<float>(lo);
        const float wide_lo = width_of(lo), wide_hi = width_of(hi);
        const float wide = wide_lo + (wide_hi - wide_lo) * part;
        // As many squares as fit whole before the right margin, as the concept has them, for each of
        // the two cards; mixed as the width is, so a square at the right comes and goes only by
        // sliding, never at once because the card's shape changed.
        // (Without the last square, Appearance > Last game in the row: one fewer, and none before the character. The games
        // are all still reached: the row slides on under the card.)
        const auto fits_to = [&](float right, float card)
        { return std::floor((right - (kLeft + card + layout.after) + layout.gap) / (layout.tile + layout.gap)); };
        const auto fits = [&](float card)
        {
            const float whole = fits_to(kRight, card);
            const float over = over_last(layout.tile);
            return shorter ? std::max(0.0f, std::min(whole - (over > 0.0f ? 0.0f : 1.0f), fits_to(clear + over, card))) : whole;
        };
        const float fit_lo = fits(wide_lo), fit_hi = fits(wide_hi);
        const float fit = fit_lo + (fit_hi - fit_lo) * part;
        // The slide alone moves them (so both ways are each other's reverse); a key art that arrives
        // late and changes a card's shape is smoothed on its own.
        if (home_row_lo_ == lo && intro_ >= 1.0f && motion() > 0.0f)
        {
            home_width_late_.value += tween::lerp(home_wide_was_[0], home_wide_was_[1], part) - wide;
            home_fit_late_.value += tween::lerp(home_fit_was_[0], home_fit_was_[1], part) - fit;
        }
        home_row_lo_ = lo;
        home_wide_was_ = {wide_lo, wide_hi};
        home_fit_was_ = {fit_lo, fit_hi};
        home_card_width_.snap(home_row_new_.opened(layout.card_h, wide + home_width_late_.value));
        home_fit_.snap(fit + home_fit_late_.value);
        // The key art of the games either side, and the covers of the squares about to come in at the
        // right: ready before they slide in, so none pops up on the way.
        for (const int beside : {home_pick_ - 1, home_pick_ + 1})
            if (beside >= 0 && beside < count)
            {
                Cover next;
                key_art(beside, &next);
            }
        const int ahead = home_pick_ + static_cast<int>(fit);
        for (int i = std::max(0, home_pick_ - 3); i <= std::min(count - 1, ahead + 4); ++i)
            (void)textures_.cover(entries[static_cast<std::size_t>(i)].cover, 256.0f);
        second = home_second_line(entries[static_cast<std::size_t>(home_shown_)], &second_warning);
        // (The buttons keep their place whether the game has a third line or not: they must not step up and down with each game.)
        home_buttons_top_.target = layout.first_line + 2.0f * small_pitch() + kButtonsAfter + 14.0f;
    }
    else
    {
        home_card_width_.target = layout.card_h * kBanner;
        home_card_width_.snap(home_card_width_.target);
        home_buttons_top_.target = card_foot + 48.0f + (home_.status.empty() ? 0.0f : 3.0f * 32.0f + 16.0f);
    }
    if (home_buttons_top_.value <= 0.0f)
        home_buttons_top_.snap(home_buttons_top_.target);
    const std::vector<Rect> items = home_items();
    const float card_w = home_card_width_.value;

    // An item's focus (0..1, the focus style's item spring): how far it has risen.
    const auto lifted_by = [&](int index) { return home_springs_[static_cast<std::size_t>(index)].value; };
    const float button_grow = motion_spec::style().lift;
    // Each band of the screen arrives a moment after the one above it.
    const auto arrive = [&](int band)
    { return tween::cubic_out((intro_ - 0.12f - 0.08f * static_cast<float>(band)) / 0.55f); };
    const auto begin_band = [&](int band, float rise)
    {
        const float e = arrive(band);
        list.push_opacity(e);
        list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - e) * rise * motion());
    };
    const auto end_band = [&]
    {
        list.pop_transform();
        list.pop_opacity();
    };
    // A focused button rises a little and dips when pressed (the Lift: no colour of its own).
    constexpr float kRise = 3.0f;
    const auto lift_scale = [&](float amount, float grow)
    { return 1.0f + (grow * amount - 0.035f * press_ * amount) * motion(); };
    const auto begin_lift = [&](const Rect &r, float amount, float grow)
    {
        list.push_transform(lift_scale(amount, grow), r.x + r.w * 0.5f, r.y + r.h * 0.5f, 0.0f,
                            -kRise * amount * motion());
    };
    constexpr int row_band = 1, text_band = 2;
    const auto band_of = [&](int item) { return item == 2 ? row_band : text_band; };
    // The card's game is chosen (not focused) while Play or Game settings has the focus: the card
    // a little higher, a short accent line under it; no ring, no glow.
    const float chosen = count > 0 ? std::clamp(lifted_by(0) + lifted_by(1) + lifted_by(3), 0.0f, 1.0f) : 0.0f;

    // Under the focused button: the lift's shadow where the highlight is (its ring is drawn last).
    if (!paint && !bar && home_focus_ != 2 && items[static_cast<std::size_t>(home_focus_)].w > 0.0f && home_hl_.rect().w > 0.0f)
    {
        list.push_opacity(arrive(band_of(home_focus_)));
        home_hl_.draw_fill(c, button_plate());
        list.pop_opacity();
    }

    if (paint)
    {
        // The buttons' own colour and the trophies' box, and over it the mark: with the focus on the card it waits under the picture (whose rim is
        // bright then) and comes out from there to the button, and from one button to the other.
        begin_band(text_band, 28.0f);
        for (int i = 0; i < 2; ++i)
            if (items[static_cast<std::size_t>(i)].w > 0.0f)
                button_rest(c, items[static_cast<std::size_t>(i)], i == 0);
        if (items[3].w > 0.0f)
            draw_home_trophies(c, items[3], true);
        if (!bar)
        {
            const bool on_card = home_focus_ == 2 && count > 0;
            const Rect r = items[static_cast<std::size_t>(on_card ? 0 : home_focus_)];
            Rect at = r;
            if (on_card)
                at.y = card_foot - r.h - 24.0f;
            if (arrive(text_band) < 1.0f)
                home_hl_.snap(at, 0.0f);
            else
                home_hl_.to(at, 0.0f, home_focus_);
            if (const Rect now = home_hl_.rect(); !on_card || std::fabs(now.y - at.y) > 1.0f)
            {
                // (Play has the highlight's colour at rest too: a light ring round it says where the focus is.)
                shaped::drawn(list, {now.x - 6.0f, now.y - 6.0f, now.w + 12.0f, now.h + 12.0f}, 24.0f, shaped::kCream, 5.0f, 3.0f);
                mark(c, now, motion_spec::paint_laid());
                motion_spec::drawn(now, 0.0f);
            }
        }
        end_band();
    }

    // ---- the row: the game on the card, the ones after it as squares; sliding as one ----
    begin_band(row_band, 28.0f);
    const float mix = tween::cubic_out(home_shown_mix_ * 1.6f); // (one picture through the other: not for long)
    if (count > 0)
    {
        const float scroll = home_row_scroll_.value;
        // How much of a game is the card: 1 on it, 0 a place or more away (eased both ways).
        const auto card_share = [](float d)
        {
            const float t = std::min(1.0f, std::fabs(d));
            return 1.0f - t * t * (3.0f - 2.0f * t);
        };
        // The last square that fits is whole, the next fades in as the row slides toward it.
        const float shown = home_fit_.value;
        const auto draw_game = [&](int index)
        {
            const std::string &file = entries[static_cast<std::size_t>(index)].file;
            const float d = home_row_new_.at(file, index, scroll), s = card_share(d);
            // The key art takes over from the cover early (by 40 % of the slide), so the growing
            // card is the game's art, not a stretched mix of both.
            const float k = tween::cubic_out(std::clamp((1.0f - std::fabs(d)) / 0.4f, 0.0f, 1.0f));
            Rect r = home_row_new_.slid(file, row_slot(layout, card_w, d));
            r.y -= kChosenLift * chosen * s;
            float alpha = home_row_new_.in(file) *
                (d < 0.0f ? std::clamp(1.0f + d, 0.0f, 1.0f) : std::clamp(shown + 1.0f - d, 0.0f, 1.0f));
            if (shorter && d > 1.0f) // coming in: seen once it is past the character
                alpha *= std::clamp(1.0f - (r.x + r.w - clear) / 40.0f, 0.0f, 1.0f);
            if (alpha <= 0.01f || r.x > 1920.0f)
                return;
            const HomeEntry &entry = entries[static_cast<std::size_t>(index)];
            if (paint)
            {
                // The one coming onto the card slides under its picture as a tile; that is painted there meanwhile.
                if (d <= 0.0f)
                    return;
                if (d < 1.0f)
                    r = {kLeft + card_w + layout.after - (1.0f - d) * (layout.tile + layout.gap), layout.card_top, layout.tile, layout.tile};
                list.push_opacity(alpha * std::min(1.0f, d));
                cover_plate(c, entry.cover, r);
                list.pop_opacity();
                return;
            }
            const float radius = shapes().row + (shapes().page - shapes().row) * s;
            const auto mixed = [s](float tile, float card) { return tile + (card - tile) * s; };
            list.push_opacity(alpha);
            // A soft drop shadow: a square's small and close, the card's deeper and further down.
            list.shadow({r.x + mixed(3.0f, 6.0f), r.y + mixed(3.0f, 18.0f), r.w - mixed(6.0f, 12.0f),
                         r.h - mixed(4.0f, 6.0f)},
                        radius, mixed(7.0f, 36.0f), kBlack.with_alpha(0.5f));
            // The square's cover under, the card's key art (or its blurred picture and cover) over it.
            if (k < 0.999f)
                cover_fill(c, entry.cover, r, radius, 1.0f - s);
            if (k > 0.001f)
            {
                list.push_opacity(k);
                Cover art;
                if (key_art(index, &art))
                {
                    if (art.texture != 0)
                        card_art(list, art.texture, art.aspect, r, radius,
                                 kWhite.with_alpha(std::clamp(art.age / 0.25f, 0.0f, 1.0f)), th().row);
                    else if (k >= 0.999f)
                        list.rounded_rect(r, radius, th().row.with_alpha(0.6f));
                }
                else
                    cover_fill(c, entry.cover, r, radius, 1.0f);
                list.pop_opacity();
            }
            list.pop_opacity();
        };
        // The squares first, then the one or two being the card (the nearest last: on top).
        const int first = std::max(0, static_cast<int>(std::floor(scroll)) - 1);
        const int slots = static_cast<int>((1920.0f - kLeft) / (layout.tile + layout.gap)) + 2;
        const int end = std::min(count, static_cast<int>(std::ceil(scroll)) + slots);
        for (int i = end - 1; i >= first; --i)
            if (std::fabs(static_cast<float>(i) - scroll) >= 1.0f)
                draw_game(i);
        int near[2] = {-1, -1};
        for (int i = first; i < end; ++i)
            if (std::fabs(static_cast<float>(i) - scroll) < 1.0f)
                (near[0] < 0 ? near[0] : near[1]) = i;
        if (near[1] >= 0 && std::fabs(static_cast<float>(near[1]) - scroll) > std::fabs(static_cast<float>(near[0]) - scroll))
            std::swap(near[0], near[1]);
        for (int i : near)
            if (i >= 0)
                draw_game(i);
        if (paint)
        {
            const auto picture_of = [&](int index, float strength)
            {
                if (index < 0 || index >= count || strength <= 0.004f)
                    return;
                const std::string &file = entries[static_cast<std::size_t>(index)].file;
                const Rect r = home_row_new_.slid(file, {kLeft, layout.card_top, card_w, layout.card_h}); // (one shape, on its way with the row)
                const float focus = std::clamp(lifted_by(2), 0.0f, 1.0f);
                Cover art;
                list.push_opacity(strength * home_row_new_.in(file));
                if (key_art(index, &art))
                    card_picture(c, r, art.texture, art.aspect > 0.0f ? art.aspect : kBanner, focus);
                else
                {
                    shaped::picture_rim(c, r, focus);
                    cover_fill(c, entries[static_cast<std::size_t>(index)].cover, r, shaped::corner(shaped::Size::picture, r.h), 0.0f);
                }
                list.pop_opacity();
            };
            // Its frame stays where it is, with the focus round it; what is in it changes over as the row slides.
            const bool changing = home_shown_before_ >= 0 && home_shown_before_ != home_shown_ && home_shown_mix_ < 1.0f;
            if (changing)
                picture_of(home_shown_before_, 1.0f);
            picture_of(home_shown_, changing ? mix : 1.0f);
        }
        else if (chosen > 0.01f)
            list.rounded_rect({kLeft + card_w * 0.5f - 48.0f, card_foot + 14.0f, 96.0f, 6.0f}, 3.0f,
                              th().accent.with_alpha(chosen));
    }
    else
    {
        // Nothing to play yet: an empty card that says where games come from.
        const Rect card{kLeft, layout.card_top, card_w, layout.card_h};
        glass(c, card, tok::kRadiusPanel, th().panel.with_alpha(0.7f), th().panel_edge.with_alpha(0.5f), 1.0f);
        text_block(c, ready ? tr("Your games are in the library.") : tr("No storage access"), card.x + 48.0f,
                   baseline(card.y + card.h * 0.5f - 60.0f, 56.0f, th().size_display), th().size_display, 60.0f,
                   th().title, card.w - 96.0f, 3);
    }
    end_band();

    // ---- the lines: the name, how much it was played, a problem if there is one; then the buttons and the trophies ----
    const float small_size_now = styled != nullptr ? 28.0f : th().size_small;
    c.foot_right = styled != nullptr && home_someone_here() ? 1330.0f : 1800.0f;
    begin_band(text_band, 28.0f);
    {
        // (Beside a character who has the page the lines end before it.)
        const OnGround straight(look_art_ > 0.5f ? Lies::panel : Lies::ground);
        const float width = (styled != nullptr && home_someone_here() ? clear : kRight) - kLeft;
        // The lines change with the game on the card: the new ones fade in.
        list.push_opacity(count > 0 && home_shown_before_ >= 0 && home_shown_before_ != home_shown_ ? motion_spec::swap_in(home_shown_mix_ * motion_spec::kMoveSeconds) : 1.0f);
        if (count > 0)
        {
            const HomeEntry &entry = entries[static_cast<std::size_t>(home_shown_)];
            // (With nothing under them the words come down to the buttons.)
            const float y = layout.first_line + (second.empty() ? 46.0f : 0.0f);
            draw_home_name(c, entry.title, kLeft, y - 62.0f, width);
            text_shrink(c, played_line(entry.title_id), kLeft, y, small_size_now, th().body, width);
            if (!second.empty())
                notice(c, second, kLeft, y + small_pitch(), small_size_now, second_warning ? th().warning : th().muted, width, second_warning);
        }
        else if (!home_.status.empty())
            // A setup problem: said under the empty card, before the button.
            notice_block(c, home_.status, kLeft, baseline(card_foot + 32.0f, 32.0f, small_size_now), small_size_now, 32.0f,
                         home_.launch_failed ? th().warning : th().text, width, 3, home_.launch_failed);
        list.pop_opacity();
    }
    // The two buttons: the first (Play) the screen's main action, accent-filled.
    const char *first = count > 0 ? tr("Play") : ready ? tr("Open library") : tr("Open settings");
    const auto button = [&](int index, const char *label, bool primary)
    {
        const Rect r = items[static_cast<std::size_t>(index)];
        if (r.w <= 0.0f)
            return;
        if (paint)
        {
            const OnMark ink(bar ? 0.0f : motion_spec::paint_ink({r.x - 4.0f, r.y, r.w - 8.0f, r.h}));
            text_shrink(c, label, r.x + r.w * 0.5f, baseline(r.y, r.h - 6.0f, 29.0f), 29.0f,
                        shaped::words_on(index == 1 && !on_mark() ? shaped::kCream : styled->mark_edge), r.w - 32.0f, Align::center);
            return;
        }
        begin_lift(r, lifted_by(index), button_grow);
        const Plate style = primary ? primary_plate() : button_plate();
        plate_rest(c, style, r);
        text_shrink(c, label, r.x + r.w * 0.5f, baseline(r.y, r.h, th().size_text), th().size_text,
                    primary ? on_main_button(th().text) : th().text, r.w - 32.0f, Align::center);
        list.pop_transform();
    };
    button(0, first, true);
    button(1, tr("Game settings"), false);
    if (items[3].w > 0.0f)
        draw_home_trophies(c, items[3], false);
    end_band();

    // ---- the one highlight: a crisp ring round the focused item, nothing round any other ----
    if (!paint && !bar && items[static_cast<std::size_t>(home_focus_)].w > 0.0f)
    {
        const int at = home_focus_;
        const int band = band_of(at);
        const bool is_card = at == 2;
        // On the card: round the focused game itself, growing with it as the row slides.
        const float d = static_cast<float>(home_pick_) - home_row_scroll_.value;
        const Rect r = is_card && count > 0 ? row_slot(layout, card_w, d) : items[static_cast<std::size_t>(at)];
        const float t = std::min(1.0f, std::fabs(d));
        const float share = 1.0f - t * t * (3.0f - 2.0f * t);
        const float scale = is_card ? 1.0f : lift_scale(lifted_by(at), button_grow);
        const float rise = (1.0f - arrive(band)) * 28.0f * motion() - (is_card ? 0.0f : kRise * lifted_by(at) * motion());
        const Rect lifted{r.x + r.w * 0.5f * (1.0f - scale), r.y + r.h * 0.5f * (1.0f - scale) + rise, r.w * scale,
                          r.h * scale};
        const float radius = is_card ? shapes().row + (shapes().page - shapes().row) * share :
                                       button_plate().radius * scale;
        if (arrive(band) < 1.0f)
            home_hl_.snap(lifted, radius); // while the screen arrives it moves with it
        else
            home_hl_.to(lifted, radius, at);
        list.push_opacity(arrive(band));
        home_hl_.draw_ring(c, is_card ? tile_plate() : button_plate(), 1.0f, is_card && count > 0);
        list.pop_opacity();
    }

    // ---- the hints ----
    begin_band(3, 0.0f);
    const Game *focused_game = home_focused_game();
    const bool has_list = focused_game != nullptr && !focused_game->remote && has_achievements(focused_game->title_id);
    const Game *tile_game = home_tiles_.available ? home_focused_game() : nullptr;
    if (tile_game != nullptr && tile_game->remote)
        tile_game = nullptr;
    std::vector<Hint> hints;
    const bool on_game = count > 0;
    hints.push_back({Pad::cross, home_focus_ == 3 ? TR("Achievements") : home_focus_ == 1 && count > 0 ? TR("Open") : on_game ? TR("Play") : TR("Open library")});
    if (on_game)
        hints.push_back({Pad::triangle, TR("Game settings")});
    if (has_list && home_focus_ != 3)
        hints.push_back({Pad::square, TR("Achievements"), Pad::none, true});
    if (tile_game != nullptr)
        hints.push_back({Pad::r2, services_.home_tile(tile_game->file) ? TR("Remove from PS5 home screen") :
                                                                         TR("Add to PS5 home screen")});
    if (page_bar_focus_)
        hints = page_bar_hints();
    // (Only what is wrong: that all is well needs no words.)
    const bool lacks = home_.setup_ready && !home_.keys_ready && home_.status.empty();
    std::string status = lacks ? tr("Keys or firmware missing") : "";
    if (services_.room_status().phase == Eden::Multiplayer::Phase::Connected)
        status += std::string{status.empty() ? "" : "  /  "} + tr("Multiplayer") + ": " + tr("Connected");
    // What an R2 press on a game did (its tile on the PS5 home screen) shows there a while.
    const bool said = !message_.empty() && message_age_ < 6.0f;
    c.flat = false;
    draw_hint_bar(c, hints, said ? message_ : status, said ? message_warning_ : lacks);
    end_band();
}

} // namespace pe::ui
