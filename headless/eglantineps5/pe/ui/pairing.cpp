// EglantinePS5 - Launcher: Settings > Save sync. Each profile with the server it keeps its save
// data on (save-sync.json). Cross pairs one with a server without typing: the server shows in a
// QR code and a short code, the player approves it on the phone signed in as the profile's user,
// and the console gets a sign-in of its own. Square, twice, unlinks a profile.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include <algorithm>
#include <deque>
#include <cmath>
#include <string>

namespace pe::ui
{

using audio::Cue;

namespace
{

constexpr float kRowPitch = 96.0f;
constexpr int kRowsShown = 4;
// The pairing dialog: the QR code at the left, what to do at the right.
constexpr Rect kPairPanel{360.0f, 180.0f, 1200.0f, 720.0f};
constexpr Rect kQrBox{408.0f, 340.0f, 400.0f, 400.0f};
constexpr float kPollSeconds = 0.25f;
constexpr float kRefreshSeconds = 2.0f;

// A code as it is easier to read: in two halves.
std::string spaced(const std::string &code)
{
    return code.size() == 8 ? code.substr(0, 4) + " " + code.substr(4) : code;
}

std::string minutes(int seconds)
{
    const int left = std::max(0, seconds);
    char text[16];
    std::snprintf(text, sizeof(text), "%d:%02d", left / 60, left % 60);
    return text;
}

} // namespace

void Launcher::open_sync_setup()
{
    sync_setup_ = services_.save_sync_setup();
    pair_servers_ = services_.pair_servers();
    sync_setup_choosing_ = false;
    unlink_armed_ = -1;
    sync_setup_rows_.visible = kRowsShown;
    sync_setup_rows_.pitch = kRowPitch;
    sync_setup_rows_.wrap = false;
    sync_setup_rows_.reset(static_cast<int>(sync_setup_.profiles.size()), 0);
    open_modal(Modal::sync_setup);
}

void Launcher::refresh_sync_setup(float dt)
{
    // While Settings shows the save sync's summary, it follows save-sync.json (edited over FTP).
    sync_setup_wait_ += dt;
    if (sync_setup_wait_ < kRefreshSeconds || screen_ != Screen::settings || modal_ != Modal::none)
        return;
    sync_setup_wait_ = 0.0f;
    sync_setup_ = services_.save_sync_setup();
}

void Launcher::start_pairing(int profile, int server)
{
    sync_setup_profile_ = profile;
    pair_server_ = server;
    if (!services_.start_pairing(profile, server))
    {
        // The last one may still be ending; else the profile or the server is gone (sources.json or
        // the profiles changed meanwhile): back to the list as it is now.
        const PairingStage stage = services_.pairing().stage;
        const bool running = stage == PairingStage::asking || stage == PairingStage::waiting;
        if (modal_ == Modal::pairing)
            press_pairing(Key::circle);
        say(running ? tr("Another pairing is still running.") : tr("This user or server no longer exists."), true);
        cue(Cue::error);
        return;
    }
    pairing_ = services_.pairing();
    pairing_time_ = 0.0f;
    pairing_wait_ = 0.0f;
    pairing_qr_ = {};
    pairing_qr_text_.clear();
    modal_ = modal_shown_ = Modal::pairing;
    message_.clear();
    cue(Cue::modal_open);
}

void Launcher::press_sync_setup(Key key)
{
    const int profiles = static_cast<int>(sync_setup_.profiles.size());
    switch (key)
    {
    case Key::up:
    case Key::down:
        unlink_armed_ = -1;
        if (sync_setup_rows_.move(key == Key::down ? 1 : -1))
        {
            message_.clear();
            cue(Cue::focus);
        }
        return;
    case Key::circle:
        if (sync_setup_choosing_)
        {
            // Back to the profiles.
            sync_setup_choosing_ = false;
            sync_setup_rows_.reset(profiles, sync_setup_profile_);
            cue(Cue::back);
            return;
        }
        close_modal();
        return;
    case Key::cross:
    {
        const int row = sync_setup_rows_.selected;
        if (sync_setup_choosing_)
            return start_pairing(sync_setup_profile_, row);
        if (row < 0 || row >= profiles)
            return;
        if (!sync_setup_.error.empty())
        {
            say(tr("save-sync.json cannot be read: correct it over FTP first."), true);
            cue(Cue::error);
            return;
        }
        if (pair_servers_.empty())
        {
            say(tr("No server to pair with: add a RomM server to sources.json, or set save-sync.json up over FTP."), true);
            cue(Cue::error);
            return;
        }
        if (pair_servers_.size() == 1)
            return start_pairing(row, 0);
        // Which server, when several can pair.
        sync_setup_choosing_ = true;
        sync_setup_profile_ = row;
        sync_setup_rows_.reset(static_cast<int>(pair_servers_.size()), 0);
        cue(Cue::select);
        return;
    }
    case Key::square:
    {
        const int row = sync_setup_rows_.selected;
        if (sync_setup_choosing_ || row < 0 || row >= profiles || !sync_setup_.profiles[static_cast<std::size_t>(row)].linked)
            return;
        if (unlink_armed_ != row)
        {
            unlink_armed_ = row;
            say(fill(tr("Square again unpairs {0}. Its save data stays on the console and on the server."),
                     {sync_setup_.profiles[static_cast<std::size_t>(row)].name}));
            cue(Cue::notify);
            return;
        }
        unlink_armed_ = -1;
        if (services_.unlink_profile(row))
        {
            sync_setup_ = services_.save_sync_setup();
            say(tr("Unpaired. Its save data is no longer synced."));
            cue(Cue::select);
        }
        else
        {
            say(tr("Could not change save-sync.json."), true);
            cue(Cue::error);
        }
        return;
    }
    default:
        return;
    }
}

void Launcher::draw_sync_setup(Canvas &c, float open)
{
    const bool choosing = sync_setup_choosing_;
    const std::string chosen = sync_setup_profile_ < static_cast<int>(sync_setup_.profiles.size()) ?
                                   sync_setup_.profiles[static_cast<std::size_t>(sync_setup_profile_)].name :
                                   std::string{};
    std::deque<std::string> kept; // the rows' words (a deque: what was added stays where it is)
    const auto keep = [&kept](std::string value) -> std::string_view { return kept.emplace_back(std::move(value)); };
    DialogContent content;
    content.title = keep(choosing ? fill(tr("Pair {0} with"), {chosen}) : std::string{tr("Save sync")});
    const bool said = !message_.empty() && message_age_ < 6.0f;
    content.text = keep(
        said                       ? message_ :
        !sync_setup_.error.empty() ? fill(tr("save-sync.json cannot be read ({0}). Nothing syncs until it is "
                                             "corrected over FTP."),
                                          {sync_setup_.error}) :
        choosing                   ? std::string{tr("Several servers can keep the save data. Which one should this "
                                                    "user's go to?")} :
                                     std::string{tr("Each user can keep save data on a server, in their own account there. "
                                                    "Press Cross to pair a user. No typing: you sign in on your phone.")});
    content.text_warning = (said && message_warning_) || !sync_setup_.error.empty();

    std::vector<DialogRow> rows(static_cast<std::size_t>(sync_setup_rows_.count));
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        DialogRow &row = rows[i];
        if (choosing)
        {
            if (i >= pair_servers_.size())
                continue;
            row.title = pair_servers_[i].name;
            row.detail = pair_servers_[i].address;
            continue;
        }
        if (i >= sync_setup_.profiles.size())
            continue;
        const SaveSyncProfile &profile = sync_setup_.profiles[i];
        row.title = profile.current ? keep(profile.name + "  ·  " + tr("playing")) : std::string_view{profile.name};
        if (!profile.note.empty())
        {
            row.detail = profile.note;
            row.detail_tone = Tone::warning;
        }
        else
            row.detail = profile.linked ? std::string_view{profile.server} :
                                          std::string_view{tr("Not paired: its save data stays on the console")};
        row.state = profile.linked ? (profile.note.empty() ? tr("Paired") : tr("Needs attention")) : tr("Not paired");
        row.state_tone = profile.linked && profile.note.empty() ? Tone::accent : Tone::normal;
    }
    content.rows = rows;

    const bool linked = !choosing && sync_setup_rows_.selected < static_cast<int>(sync_setup_.profiles.size()) &&
                        sync_setup_.profiles[static_cast<std::size_t>(sync_setup_rows_.selected)].linked;
    static constexpr Hint kProfileHints[] = {
        {Pad::updown, TR("Select")}, {Pad::cross, TR("Pair")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kLinkedHints[] = {{Pad::updown, TR("Select")},
                                            {Pad::cross, TR("Pair again")},
                                            {Pad::square, TR("Unpair")},
                                            {Pad::circle, TR("Back")}};
    if (linked)
        content.hints = kLinkedHints;
    else
        content.hints = kProfileHints;
    tall_.draw(c, content, sync_setup_rows_.selected, open);
}

void Launcher::poll_pairing(float dt)
{
    if (modal_ != Modal::pairing)
        return;
    pairing_time_ += dt;
    pairing_wait_ += dt;
    if (pairing_wait_ < kPollSeconds)
        return;
    pairing_wait_ = 0.0f;
    const PairingStage was = pairing_.stage;
    pairing_ = services_.pairing();
    if (pairing_.address != pairing_qr_text_)
    {
        pairing_qr_text_ = pairing_.address;
        pairing_qr_ = pairing_.address.empty() ? QrCode{} : make_qr_code(pairing_.address);
    }
    if (pairing_.stage != was && pairing_.stage == PairingStage::done)
        cue(Cue::notify);
    else if (pairing_.stage != was && pairing_.stage == PairingStage::failed)
        cue(Cue::error);
}

void Launcher::press_pairing(Key key)
{
    const bool over = pairing_.stage == PairingStage::done || pairing_.stage == PairingStage::failed;
    if (key == Key::cross && pairing_.stage == PairingStage::failed)
    {
        // Once more, with a new code.
        services_.cancel_pairing();
        start_pairing(sync_setup_profile_, pair_server_);
        return;
    }
    if (key == Key::circle || (key == Key::cross && over))
    {
        services_.cancel_pairing();
        const bool done = pairing_.stage == PairingStage::done;
        pairing_ = {};
        // Back to Settings > Save sync, as it is now.
        sync_setup_ = services_.save_sync_setup();
        sync_setup_choosing_ = false;
        sync_setup_rows_.reset(static_cast<int>(sync_setup_.profiles.size()), sync_setup_profile_);
        modal_ = modal_shown_ = Modal::sync_setup;
        if (done)
            say(tr("Paired. The user's save data syncs from now on."));
        cue(Cue::back);
    }
}

void Launcher::draw_pairing(Canvas &c, float open)
{
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f - 0.03f * (1.0f - open) * motion(), 960.0f, 540.0f, 0.0f,
                        (1.0f - open) * 26.0f * motion());
    glass(c, kPairPanel, 28.0f, th().panel.with_alpha(0.98f), th().accent.with_alpha(0.38f), 1.8f);
    text_shrink(c, fill(tr("Pair {0}"), {pairing_.profile}), kPairPanel.x + 48.0f,
                baseline(kPairPanel.y + 34.0f, 62.0f, th().size_display), th().size_display, th().title,
                kPairPanel.w - 96.0f);
    text_fit(c, fill(tr("with {0}"), {pairing_.server}), kPairPanel.x + 48.0f, baseline(kPairPanel.y + 98.0f, 32.0f, th().size_small),
             th().size_small, th().note, kPairPanel.w - 96.0f);

    // The QR code: dark modules on white, with the quiet zone it needs around it. Once it is
    // over, it fades: there is nothing to scan any more.
    const bool live = pairing_.stage == PairingStage::waiting || pairing_.stage == PairingStage::asking ||
                      pairing_.stage == PairingStage::idle;
    list.push_opacity(live ? 1.0f : 0.12f);
    qr_box(list, kQrBox, pairing_qr_);
    if (pairing_qr_.size <= 0)
    {
        // Asking the server for a code: a turning arc where the code will be.
        arc(list, kQrBox.x + kQrBox.w * 0.5f, kQrBox.y + kQrBox.h * 0.5f, 60.0f, 8.0f, pairing_time_ * 4.2f,
            3.14159265f * (0.55f + 0.45f * std::sin(pairing_time_ * 2.1f)), th().accent_deep);
    }
    list.pop_opacity();

    // What to do, at the right.
    const float x = kQrBox.x + kQrBox.w + 56.0f;
    const float width = kPairPanel.x + kPairPanel.w - 48.0f - x;
    const auto step = [&](const char *number, const std::string &value, float top)
    {
        text(c, number, x, baseline(top, 34.0f, th().size_text), th().size_text, accent_words());
        notice_block(c, value, x + 40.0f, baseline(top, 34.0f, th().size_small), th().size_small, 30.0f, th().copy,
                     width - 40.0f, 2, false);
    };
    switch (pairing_.stage)
    {
    case PairingStage::idle:
    case PairingStage::asking:
        text_shrink(c, tr("Asking the server for a code..."), x, baseline(360.0f, 40.0f, th().size_text), th().size_text,
                    th().value, width);
        break;
    case PairingStage::waiting:
    {
        // Each step two lines at most; with Larger text the steps move apart to keep their gap.
        const float pitch = std::max(76.0f, text_size(th().size_small) * 1.36f * 2.0f + 12.0f);
        step("1", tr("Scan the code with your phone, or open the address below."), 340.0f);
        step("2", fill(tr("Sign in to {0} as the person this user's save data belongs to."), {pairing_.server}),
             340.0f + pitch);
        step("3", tr("Check that it shows this same code, then approve."), 340.0f + 2.0f * pitch);
        const float code = 340.0f + 3.0f * pitch - 12.0f;
        text(c, spaced(pairing_.code), x + 40.0f, baseline(code, 72.0f, th().size_display), th().size_display,
             th().title, Align::left, 6.0f);
        const float address = after(code + 48.0f, 32.0f, th().size_small);
        text_fit(c, pairing_.address, x + 40.0f, baseline(address, 30.0f, th().size_small), th().size_small, th().meta,
                 width - 40.0f);
        text_fit(c, fill(tr("Waiting for the approval  ·  the code works for {0} more"), {minutes(pairing_.seconds_left)}),
                 x + 40.0f, baseline(after(address, 48.0f, th().size_small), 30.0f, th().size_small), th().size_small,
                 th().accent_pale, width - 40.0f);
    }
        break;
    case PairingStage::done:
        text_shrink(c, tr("Paired"), x, baseline(360.0f, 52.0f, th().size_heading), th().size_heading, accent_words(), width);
        notice_block(c,
                     pairing_.user.empty() ?
                         std::string{tr("The user's save data syncs with the server from now on.")} :
                         fill(tr("The user's save data syncs as {0} from now on."), {pairing_.user}),
                     x, baseline(424.0f, 32.0f, th().size_small), th().size_small, 32.0f, th().copy, width, 3, false);
        break;
    case PairingStage::failed:
        text_shrink(c, tr("Not paired"), x, baseline(360.0f, 52.0f, th().size_heading), th().size_heading,
                    th().warning, width);
        notice_block(c,
                     pairing_.denied  ? std::string{tr("Someone declined it on the server.")} :
                     pairing_.expired ? std::string{tr("Nobody approved the code in time.")} :
                                        pairing_.error,
                     x, baseline(424.0f, 32.0f, th().size_small), th().size_small, 32.0f, th().warning, width, 3, false);
        break;
    }

    static constexpr Hint kWaiting[] = {{Pad::circle, TR("Cancel")}};
    static constexpr Hint kDone[] = {{Pad::cross, TR("Done")}};
    static constexpr Hint kFailed[] = {{Pad::cross, TR("Try again")}, {Pad::circle, TR("Back")}};
    const float hints = kPairPanel.y + kPairPanel.h - 54.0f;
    if (pairing_.stage == PairingStage::done)
        draw_hints(c, kDone, 1, x, hints, th().copy, width);
    else if (pairing_.stage == PairingStage::failed)
        draw_hints(c, kFailed, 2, x, hints, th().copy, width);
    else
        draw_hints(c, kWaiting, 1, x, hints, th().copy, width);
    list.pop_transform();
    list.pop_opacity();
}

} // namespace pe::ui
