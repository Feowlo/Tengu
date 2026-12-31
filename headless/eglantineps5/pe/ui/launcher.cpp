// EglantinePS5 - The launcher: home, library, settings and their dialogs.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/layout.hpp"
#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/shaped.hpp"
#include "pe/ui/look_style.hpp"

#include <algorithm>
#include <optional>
#include <utility>

namespace pe::ui
{

using audio::Cue;

namespace
{
// How long the notification of a newer release stays.
constexpr float kUpdateNoticeSeconds = 10.0f;
// The update dialog's full height (update.cpp).
constexpr float kUpdatePanelHeight = 688.0f;
} // namespace

namespace
{

constexpr Rect kScreen{0.0f, 0.0f, 1920.0f, 1080.0f};

// The page bar, where the home screen's header was: who is playing (profiles.cpp), then the TabBar with the pages'
// names; at its right end the controllers, the clock and the app's mark.
constexpr const char *kPageNames[] = {TR("Home"),         TR("Library"), TR("Achievements"),
                                     TR("Settings"),     TR("Credits"), TR("About")};
// The approved Home concept's bar: centred 72 px down, the mark 44 px.
constexpr float kBarTop = 40.0f; // (Launcher::kBarRow)
constexpr float kBarMark = 44.0f;
constexpr float kBarLeft = 120.0f;
constexpr float kBarRight = 1800.0f;
constexpr float kPadsLeft = 1458.0f, kPadsMiddle = 1552.0f; // the controllers (home.cpp, pad_rect)

} // namespace

Launcher::Launcher(Services &services, Textures &textures, const Fonts &fonts, bool first_start)
    : services_(services), textures_(textures), fonts_(fonts), first_start_(first_start)
{
    version_ = services_.version();
    clock_ = services_.clock();
    prefs_ = services_.preferences();
    sources_ = services_.sources();
    nfs_shares_ = services_.nfs_shares();
    home_tiles_ = services_.home_tiles();
    sources_generation_ = sources_.generation; // the list read below has the sources' games
    downloads_ = services_.downloads();
    read_profiles(); // (whose theme it is)
    apply_look();
    say_profile_arrival();
    read_home();
    const bool continue_ready = home_.setup_ready && home_.last_exists;
    (void)continue_ready;
    // The focus starts on the card (Cross plays its game); without a game, on the main button
    // (the Library, else Settings to finish the setup).
    home_focus_ = home_entries().empty() ? 0 : 2;
    home_springs_.resize(kHomeItems);
    home_springs_[static_cast<std::size_t>(home_focus_)].snap(1.0f);
    TabBar::release_all();
    detail_.snap(1.0f);
    cue(home_.launch_failed ? Cue::notify : first_start ? Cue::welcome : Cue::resume);
    static_assert(kPages <= TabBar::kMax);
    // Options the player has not been shown: the setup guide opens once the launcher has arrived
    // (setup.cpp). The game list is read meanwhile, as always.
    data_folders_ = services_.data_folders();
    setup_waiting_ = !setup_steps(true).empty();
    start_scan();
}

Launcher::~Launcher()
{
    room_directory_stop_ = true;
    if (room_directory_request_.valid()) room_directory_request_.wait();
    room_edit_stop_ = true;
    if (room_edit_.valid()) room_edit_.wait();
    search_edit_stop_ = true;
    if (search_edit_.valid()) search_edit_.wait();
    packs_.typed_stop = true;
    if (packs_.typed.valid()) packs_.typed.wait();
    report_.typed_stop = true;
    if (report_.typed.valid()) report_.typed.wait();
    seed_edit_stop_ = true;
    if (seed_edit_.valid()) seed_edit_.wait();
    name_edit_stop_ = true;
    if (name_edit_.valid()) name_edit_.wait();
    user_page_.close();
    art_key_stop_ = true;
    if (art_key_edit_.valid()) art_key_edit_.wait();
    nfs_edit_stop_ = true;
    if (nfs_edit_.valid()) nfs_edit_.wait();
    prepare_stop_ = true;
    if (prepare_.valid()) prepare_.wait();
    // The game list may still be reading; it uses the services this launcher was given.
    if (scan_.valid())
        scan_.wait();
}

std::vector<audio::CueEvent> Launcher::take_cues()
{
    std::vector<audio::CueEvent> result;
    result.swap(cues_);
    return result;
}

void Launcher::cue(Cue value, int way)
{
    const bool moves = value == Cue::focus || value == Cue::page || value == Cue::boundary || value == Cue::slider;
    if (way == 0 && pressing_ && moves)
    {
        // Left and right are felt on their side; up and down only choose a page's direction.
        const Key key = pressed_key_;
        const bool pages = value == Cue::page || value == Cue::slider;
        if (key == Key::left || key == Key::l1 || key == Key::l2 || (pages && key == Key::up))
            way = -1;
        else if (key == Key::right || key == Key::r1 || key == Key::r2 || (pages && key == Key::down))
            way = 1;
    }
    cues_.emplace_back(value, way, pressing_);
}

void Launcher::say(const std::string &text, bool warning)
{
    message_ = text;
    message_warning_ = warning;
    message_age_ = 0.0f;
}

void Launcher::open(Screen screen, bool forward, bool page_bar)
{
    leaving_ = screen_;
    screen_ = screen;
    forward_ = forward;
    transition_.start(th().screen_seconds);
    message_.clear();
    home_summary_file_.clear(); // what Home's game is set to is read again when it shows
    // L1 and R1 sound the same: a move along the page bar, not into or out of a screen.
    cue(page_bar ? Cue::page : forward ? Cue::open : Cue::back, page_bar ? (forward ? 1 : -1) : 0);
}

void Launcher::go_to(Screen screen, bool forward, bool page_bar)
{
    open(screen, forward, page_bar);
    switch (screen)
    {
    case Screen::library:
        enter_library();
        break;
    case Screen::settings:
        prefs_ = services_.preferences();
        break;
    case Screen::files:
        enter_files();
        break;
    case Screen::language:
        enter_language();
        break;
    case Screen::achievements:
        enter_achievements();
        break;
    case Screen::credits:
        credits_side_ = 0;
        credits_scroll_[0] = credits_scroll_[1] = credits_shown_[0] = credits_shown_[1] = 0.0f;
        break;
    default:
        break;
    }
}

void Launcher::open_on_library()
{
    // A game did not start: the guide waits for the next normal start.
    setup_waiting_ = false;
    go_to(Screen::library, true);
    // There already, without the slide or its sound.
    transition_.running = false;
    if (!cues_.empty() && cues_.back() == Cue::open)
        cues_.pop_back();
    page_bar_.reset();
    // Why the game did not start, which Home would show, in the Library's line for messages.
    if (home_.launch_failed && !home_.status.empty())
        say(home_.status, true);
    // The game that did not start stays chosen (the last one played: its load had succeeded).
    const std::string &last = home_.last_file;
    for (std::size_t i = 0; !last.empty() && i < games_.size(); ++i)
    {
        const std::string &file = games_[i].file;
        if (file == last || (file.size() > last.size() && file.compare(file.size() - last.size(), last.size(), last) == 0 &&
                             file[file.size() - last.size() - 1] == '/'))
        {
            library_.reset(static_cast<int>(games_.size()), static_cast<int>(i));
            refresh_selected_game();
            break;
        }
    }
}

int Launcher::page_of(Screen screen)
{
    switch (screen)
    {
    case Screen::home:
        return 0;
    case Screen::library:
        return 1;
    case Screen::achievements:
        return 2;
    case Screen::credits:
        return 4;
    case Screen::about:
        return 5;
    default:
        return 3; // Settings and the pages under it
    }
}

Launcher::Screen Launcher::page_screen(int page)
{
    static constexpr Screen kScreens[kPages] = {Screen::home,         Screen::library, Screen::achievements,
                                               Screen::settings,     Screen::credits, Screen::about};
    return kScreens[std::clamp(page, 0, kPages - 1)];
}

void Launcher::switch_page(int delta)
{
    const int from = page_of(screen_);
    const int to = from + delta;
    // Before the first page is who is playing. (Not with a button held down on the way there.)
    if (to < 0 && !bumper_again_)
        return open_profiles(false);
    // The bar does not wrap: the slide always goes the way the bar reads.
    if (to < 0 || to >= kPages)
        return;
    go_to(page_screen(to), to > from, true);
    bar_page_ = to;
}

void Launcher::to_page_bar(Key key)
{
    page_bar_focus_ = true;
    bar_page_ = page_of(screen_);
    cue(key == Key::circle ? Cue::back : Cue::focus);
}

void Launcher::press_page_bar(Key key)
{
    if (const int delta = page_bar_.direction(key); delta != 0)
    {
        switch_page(delta);
        bar_page_ = page_of(screen_);
        return;
    }
    switch (key)
    {
    case Key::left:
    case Key::right:
    {
        // (-1: who is playing, at the bar's left end)
        const int next = bar_page_ + (key == Key::right ? 1 : -1);
        if (next < -1 || next >= kPages)
            return; // the bar does not wrap
        bar_page_ = next;
        cue(Cue::focus);
        return;
    }
    case Key::cross:
    case Key::down:
    case Key::circle:
        // Cross or Down open the page the pill is on (the focus goes into it); Circle and Down on
        // the page shown give the focus back to it.
        if (key == Key::cross && bar_page_ < 0)
            return open_profiles(false);
        page_bar_focus_ = false;
        if (key != Key::circle && bar_page_ >= 0 && bar_page_ != page_of(screen_))
        {
            const int from = page_of(screen_);
            go_to(page_screen(bar_page_), bar_page_ > from, true);
            return;
        }
        cue(key == Key::circle ? Cue::back : Cue::focus);
        return;
    default:
        return;
    }
}

std::vector<Hint> Launcher::page_bar_hints() const
{
    if (bar_page_ < 0)
        return {{Pad::cross, TR("Switch user")}, {Pad::circle, TR("Back")}, {Pad::leftright, TR("Pages")}};
    return {{Pad::cross, TR("Open")}, {Pad::circle, TR("Back")}, {Pad::leftright, TR("Pages")}};
}



float Launcher::wide_share() const
{
    const float here = screen_ == Screen::achievements ? 1.0f : 0.0f;
    if (!transition_.running || (screen_ == Screen::achievements) == (leaving_ == Screen::achievements))
        return here;
    const float e = tween::cubic_out(transition_.progress());
    return here > 0.0f ? e : 1.0f - e;
}

void Launcher::draw_page_bar(Canvas &c)
{
    gfx::DrawList &list = c.list;
    // On the pages of the bar only, fading with the slide to and from a page under Settings.
    float shown = top_level(screen_) ? 1.0f : 0.0f;
    if (transition_.running && top_level(leaving_) != top_level(screen_))
    {
        const float e = tween::cubic_out(transition_.progress());
        shown = top_level(screen_) ? e : 1.0f - e;
    }
    // A game's settings and a version's cover it with their own header.
    if (modal_shown_ == Modal::game || modal_shown_ == Modal::version_edit ||
        modal_shown_ == Modal::achievements || modal_shown_ == Modal::mods || modal_shown_ == Modal::packs)
        shown *= 1.0f - tween::clamp01(modal_open_.value);
    // It arrives with the launcher, as the home screen's header did.
    shown *= tween::cubic_out((intro_ - 0.12f) / 0.55f);
    if (shown <= 0.01f)
        return;
    list.push_opacity(shown);
    const float cy = kBarTop + TabBar::kHeight * 0.5f;
    const bool styled = look_style() != nullptr;
    if (painted() && surfaces() == Surfaces::ink)
    {
        // The splash behind a page's list, under the bar too.
        const float on = screen_ == Screen::library        ? games_.empty() ? 0.0f : page_bar_.lit(1) :
                         screen_ == Screen::achievements ? page_bar_.lit(2) :
                         screen_ == Screen::settings     ? page_bar_.lit(3) * (1.0f - settings_page_.slide()) :
                         screen_ == Screen::credits      ? page_bar_.lit(4) :
                         screen_ == Screen::about        ? page_bar_.lit(5) : 0.0f;
        page::corner_splash(c, on);
        page::top_bar(c);
    }
    else if (painted())
        page::top_bar(c);
    else if (crafted())
        strip(c, {layout::kMargin - 8.0f, kBarTop, 1920.0f - 2.0f * layout::kMargin + 16.0f, TabBar::kHeight});
    // (On paint the names start the bar, and all of it ends before the brush runs dry.)
    const float shift = painted() ? 20.0f : 0.0f;
    const bool mark = textures_.brand() != 0 && !painted();
    const float inward = styled ? 36.0f : painted() ? 100.0f : mark ? kBarMark + 22.0f : 0.0f;
    if (mark)
        list.rounded_image(textures_.brand(), {kBarRight - kBarMark, cy - kBarMark * 0.5f, kBarMark, kBarMark},
                           {0.0f, 0.0f, 1.0f, 1.0f}, 10.0f, Color{1.0f, 1.0f, 1.0f, 1.0f});
    // Over a bright picture the words up here are dark.
    std::optional<OnGround> dark_words;
    if (styled && shaped::bright_top() && screen_ == Screen::home)
        dark_words.emplace(Inks{shaped::kInk, gfx::mix(shaped::kInk, Color{1.0f, 1.0f, 1.0f, 1.0f}, 0.22f)});
    const float names_left = kBarLeft - shift + draw_user_corner(c, kBarLeft - shift, cy) + (painted() ? 24.0f : 36.0f);
    std::array<std::string_view, kPages> names;
    for (int page = 0; page < kPages; ++page)
        names[static_cast<std::size_t>(page)] = tr(kPageNames[page]);
    // Over Home's art the other pages' names are brighter: the picture may be a white sky (3:1 there, at this size).
    page_bar_.within(kPadsLeft - inward - 30.0f + (styled ? 40.0f : 0.0f) - names_left);
    page_bar_.draw(c, names, names_left, cy,
                   {.shown = page_of(screen_),
                    .marked = page_bar_focus_ && top_level(screen_) ? bar_page_ : -1,
                    .lift = page_bar_.lit(0)});
    // The controllers (midway between R1 and the clock), the clock.
    const float aside = styled ? (page_bar_.end() + kBarRight - text_width(c, clock_, th().size_clock)) * 0.5f - kPadsMiddle : -inward;
    list.push_transform(1.0f, 0.0f, 0.0f, aside, 0.0f);
    draw_controllers(c);
    list.pop_transform();
    text(c, clock_, styled ? kBarRight : kBarRight - inward, baseline(kBarTop, TabBar::kHeight, th().size_clock), th().size_clock, th().clock, Align::right);
    list.pop_opacity();
}

void Launcher::open_modal(Modal modal)
{
    modal_ = modal_shown_ = modal;
    message_.clear();
    cue(Cue::modal_open);
}

void Launcher::close_modal()
{
    modal_ = Modal::none;
    message_.clear();
    cue(Cue::modal_close);
}

void Launcher::apply_look()
{
    look() = {prefs_.large_text, prefs_.high_contrast, prefs_.reduce_motion};
    // An id this build has not (a settings file from another version) moves in the default style.
    motion_spec::set_style(prefs_.focus_motion);
    motion_spec::focus_glint() = static_cast<motion_spec::FocusGlint>(
        std::clamp(prefs_.focus_glint, 0, static_cast<int>(motion_spec::FocusGlint::count) - 1));
    // (Kept by its name, so that what is drawn without the menu has it too: the pop-up, who is playing.)
    if (const std::string own = look_for(prefs_.surfaces, playing_character_); own != prefs_.surfaces)
    {
        prefs_.surfaces = own;
        (void)services_.set_preferences(prefs_);
    }
    offer_looks_of(playing_character_);
    use_surfaces(prefs_.surfaces, prefs_.darker_colors);
    // A theme this build has not (a settings file from another version) shows the default.
    if (!use_theme(prefs_.theme))
        use_theme(themes().front().id);
    use_accent(prefs_.accent);
}

bool Launcher::save_preferences(bool quiet)
{
    const bool saved = services_.set_preferences(prefs_);
    if (!saved)
        say(tr("Could not save settings. Please try again."), true);
    else if (quiet)
        message_.clear();
    else
        say(tr("Saved. Applies when a game starts."));
    return saved;
}

void Launcher::launch(const std::string &file, const std::string &title, const std::string &cover)
{
    if (job_blocks())
        return;
    // A game whose file was taken away since the menu showed it is not started: it leaves the
    // menu instead.
    if (!services_.game_exists(file))
    {
        read_home();
        drop_missing_games();
        say(tr("ROM missing from the game files folder"), true);
        cue(Cue::error);
        return;
    }
    // An encrypted game while the keys or firmware are missing: unencrypted ones still start.
    if (const std::string blocked = services_.launch_blocked(file); !blocked.empty())
    {
        say(blocked, true);
        cue(Cue::error);
        return;
    }
    // A game with several versions asks which one first (versions.cpp).
    if (!std::exchange(version_chosen_, false) && pick_version(file, title, cover))
        return;
    // Its save data first, when the profile keeps it on a server.
    if (services_.save_sync_wanted(file))
    {
        sync_file_ = file;
        sync_title_ = title;
        sync_cover_ = cover;
        sync_launch_ = true;
        sync_started_ = false;
        sync_time_ = 0.0f;
        save_sync_wait_ = 1.0f; // looked at in this frame's update
        modal_ = modal_shown_ = Modal::save_sync;
        message_.clear();
        cue(Cue::modal_open);
        return;
    }
    start_game(file, title, cover);
}

void Launcher::start_game(const std::string &file, const std::string &title, const std::string &cover)
{
    if (job_blocks())
        return;
    if (!services_.can_launch_game()) {
        say(tr("Wait until you have joined the room, or leave it, before you start a game."), true);
        cue(Cue::error);
        return;
    }
    if (services_.game_needs_prepare(file)) {
        begin_prepare(file, title, cover);
        return;
    }
    launch_game(file, title, cover);
}

void Launcher::launch_game(const std::string &file, const std::string &title, const std::string &cover)
{
    if (job_blocks()) // (every way to a game comes by here)
        return;
    services_.will_play(file);
    selected_game_ = services_.game_path(file);
    launched_from_library_ = screen_ == Screen::library;
    launch_title_ = title;
    launch_cover_ = cover;
    launch_.start(th().launch_seconds);
    press_ = 1.0f;
    cue(Cue::launch);
}

void Launcher::release(Key key)
{
    TabBar::hold(key, false);
}

// A move that went nowhere (Up/Down/Left/Right that changed nothing, so asked for no sound) is the
// end of a list: a small bump says so, once while the key is held. Sound sets without a recording
// for it stay silent (sounds.hpp).
void Launcher::press(Key key)
{
    const std::size_t heard = cues_.size();
    const bool busy = !selected_game_.empty() || modal_ == Modal::preparing;
    pressing_ = true;
    pressed_key_ = key;
    const bool beside_figure = screen_ == Screen::home && modal_ == Modal::none;
    route_press(key);
    const bool direction = key == Key::up || key == Key::down || key == Key::left || key == Key::right;
    if (direction && !busy && cues_.size() == heard)
    {
        if (boundary_at_ < 0.0f || time_ - boundary_at_ > 0.3f)
            cue(Cue::boundary);
        boundary_at_ = time_;
    }
    // Home's character answers: a little to a move to another item, more to something opened.
    if (beside_figure)
        for (std::size_t i = heard; i < cues_.size(); ++i)
        {
            const Cue what = cues_[i];
            if (what == Cue::focus)
                textures_.figure_react(false);
            else if (what == Cue::open || what == Cue::modal_open || what == Cue::launch)
                textures_.figure_react(true);
        }
    pressing_ = false;
}

void Launcher::route_press(Key key)
{
    bumper_again_ = TabBar::hold(key, true);
    if (!selected_game_.empty())
        return; // a game is starting
    if (modal_ == Modal::job)
        return press_job(key);
    if (modal_ == Modal::preparing)
    {
        // The reading of a big folder is one call that cannot be cut: the screen closes now, the reading ends by itself
        // (what it has listed is kept) and the game is not started.
        if (key == Key::circle)
        {
            prepare_stop_ = true;
            close_modal();
        }
        return;
    }
    if (modal_ == Modal::game)
        return press_game(key);
    if (modal_ == Modal::achievements)
        return press_achievement_page(key);
    if (modal_ == Modal::mods)
        return press_mods(key);
    if (modal_ == Modal::packs)
        return press_packs(key);
    if (modal_ == Modal::mapping)
        return press_mapping(key);
    if (modal_ == Modal::profiles)
        return press_profiles(key);
    if (modal_ == Modal::update)
        return press_update(key);
    if (modal_ == Modal::download)
        return press_download(key);
    if (modal_ == Modal::source)
        return press_choice(key);
    if (modal_ == Modal::sources)
        return press_sources(key);
    if (modal_ == Modal::save_sync)
        return press_save_sync(key);
    if (modal_ == Modal::multiplayer)
        return press_multiplayer(key);
    if (modal_ == Modal::sync_setup)
        return press_sync_setup(key);
    if (modal_ == Modal::pairing)
        return press_pairing(key);
    if (modal_ == Modal::art)
        return press_art(key);
    if (modal_ == Modal::art_key)
        return press_art_key(key);
    if (modal_ == Modal::version_pick)
        return press_version_pick(key);
    if (modal_ == Modal::start_memory)
        return press_start_memory(key);
    if (modal_ == Modal::restart)
        return press_restart(key);
    if (modal_ == Modal::space)
        return press_space(key);
    if (modal_ == Modal::art_question)
        return press_art_question(key);
    if (modal_ == Modal::check)
        return press_check(key);
    if (modal_ == Modal::report)
        return press_report(key);
    if (modal_ == Modal::crash_question)
        return press_crash_question(key);
    if (modal_ == Modal::version_edit)
        return press_version_edit(key);
    if (modal_ == Modal::setup)
        return press_setup(key);
    if (modal_ != Modal::none)
        return;
    // The touchpad: who is playing, on every page of the bar (nothing else there uses it).
    if (key == Key::touchpad)
    {
        if (top_level(screen_) && !nfs_edit_.valid() && !(screen_ == Screen::settings && settings_page_.wants_bumpers(settings_cache_)))
            open_profiles(false);
        return;
    }
    // The page bar has the focus: Left and Right go along it, Cross or Down open the page it is on.
    if (page_bar_focus_)
    {
        if (!top_level(screen_))
            page_bar_focus_ = false;
        else
            return press_page_bar(key);
    }
    // The page bar's buttons move along it wherever it shows, but not while the keyboard is open for
    // Settings > NFS shares (Circle closes it first), nor under a settings dialog.
    if (const int delta = page_bar_.direction(key); delta != 0 && top_level(screen_) && !nfs_edit_.valid() &&
        !(screen_ == Screen::settings && settings_page_.wants_bumpers(settings_cache_)))
        return switch_page(delta);
    switch (screen_)
    {
    case Screen::home:
        return press_home(key);
    case Screen::library:
        return press_library(key);
    case Screen::settings:
        return press_settings(key);
    case Screen::files:
        return press_files(key);
    case Screen::language:
        return press_language(key);
    case Screen::credits:
        return press_credits(key);
    case Screen::about:
        return press_about(key);
    case Screen::achievements:
        return press_achievements(key);
    }
}

void Launcher::update(float dt)
{
    time_ += dt;
    intro_ += dt;
    motion_spec::tick(dt); // the focus style's arrival effects (motion.hpp)
    message_age_ += dt;
    backdrop_.update(dt);
    textures_.pump(dt);
    finish_scan(false);
    take_squares(dt);
    poll_sources(dt);
    poll_save_sync(dt);
    poll_pairing(dt);
    poll_upload(dt);
    poll_game_art(dt);
    poll_browse();
    poll_space();
    poll_job();
    poll_check();
    refresh_sync_setup(dt);
    refresh_home_tiles(dt);
    update_multiplayer();
    update_game_options();
    poll_achievements();
    ach_rows_.update(dt);
    ach_view_.update(dt);
    ach_reveal_.update(dt);
    update_packs(dt);
    update_report();
    settings_page_.update(dt);
    tall_.update(dt);
    game_page_.update(dt);
    page_age_ += dt;
    update_version_name();
    update_users(dt);
    update_art_key();
    update_nfs();
    update_prepare(dt);
    update_controllers(dt);
    setup_update(dt);
    transition_.update(dt);
    press_ = std::max(0.0f, press_ - dt / 0.18f);

    tween::kick(modal_open_, modal_ != Modal::none ? 1.0f : 0.0f, 24.0f);
    modal_open_.update(dt, 24.0f);
    if (modal_ == Modal::none && modal_open_.value < 0.01f)
        modal_shown_ = Modal::none;
    textures_.set_app_background(prefs_.app_background);
    if (const std::string who = character(); who != trophies_of_ || !trophies_known_)
    {
        trophies_of_ = who;
        trophies_known_ = true;
        trophies_file_ = services_.character_picture(who, "trophies");
    }
    trophy_icons() = {textures_.trophies(trophies_file_), textures_.output_scale()};
    // (What lies behind changes with the page, not after it.)
    tween::kick(dim_, screen_ == Screen::home ? 0.0f : 0.10f, 20.0f);
    dim_.update(dt, 20.0f);
    tween::kick(scene_, screen_ == Screen::home ? 0.0f : 1.0f, 20.0f);
    scene_.update(dt, 20.0f);
    page_bar_.update(dt, page_of(screen_));
    if (modal_shown_ == Modal::mods)
    {
        const std::vector<int> tabs = mods_tabs();
        mods_bar_.update(dt, static_cast<int>(std::find(tabs.begin(), tabs.end(), mods_tab_) - tabs.begin()));
    }
    else
        mods_bar_.reset();

    // One spring for each of Home's items: its two buttons and its card.
    home_springs_.resize(kHomeItems);
    for (std::size_t i = 0; i < home_springs_.size(); ++i)
    {
        const float wanted = static_cast<int>(i) == home_focus_ && !page_bar_focus_ ? 1.0f : 0.0f;
        if (motion_spec::style().item_zeta >= 0.999f)
            tween::kick(home_springs_[i], wanted, motion_spec::style().item_omega);
        home_springs_[i].target = wanted;
        home_springs_[i].update(dt, motion_spec::style().item_omega, motion_spec::style().item_zeta);
    }
    home_glide_.update(dt);
    home_hl_.update(dt);
    home_shown_mix_ = std::min(1.0f, home_shown_mix_ + dt / tok::kHomeRowSlide); // (with the row)
    home_row_new_.step(home_entries(), dt, motion() <= 0.0f, intro_ < 0.15f || held_back_);
    // The picture behind is not part of the move: it follows once the row rests.
    if (home_art_now_ == home_shown_)
        home_art_wait_ = 0.0f;
    else if (home_shown_mix_ <= dt / tok::kHomeRowSlide + 0.001f)
        home_art_wait_ = 0.0f; // another step of the row
    else if ((home_art_wait_ += dt) >= tok::kHomeArtWait)
    {
        home_art_before_ = home_art_now_;
        home_art_now_ = home_shown_;
        home_art_mix_ = 0.0f;
    }
    home_art_mix_ = std::min(1.0f, home_art_mix_ + dt / tok::kHomeArtFade);
    // The buttons' place glides on the style's item spring; the row slides on its own ease
    // (tok::kHomeRowSlide), and the card's shape with it (a key art that arrives late is smoothed). At once with reduce motion.
    if (motion() <= 0.0f)
    {
        home_buttons_top_.snap(home_buttons_top_.target);
        home_row_scroll_.snap(home_row_scroll_.target);
        home_width_late_.snap(0.0f);
        home_fit_late_.snap(0.0f);
    }
    else
    {
        home_buttons_top_.update(dt, motion_spec::style().item_omega, motion_spec::style().item_zeta);
        home_row_scroll_.update(dt, tok::kHomeRowSlide);
        home_width_late_.update(dt, 20.0f, 1.0f);
        home_fit_late_.update(dt, 20.0f, 1.0f);
    }
    room_glide_.update(dt);
    library_.update(dt);
    files_.update(dt);
    language_.update(dt);
    mod_rows_.update(dt);
    page_rows_.update(dt);
    mods_pane_.update(dt);
    page_hl_.update(dt);
    grid_scroll_.update(dt, motion_spec::kMoveSeconds);
    filter_scroll_.update(dt, motion_spec::kMoveSeconds);
    order_dialog_.update(dt);
    versions_dialog_.update(dt);
    version_menu_.update(dt);
    version_page_.update(dt);
    mapping_rows_.update(dt);
    source_rows_.update(dt);
    choice_rows_.update(dt);
    sync_rows_.update(dt);
    short_rows_.update(dt);
    sync_setup_rows_.update(dt);
    detail_.target = 1.0f;
    detail_.velocity = 24.0f * (1.0f - detail_.value); // (an ease-out from where it is)
    detail_.update(dt, 24.0f);
    update_painted_pages(dt);

    // Games removed from the game files folder while the menu is open leave it within a moment.
    presence_wait_ += dt;
    if (presence_wait_ >= 2.0f && selected_game_.empty())
    {
        presence_wait_ = 0.0f;
        check_games_present();
    }

    // A newer release: the update dialog, or a notification when the app cannot install it.
    update_offer(dt);
    update_install(dt);
    if (update_notice_left_ > 0.0f)
        update_notice_left_ = std::max(0.0f, update_notice_left_ - dt);
    // It slides away over its last moments.
    update_notice_in_.target = update_notice_left_ > 0.4f ? 1.0f : 0.0f;
    update_notice_in_.update(dt, 14.0f);

    clock_wait_ += dt;
    if (clock_wait_ >= 1.0f)
    {
        clock_wait_ = 0.0f;
        clock_ = services_.clock();
    }

    if (!selected_game_.empty())
    {
        launch_.update(dt);
        if (!launch_.running)
            done_ = true;
    }
}

void Launcher::update_offer(float dt)
{
    (void)dt;
    if (held_back_)
        return;
    // Another update channel: what the old one offered is forgotten.
    if (prefs_.update_channel != update_channel_seen_)
    {
        update_channel_seen_ = prefs_.update_channel;
        update_waiting_ = false;
        update_notice_left_ = 0.0f;
        if (modal_ != Modal::update)
            update_ = {};
    }
    if (!update_waiting_ && selected_game_.empty() && modal_ != Modal::update && modal_shown_ != Modal::update)
    {
        UpdateOffer offer;
        if (services_.take_update(&offer) && !offer.version.empty())
        {
            // "v1.000.050" and "1.000.050" both read as the number.
            const std::string &newer = offer.version;
            update_version_ = newer.size() > 1 && (newer[0] == 'v' || newer[0] == 'V') ? newer.substr(1) : newer;
            if (offer.installable && (first_start_ || offer.asked))
            {
                // Asked each time the app opens (not on returning from a game), and when the
                // player looked for it.
                update_ = offer;
                notes_laid_out_ = false;
                update_waiting_ = true;
            }
            else
            {
                stable_note_ = false;
                update_notice_left_ = kUpdateNoticeSeconds;
                cue(Cue::notify);
            }
        }
    }
    // The first stable release has appeared: said once, where the update notification shows.
    if (!update_waiting_ && update_notice_left_ <= 0.0f && selected_game_.empty() && modal_ == Modal::none &&
        intro_ > 1.2f && services_.take_stable_note())
    {
        stable_note_ = true;
        update_notice_left_ = kUpdateNoticeSeconds;
        cue(Cue::notify);
    }
    // The dialog waits for the welcome and for whatever dialog is open to close.
    if (update_waiting_ && modal_ == Modal::none && modal_shown_ == Modal::none && !transition_.running &&
        selected_game_.empty() && intro_ > 1.2f)
    {
        update_waiting_ = false;
        update_stage_ = UpdateStage::offer;
        update_stage_time_ = 0.0f;
        update_choice_ = 0;
        update_choice_x_.snap(0.0f);
        update_height_.snap(kUpdatePanelHeight);
        modal_ = modal_shown_ = Modal::update;
        message_.clear();
        cue(Cue::notify);
    }
}

void Launcher::draw_screen(Canvas &c, Screen screen)
{
    c.foot_right = 1800.0f;
    switch (screen)
    {
    case Screen::home:
        return draw_home(c);
    case Screen::library:
        return draw_library(c);
    case Screen::settings:
        return draw_settings(c);
    case Screen::files:
        return draw_files(c);
    case Screen::language:
        return draw_language(c);
    case Screen::credits:
        return draw_credits(c);
    case Screen::about:
        return draw_about(c);
    case Screen::achievements:
        return draw_achievements_screen(c);
    }
}

void Launcher::draw_frame(Canvas &c, const char *title, const char *copy)
{
    if (painted())
        return page::header(c, copy != nullptr ? copy : "", title);
    if (crafted())
        strip(c, {100.0f, 58.0f, std::max(text_width(c, title, th().size_display), copy != nullptr ? text_width(c, copy, th().size_small) : 0.0f) + 24.0f, 106.0f});
    text_shrink(c, title, 108.0f, baseline(62.0f, 64.0f, th().size_display), th().size_display,
                th().title, 1704.0f);
    if (copy != nullptr && *copy != '\0')
        text_shrink(c, copy, 110.0f, baseline(130.0f, 30.0f, th().size_small), th().size_small, th().copy,
                    1700.0f);
}

void Launcher::draw_footer(Canvas &c, const Hint *hints, int count)
{
    if (crafted())
    {
        draw_hint_bar(c, {hints, static_cast<std::size_t>(count)});
        return;
    }
    c.list.rounded_rect({108.0f, 955.0f, 1704.0f, 1.0f}, 0.0f, th().divider.with_alpha(0.9f));
    draw_hints(c, hints, count, 108.0f, 987.0f, th().copy, 1704.0f);
}

void Launcher::draw_update_notice(Canvas &c)
{
    const float shown = tween::clamp01(update_notice_in_.value);
    if (shown <= 0.01f || (update_version_.empty() && !stable_note_))
        return;
    gfx::DrawList &list = c.list;
    // Top right, over whatever the menu shows; it comes in from the right edge.
    const Rect panel{1352.0f, 44.0f, 520.0f, 108.0f};
    list.push_opacity(shown);
    list.push_transform(1.0f, 0.0f, 0.0f, (1.0f - shown) * 72.0f * motion(), 0.0f);
    glass(c, panel, 20.0f, th().panel.with_alpha(0.97f), th().accent.with_alpha(0.55f), 1.4f);
    // A mark at the left: a lime disc with an arrow up.
    const float cx = panel.x + 48.0f;
    const float cy = panel.y + 50.0f;
    list.circle(cx, cy, 20.0f, th().accent.with_alpha(0.22f));
    list.line(cx, cy + 9.0f, cx, cy - 9.0f, 2.6f, th().accent);
    list.line(cx - 8.0f, cy - 2.0f, cx, cy - 10.0f, 2.6f, th().accent);
    list.line(cx + 8.0f, cy - 2.0f, cx, cy - 10.0f, 2.6f, th().accent);
    const std::string headline = stable_note_ ? tr("A stable version is available") : tr("Update available");
    const std::string under = stable_note_ ? std::string{tr("Choose Stable in Settings > Updates.")} :
                                             fill(tr("Version {0} is on GitHub"), {update_version_});
    text_shrink(c, headline, panel.x + 88.0f, two_lines(panel.y + 6.0f, panel.h - 18.0f, th().size_text, th().size_small).first,
                th().size_text, th().title, panel.w - 112.0f);
    text_shrink(c, under, panel.x + 88.0f,
                two_lines(panel.y + 6.0f, panel.h - 18.0f, th().size_text, th().size_small).second, th().size_small, th().copy,
                panel.w - 112.0f);
    // The time it has left.
    const float left = tween::clamp01(update_notice_left_ / kUpdateNoticeSeconds);
    list.rounded_rect({panel.x + 20.0f, panel.y + panel.h - 12.0f, (panel.w - 40.0f) * left, 3.0f}, 1.5f,
                      th().accent.with_alpha(0.8f));
    list.pop_transform();
    list.pop_opacity();
}

void Launcher::draw_launch(Canvas &c)
{
    const float t = launch_.progress();
    // The menu dims, the game's cover steps forward, then everything goes dark.
    const float black = tween::cubic_in_out((t - 0.45f) / 0.55f);
    // The screen behind goes fully dark first: nothing of it reads behind the game's name.
    const float veil = std::max(tween::cubic_out(t / 0.16f), black);
    c.list.rounded_rect(kScreen, 0.0f, th().veil.with_alpha(veil));

    const float appear = tween::back_out(t / 0.38f);
    const float leave = 1.0f - tween::cubic_in_out((t - 0.60f) / 0.40f);
    c.list.push_opacity(tween::clamp01(t / 0.18f) * leave);
    c.list.push_transform(1.0f - 0.14f * (1.0f - appear) * motion(), 960.0f, 470.0f, 0.0f, 0.0f);
    const Rect art{810.0f, 300.0f, 300.0f, 300.0f};
    cover(c, launch_cover_, art, 16.0f, 1.0f);
    text_fit(c, launch_title_, 960.0f, 680.0f, th().size_heading, th().title, 1300.0f,
             Align::center);
    c.list.pop_transform();
    c.list.pop_opacity();
}

std::string Launcher::showing() const
{
    static constexpr const char *kModals[] = {"", "game", "mods", "mapping", "profiles", "update", "download",
                                              "source", "sources", "save_sync", "sync_setup", "pairing",
                                              "multiplayer", "preparing", "version_pick", "version_edit", "setup",
                                              "art", "art_key", "achievements", "art_question", "start_memory", "restart", "packs", "space", "job", "check",
                                              "report", "crash_question"};
    static constexpr const char *kScreens[] = {"home", "library", "settings", "files", "language", "credits", "about",
                                               "achievements"};
    const auto with = [](const char *name, const PageModel &model, const SettingsPage &page)
    {
        const auto at = static_cast<std::size_t>(std::max(0, page.category()));
        std::string out = name;
        if (at < model.categories.size())
            out += "/" + model.categories[at].label;
        return out;
    };
    if (modal_ == Modal::game)
        return with("game", game_cache_, game_page_);
    if (modal_ != Modal::none)
        return kModals[static_cast<std::size_t>(modal_)];
    if (screen_ == Screen::settings)
        return with("settings", settings_cache_, settings_page_);
    return kScreens[static_cast<std::size_t>(screen_)];
}

std::string Launcher::focused() const
{
    const bool game = modal_ == Modal::game;
    if (!game && (modal_ != Modal::none || screen_ != Screen::settings))
        return {};
    const PageModel &model = game ? game_cache_ : settings_cache_;
    const SettingsPage &page = game ? game_page_ : settings_page_;
    if (!page.entered())
        return {};
    const std::vector<int> shown = page.shown_rows(model);
    const auto at = static_cast<std::size_t>(std::max(0, page.focused_row()));
    if (at >= shown.size())
        return {};
    return shown[at] < 0 ? std::string{tr("Advanced options")} : model.rows[static_cast<std::size_t>(shown[at])].label;
}

void Launcher::draw(gfx::DrawList &list)
{
    Canvas c{list, fonts_, textures_, backdrop_, time_};
    backdrop_.draw(list, textures_, dim_.value, tween::clamp01(scene_.value));

    const bool launching = !selected_game_.empty();
    const float zoom =
        launching ? 1.0f + 0.045f * tween::cubic_in_out(launch_.progress()) * motion() : 1.0f;
    list.push_transform(zoom, 960.0f, 540.0f, 0.0f, 0.0f);
    // "Mods and cheats" is a page of its own: once it is in, nothing under it is drawn.
    // Nor under a long job, which leaves nothing else to do.
    const bool covered = (modal_shown_ == Modal::mods || (modal_shown_ == Modal::job && job_.stage == JobStage::running)) && modal_open_.value >= 0.999f;
    // Home's art lies behind the page bar; the page bar stays where it is while the pages slide.
    if (!covered)
    {
        draw_home_art(c);
        if (look_style() == nullptr)
            draw_home_figure(c);
        draw_page_bar(c);
    }
    if (covered)
    {
    }
    else if (transition_.running)
    {
        // The new page is there at once and eases in the last of its way; the one before shows through it for a frame or two.
        // (On paint both have their coats all the way: the paint was swept off and laid again at every page, and the screen
        // stood empty between them. Two pages of words over each other are not to be read, so that is kept short.)
        const float t = transition_.progress();
        const float e = tween::cubic_out(t), in = tween::clamp01(0.40f + 4.0f * t);
        const float direction = forward_ ? 1.0f : -1.0f;
        list.push_opacity(in < 1.0f ? 1.0f : 0.0f);
        list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        c.laid = 0;
        if (in < 1.0f)
            draw_screen(c, leaving_);
        list.pop_transform();
        list.pop_opacity();
        list.push_opacity(in);
        list.push_transform(1.0f, 0.0f, 0.0f, direction * 24.0f * (1.0f - e) * motion(), 0.0f);
        c.group = {};
        c.laid = 0;
        draw_screen(c, screen_);
        list.pop_transform();
        list.pop_opacity();
    }
    else
    {
        c.laid = 0;
        draw_screen(c, screen_);
    }
    // (In a character's look it stands before all of the page.)
    if (!covered && look_style() != nullptr && modal_open_.value < 0.999f)
        draw_home_figure(c);
    if (modal_shown_ != Modal::none)
    {
        const float opened = tween::clamp01(modal_open_.value);
        // The screen under a dialog does not read against it: the background covers it.
        c.foot_right = 1800.0f;
        dialog_backdrop(c, opened, modal_ == Modal::none);
        if (modal_shown_ == Modal::game)
            draw_game(c, opened);
        else if (modal_shown_ == Modal::achievements)
            draw_achievement_page(c, opened);
        else if (modal_shown_ == Modal::mods)
        {
            const OnGround plates(Lies::open);
            draw_mods(c, opened);
        }
        else if (modal_shown_ == Modal::packs)
            draw_packs(c, opened);
        else if (modal_shown_ == Modal::mapping)
            draw_mapping(c, opened);
        else if (modal_shown_ == Modal::profiles)
            draw_profiles(c, opened);
        else if (modal_shown_ == Modal::update)
            draw_update(c, opened);
        else if (modal_shown_ == Modal::download)
            draw_download(c, opened);
        else if (modal_shown_ == Modal::preparing)
            draw_prepare(c, opened);
        else if (modal_shown_ == Modal::source)
            draw_choice(c, opened);
        else if (modal_shown_ == Modal::save_sync)
            draw_save_sync(c, opened);
        else if (modal_shown_ == Modal::multiplayer)
            draw_multiplayer(c, opened);
        else if (modal_shown_ == Modal::sync_setup)
            draw_sync_setup(c, opened);
        else if (modal_shown_ == Modal::pairing)
            draw_pairing(c, opened);
        else if (modal_shown_ == Modal::art)
            draw_art(c, opened);
        else if (modal_shown_ == Modal::art_key)
            draw_art_key(c, opened);
        else if (modal_shown_ == Modal::sources)
            draw_sources(c, opened);
        else if (modal_shown_ == Modal::version_pick)
            draw_version_pick(c, opened);
        else if (modal_shown_ == Modal::start_memory)
            draw_start_memory(c, opened);
        else if (modal_shown_ == Modal::restart)
            draw_restart(c, opened);
        else if (modal_shown_ == Modal::space)
            draw_space(c, opened);
        else if (modal_shown_ == Modal::job)
            draw_job(c, opened);
        else if (modal_shown_ == Modal::art_question)
            draw_art_question(c, opened);
        else if (modal_shown_ == Modal::check)
            draw_check(c, opened);
        else if (modal_shown_ == Modal::report)
            draw_report(c, opened);
        else if (modal_shown_ == Modal::crash_question)
            draw_crash_question(c, opened);
        else if (modal_shown_ == Modal::version_edit)
            draw_version_edit(c, opened);
        else if (modal_shown_ == Modal::setup)
            draw_setup(c, opened);

    }
    list.pop_transform();
    c.group = {};
    c.laid = 0;
    c.still = false;
    c.sweep = 1.0f;
    c.drying = 0.0f;
    if (!(modal_ == Modal::job && job_.stage == JobStage::running))
    {
        draw_update_notice(c);
        draw_save_sync_notice(c);
    }
    if (launching)
        draw_launch(c);
    // Closing for the update: the screen goes dark over the last moments.
    if (modal_shown_ == Modal::update && update_stage_ == UpdateStage::closing)
    {
        const float dark = tween::cubic_in_out((update_stage_time_ - 2.2f) / 0.8f);
        if (dark > 0.0f)
            list.rounded_rect(kScreen, 0.0f, Color{0.0f, 0.0f, 0.0f, dark});
    }

    // The launcher arrives out of the dark.
    const float arrival = 1.0f - tween::cubic_out(intro_ / (first_start_ ? 0.7f : 0.45f));
    if (arrival > 0.0f)
        list.rounded_rect(kScreen, 0.0f, Color{0.0f, 0.0f, 0.0f, arrival});
}

} // namespace pe::ui
