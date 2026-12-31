// EglantinePS5 - Launcher: a game's own picture (Game settings > Art > Background or Card). The
// launcher serves a small upload page on the console's network address while this is open: a QR
// code and the address open it on a phone or a PC, the picture sent shows here and on Home at once.
// The covers folder's file name is the other way in. Circle goes back to the game's settings and
// closes the page.
// The SteamGridDB API key's dialog is made of the same parts: its page has a paste field, this
// console's browser can open it too, and the system keyboard is still there.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace pe::ui
{

using audio::Cue;

namespace
{

// As the pairing dialog (pairing.cpp): the QR code at the left, what to do at the right.
constexpr Rect kPanel{360.0f, 180.0f, 1200.0f, 720.0f};
constexpr Rect kQrBox{408.0f, 340.0f, 400.0f, 400.0f};
constexpr float kPollSeconds = 0.25f;

std::string megabytes(std::uint64_t bytes)
{
    const double value = static_cast<double>(bytes) / (1024.0 * 1024.0);
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f", value);
    return fill(tr("{0} MB"), {text});
}

constexpr float kStepLeft = kQrBox.x + kQrBox.w + 56.0f; // the right column
constexpr float kStepWidth = kPanel.x + kPanel.w - 48.0f - kStepLeft;
constexpr float kStepTop = 340.0f;
float step_pitch()
{
    return std::max(76.0f, text_size(th().size_small) * 1.36f * 2.0f + 12.0f);
}

// The panel with its title and the line under it. The caller pops the transform and the opacity.
void begin_panel(Canvas &c, float open, const std::string &title, const std::string &subtitle)
{
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f - 0.03f * (1.0f - open) * motion(), 960.0f, 540.0f, 0.0f, (1.0f - open) * 26.0f * motion());
    glass(c, kPanel, 28.0f, th().panel.with_alpha(0.98f), th().accent.with_alpha(0.38f), 1.8f);
    text_shrink(c, title, kPanel.x + 48.0f, baseline(kPanel.y + 34.0f, 62.0f, th().size_display), th().size_display,
                th().title, kPanel.w - 96.0f);
    text_fit(c, subtitle, kPanel.x + 48.0f, baseline(kPanel.y + 98.0f, 32.0f, th().size_small), th().size_small, th().note,
             kPanel.w - 96.0f);
}

// The QR code of the page being served (a turning arc until it is there), faint when it is not.
void draw_code(Canvas &c, const QrCode &code, bool live, float time)
{
    gfx::DrawList &list = c.list;
    list.push_opacity(live ? 1.0f : 0.12f);
    qr_box(list, kQrBox, code);
    if (code.size <= 0 && live)
        arc(list, kQrBox.x + kQrBox.w * 0.5f, kQrBox.y + kQrBox.h * 0.5f, 60.0f, 8.0f, time * 4.2f,
            3.14159265f * (0.55f + 0.45f * std::sin(time * 2.1f)), th().accent_deep);
    list.pop_opacity();
}

void draw_step(Canvas &c, const char *number, const std::string &value, float top)
{
    text(c, number, kStepLeft, baseline(top, 34.0f, th().size_text), th().size_text, accent_words());
    notice_block(c, value, kStepLeft + 40.0f, baseline(top, 34.0f, th().size_small), th().size_small, 30.0f, th().copy,
                 kStepWidth - 40.0f, 2, false);
}

} // namespace

void Launcher::poll_upload(float dt)
{
    // The page being served, for a picture or for the API key.
    if (modal_ != Modal::art && modal_ != Modal::art_key)
        return;
    art_key_hl_.update(dt);
    art_time_ += dt;
    art_wait_ += dt;
    if (art_wait_ < kPollSeconds || art_key_done_)
        return;
    art_wait_ = 0.0f;
    const ArtUpload::State was = art_upload_.state;
    art_upload_ = services_.art_upload();
    if (art_upload_.url != art_qr_text_)
    {
        art_qr_text_ = art_upload_.url;
        art_qr_ = art_upload_.url.empty() ? QrCode{} : make_qr_code(art_upload_.url);
    }
    // A key that arrived is checked and saved here, on the launcher's thread.
    if (modal_ == Modal::art_key)
        if (const std::optional<std::string> key = services_.take_art_key())
        {
            art_key_done_ = keep_art_key(*key);
            if (!art_key_done_) // the page is spent: a new one, the reason stays shown
                art_upload_ = services_.start_key_page();
        }
    if (art_upload_.state != was && art_upload_.state == ArtUpload::State::done && modal_ == Modal::art)
        cue(Cue::saved);
    else if (art_upload_.state != was && art_upload_.state == ArtUpload::State::failed)
        cue(Cue::error);
}

void Launcher::poll_game_art(float dt)
{
    if ((modal_ != Modal::game && modal_ != Modal::art) || games_.empty())
        return;
    game_art_wait_ += dt;
    if (game_art_wait_ < kPollSeconds)
        return;
    game_art_wait_ = 0.0f;
    const Game &game = games_[static_cast<std::size_t>(std::clamp(library_.selected, 0, static_cast<int>(games_.size()) - 1))];
    const GameArt was = game_art_;
    const bool other_game = game_art_title_ != game.title_id;
    game_art_ = services_.game_art(game.title_id);
    game_art_title_ = game.title_id;
    if (other_game)
    {
        game_art_said_ = game_art_.serial; // what happened before is not said now
        page_dirty_ = true;
        return;
    }
    if (game_art_.serial != game_art_said_)
    {
        game_art_said_ = game_art_.serial;
        if (!game_art_.message.empty())
        {
            say(game_art_.message, game_art_.message_warning);
            cue(game_art_.message_warning ? Cue::error : Cue::saved);
        }
        // A picture may be another at the same path: read again where it shows.
        for (const GameArt *art : {&was, static_cast<const GameArt *>(&game_art_)})
            for (const ArtSide &side : art->sides)
                if (!side.path.empty())
                    textures_.forget(side.path);
        page_dirty_ = true;
    }
    if (was.busy != game_art_.busy || was.sides[0].source != game_art_.sides[0].source ||
        was.sides[1].source != game_art_.sides[1].source || was.choices.size() != game_art_.choices.size() ||
        was.game != game_art_.game)
        page_dirty_ = true;
}

void Launcher::open_art_upload(int kind)
{
    if (games_.empty())
        return;
    const Game &game = games_[static_cast<std::size_t>(library_.selected)];
    art_kind_ = kind;
    art_key_done_ = false;
    art_qr_ = {};
    art_qr_text_.clear();
    art_time_ = 0.0f;
    art_wait_ = kPollSeconds; // read at once
    art_upload_ = services_.start_art_upload(game.title_id, kind, game.name);
    modal_ = modal_shown_ = Modal::art;
    message_.clear();
    cue(Cue::modal_open);
}

void Launcher::press_art(Key key)
{
    if (key == Key::cross && art_upload_.state == ArtUpload::State::failed)
    {
        services_.stop_art_upload();
        open_art_upload(art_kind_);
        return;
    }
    if (key == Key::circle || (key == Key::cross && art_upload_.state == ArtUpload::State::done))
    {
        services_.stop_art_upload();
        art_upload_ = {};
        modal_ = modal_shown_ = Modal::game;
        page_dirty_ = true;
        cue(Cue::back);
    }
}

void Launcher::draw_art(Canvas &c, float open)
{
    gfx::DrawList &list = c.list;
    const bool background = art_kind_ == 0;
    const Game *game = games_.empty() ? nullptr : &games_[static_cast<std::size_t>(library_.selected)];
    begin_panel(c, open, background ? tr("Your own background") : tr("Your own card"),
                game != nullptr ? game->name : std::string{});

    // At the left: the QR code while the page waits; the picture once it arrived (as Home shows it).
    const ArtUpload::State state = art_upload_.state;
    const bool done = state == ArtUpload::State::done;
    if (done)
    {
        const std::string &path = game_art_.sides[art_kind_].path;
        const Cover art = textures_.background(path);
        if (art.texture != 0)
        {
            const float aspect = art.aspect > 0.0f ? art.aspect : 16.0f / 9.0f;
            const float w = kQrBox.w, h = std::min(kQrBox.h, w / aspect);
            const Rect r{kQrBox.x, kQrBox.y + (kQrBox.h - h) * 0.5f, w, h};
            list.rounded_image(art.texture, r, {0.0f, 0.0f, 1.0f, 1.0f}, 18.0f,
                               Color{1.0f, 1.0f, 1.0f, tween::cubic_out(std::min(1.0f, art.age / 0.35f))});
        }
    }
    else
        draw_code(c, art_qr_, state != ArtUpload::State::failed, art_time_);

    // At the right: what to do, how it goes, and the covers folder.
    const float x = kStepLeft;
    const float width = kStepWidth;
    const float pitch = step_pitch();
    float folder_top = kStepTop + 2.0f * pitch + 120.0f;
    switch (state)
    {
    case ArtUpload::State::off:
    case ArtUpload::State::waiting:
    case ArtUpload::State::receiving:
    {
        draw_step(c, "1", tr("Scan the code with your phone, or open the address on a PC on the same network."), kStepTop);
        draw_step(c, "2", background ? tr("Choose a JPEG or PNG picture, up to 20 MB: wide art without text works best.")
                             : tr("Choose a JPEG or PNG picture, up to 20 MB: a wide picture with the game's name."),
                  kStepTop + pitch);
        const float address = kStepTop + 2.0f * pitch;
        // Whole, never cut: it is typed on a PC.
        text_shrink(c, art_upload_.url, x + 40.0f, baseline(address, 30.0f, th().size_small), th().size_small, th().value,
                    width - 40.0f);
        std::string status = state == ArtUpload::State::receiving ?
                                 fill(tr("Receiving the picture  ·  {0}"), {megabytes(art_upload_.received)}) :
                                 art_upload_.message.empty() ? std::string{tr("Waiting for a picture...")} : art_upload_.message;
        notice_block(c, status, x + 40.0f, baseline(after(address, 48.0f, th().size_small), 30.0f, th().size_small),
                     th().size_small, 30.0f, art_upload_.message.empty() ? th().accent_pale : th().warning, width - 40.0f, 2,
                     false);
        break;
    }
    case ArtUpload::State::done:
        text_shrink(c, tr("Done"), x, baseline(360.0f, 52.0f, th().size_heading), th().size_heading, accent_words(), width);
        notice_block(c, background ? tr("Your background is on Home now. Reset to automatic takes it away.")
                                   : tr("Your card is on Home now. Reset to automatic takes it away."),
                     x, baseline(424.0f, 32.0f, th().size_small), th().size_small, 32.0f, th().copy, width, 3, false);
        folder_top = 560.0f;
        break;
    case ArtUpload::State::failed:
        text_shrink(c, tr("The upload page could not open"), x, baseline(360.0f, 52.0f, th().size_heading),
                    th().size_heading, th().warning, width);
        notice_block(c, art_upload_.message, x, baseline(424.0f, 32.0f, th().size_small), th().size_small, 32.0f,
                     th().warning, width, 3, false);
        folder_top = 560.0f;
        break;
    }
    // The other way: a file in the covers folder (it comes before everything else).
    const ArtSide &side = game_art_.sides[art_kind_];
    if (!side.folder_names.empty())
    {
        list.rounded_rect({x, folder_top - 20.0f, width, 1.0f}, 0.0f, th().rule);
        text_fit(c, tr("Or put it in the covers folder:"), x, baseline(folder_top, 30.0f, th().size_small), th().size_small,
                 th().copy, width);
        const std::string stem = side.folder_names.substr(0, side.folder_names.rfind('.'));
        text_fit(c, game_art_.folder + "/" + side.folder_names, x, baseline(folder_top + 36.0f, 30.0f, th().size_small),
                 th().size_small, th().value, width);
        notice_block(c, fill(tr("or {0}.png. It comes before everything else."), {stem}), x,
                     baseline(folder_top + 72.0f, 30.0f, th().size_small), th().size_small, 30.0f, th().meta, width, 2,
                     false);
    }

    static constexpr Hint kWaiting[] = {{Pad::circle, TR("Back")}};
    static constexpr Hint kDone[] = {{Pad::cross, TR("Done")}};
    static constexpr Hint kFailed[] = {{Pad::cross, TR("Try again")}, {Pad::circle, TR("Back")}};
    const float hints = kPanel.y + kPanel.h - 54.0f;
    if (done)
        draw_hints(c, kDone, 1, x, hints, th().copy, width);
    else if (state == ArtUpload::State::failed)
        draw_hints(c, kFailed, 2, x, hints, th().copy, width);
    else
        draw_hints(c, kWaiting, 1, x, hints, th().copy, width);
    list.pop_transform();
    list.pop_opacity();
}

// ---------------------------------------------------------------- the SteamGridDB API key

void Launcher::open_art_key()
{
    art_key_back_ = modal_;
    art_key_done_ = false;
    art_key_row_ = 0;
    art_key_note_.clear();
    art_key_note_warning_ = false;
    art_key_hl_.reset();
    art_qr_ = {};
    art_qr_text_.clear();
    art_time_ = 0.0f;
    art_wait_ = kPollSeconds;
    art_upload_ = services_.start_key_page();
    open_modal(Modal::art_key);
}

void Launcher::close_art_key()
{
    services_.stop_art_upload();
    page_dirty_ = true;
    if (art_key_back_ == Modal::none)
        return close_modal();
    modal_ = modal_shown_ = art_key_back_;
    message_.clear();
    cue(Cue::back);
}

void Launcher::press_art_key(Key key)
{
    // The system keyboard has the controller until it closes.
    if (art_key_edit_.valid())
        return;
    if (key == Key::circle || (key == Key::cross && art_key_done_))
        return close_art_key();
    if (art_key_done_)
        return;
    if (key == Key::up || key == Key::down)
    {
        const int next = key == Key::down ? 1 : 0;
        if (next == art_key_row_)
            return;
        art_key_row_ = next;
        return play(tok::Interaction::move);
    }
    if (key != Key::cross)
        return;
    art_key_hl_.press();
    art_key_note_.clear();
    art_key_note_warning_ = false;
    if (art_key_row_ == 1)
        return edit_art_key();
    if (art_upload_.state == ArtUpload::State::failed)
    {
        art_wait_ = kPollSeconds;
        art_upload_ = services_.start_key_page();
        cue(Cue::select);
        return;
    }
    if (services_.open_page_here())
    {
        art_key_note_ = tr("Opened in the console's browser. Come back here when the key is saved.");
        cue(Cue::select);
    }
    else
    {
        art_key_note_ = tr("The console's browser did not open. Scan the code instead.");
        art_key_note_warning_ = true;
        cue(Cue::error);
    }
}

void Launcher::draw_art_key(Canvas &c, float open)
{
    const bool failed = art_upload_.state == ArtUpload::State::failed;
    begin_panel(c, open, tr("SteamGridDB API key"), tr("Free from steamgriddb.com. It is kept on this console only."));
    const float hints = kPanel.y + kPanel.h - 44.0f;
    if (!art_key_done_)
        draw_code(c, art_qr_, !failed, art_time_);
    else
    {
        // A check in the code's place.
        const float cx = kQrBox.x + kQrBox.w * 0.5f, cy = kQrBox.y + kQrBox.h * 0.5f;
        c.list.rounded_rect(kQrBox, 24.0f, th().text.with_alpha(0.05f));
        c.list.circle(cx, cy, 72.0f, th().accent);
        c.list.line(cx - 30.0f, cy + 2.0f, cx - 8.0f, cy + 24.0f, 9.0f, on_accent_fill(th().title));
        c.list.line(cx - 8.0f, cy + 24.0f, cx + 32.0f, cy - 22.0f, 9.0f, on_accent_fill(th().title));
    }
    if (art_key_done_)
    {
        text_shrink(c, tr("Done"), kStepLeft, baseline(360.0f, 52.0f, th().size_heading), th().size_heading, accent_words(),
                    kStepWidth);
        notice_block(c, prefs_.background_art ? tr("Your key is saved. Art for your games downloads by itself now.") :
                                                tr("Your key is saved. Turn on Download game art to use it."),
                     kStepLeft, baseline(424.0f, 32.0f, th().size_small), th().size_small, 32.0f, th().copy, kStepWidth, 3,
                     false);
        static constexpr Hint kDone[] = {{Pad::cross, TR("Done")}};
        draw_hints(c, kDone, 1, kStepLeft, hints, th().copy, kStepWidth);
    }
    else
    {
        // ---- the page, on a phone or a PC ----
        float top = kStepTop;
        const bool noted = !art_key_note_.empty();
        const std::string said = noted ? art_key_note_ :
                                 !art_upload_.message.empty() ? art_upload_.message : std::string{tr("Waiting for your key...")};
        const Color ink = (noted ? art_key_note_warning_ : !art_upload_.message.empty()) ? th().warning : th().accent_pale;
        if (failed)
        {
            text_shrink(c, tr("The key's page could not open"), kStepLeft, baseline(top, 52.0f, th().size_heading),
                        th().size_heading, th().warning, kStepWidth);
            notice_block(c, said, kStepLeft, baseline(top + 64.0f, 32.0f, th().size_small), th().size_small, 32.0f, ink,
                         kStepWidth, 3, false);
        }
        else
        {
            draw_step(c, "1", tr("Scan the code with your phone, or open the address on a PC on the same network."), top);
            draw_step(c, "2", tr("Open the link on the page, copy your key, paste it in the page and press Save."),
                      top + step_pitch());
            top += 2.0f * step_pitch();
            text_shrink(c, art_upload_.url, kStepLeft + 40.0f, baseline(top, 30.0f, th().size_small), th().size_small,
                        th().value, kStepWidth - 40.0f);
            notice_block(c, said, kStepLeft + 40.0f, baseline(after(top, 40.0f, th().size_small), 30.0f, th().size_small),
                         th().size_small, 30.0f, ink, kStepWidth - 40.0f, 2, false);
        }
        // ---- on this console ----
        SettingRow rows[2];
        rows[0].label = failed ? tr("Try again") : tr("Open on this console");
        rows[0].help = failed ? tr("Opens the page again.") : tr("The same page in the PS5's browser.");
        rows[0].kind = failed ? RowKind::action : RowKind::link;
        rows[1].label = tr("Type it");
        rows[1].help = tr("With the PS5's keyboard.");
        rows[1].kind = RowKind::link;
        const float rows_top = hints - 32.0f - 2.0f * tok::kRowHeightTwo - tok::kRowGap;
        draw_setting_rows(c, art_key_hl_, kStepLeft, rows_top, kStepWidth, rows, art_key_row_);
        static constexpr Hint kHints[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
        draw_hints(c, kHints, 2, kStepLeft, hints, th().copy, kStepWidth);
    }
    c.list.pop_transform();
    c.list.pop_opacity();
}

} // namespace pe::ui
