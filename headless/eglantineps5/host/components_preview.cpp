// EglantinePS5 - PC preview of the shared components and the Home concepts (redesign phase 1).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "components_preview.hpp"

// The sample rows below name only the fields they set.
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

#include "pe/core/strings.hpp"
#include "pe/ui/components.hpp"
#include "pe/ui/layout.hpp"

#include <GL/glcorearb.h>

#include "stb_image_write.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace pe::host
{

namespace
{

using namespace pe::ui;
using tok::Interaction;

constexpr float kFrame = 1.0f / 60.0f;
const Color kWhite{1.0f, 1.0f, 1.0f, 1.0f};
const Color kBlack{0.0f, 0.0f, 0.0f, 1.0f};

struct Shooter
{
    PreviewTarget &t;
    gfx::DrawList list;
    std::vector<unsigned char> pixels;
    Backdrop backdrop;
    bool ok = true;

    explicit Shooter(PreviewTarget &target) : t(target)
    {
        pixels.resize(static_cast<std::size_t>(t.width) * static_cast<std::size_t>(t.height) * 4);
    }
    void draw(const std::function<void(Canvas &)> &paint)
    {
        list.clear();
        Canvas c{list, t.fonts, t.textures, backdrop, 0.0f};
        paint(c);
    }
    void shoot(const std::string &name, const std::function<void(Canvas &)> &paint)
    {
        draw(paint);
        t.batch.sync_font_texture(t.fonts.texture, *t.fonts.font);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        t.batch.draw(list, gfx::fit_viewport(t.width, t.height), t.width, t.height);
        glReadPixels(0, 0, t.width, t.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        const std::string path = t.output + "/" + name + ".png";
        const bool written = stbi_write_png(path.c_str(), t.width, t.height, 4, pixels.data(), t.width * 4) != 0;
        std::fprintf(stderr, "%s: %zu instances%s\n", name.c_str(), list.instances().size(),
                     written ? "" : " (not written)");
        ok = ok && written;
    }
    // Loads every sample game's cover (they load a few a frame and fade in).
    void preload(const std::vector<Game> &games)
    {
        for (int pass = 0; pass < 8; ++pass)
        {
            draw([&](Canvas &c)
                 {
                     for (const Game &game : games)
                     {
                         for (const float size : {96.0f, 128.0f, 150.0f, 176.0f, 192.0f, 216.0f, 420.0f, 560.0f,
                                                  720.0f, 1920.0f})
                             c.textures.cover(game.cover, size);
                     }
                 });
            t.textures.pump(0.5f, 64);
        }
    }
};

// A caption for a sheet: what the picture shows (small, top left, not part of the design).
void caption(Canvas &c, std::string_view value, float x = 120.0f, float y = 60.0f)
{
    text(c, value, x, y, 22.0f, th().accent_pale);
}

void dim_backdrop(Canvas &c, float dim = 0.55f)
{
    c.backdrop.draw(c.list, c.textures, dim);
}

// The page bar as launcher.cpp draws it (pages, controllers, clock), for the mockups.
void page_bar(Canvas &c, int page, float size = 40.0f, float top = 80.0f)
{
    const char *names[] = {"Home", "Library", "Settings", "About"};
    const float height = 64.0f;
    const float cy = top + height * 0.5f;
    if (c.textures.brand() != 0)
        c.list.rounded_image(c.textures.brand(), {120.0f, cy - 28.0f, 56.0f, 56.0f}, {0.0f, 0.0f, 1.0f, 1.0f}, 12.0f,
                             kWhite);
    // As the launcher's page bar: L1/R1 through the shared button hint, the page shown in white,
    // never a line under it.
    float x = 200.0f;
    const ButtonHintStyle bumper = ButtonHintStyle::page_bar();
    x += button_hint(c, {Pad::l1, ""}, x, cy, th().muted, bumper) + bumper.gap;
    for (int i = 0; i < 4; ++i)
    {
        const float w = text_width(c, names[i], size);
        text(c, names[i], x, baseline(top, height, size), size, i == page ? th().title : th().muted);
        x += w + 40.0f;
    }
    button_hint(c, {Pad::r1, ""}, x - 40.0f + bumper.gap, cy, th().muted, bumper);
    for (int p = 0; p < 4; ++p)
        controller_icon(c, {1460.0f + 52.0f * static_cast<float>(p), cy - 15.0f, 44.0f, 31.0f}, p < 2 ? 1.0f : 0.0f);
    text(c, "21:47", 1800.0f, baseline(top + 12.0f, 40.0f, th().size_clock), th().size_clock, th().clock,
         Align::right);
}

// ---------------------------------------------------------------- the component sheets

struct Rows
{
    std::array<SettingRow, 6> rows;
    Rows()
    {
        rows[0] = {"Console mode", "How games see the console", "Docked", RowKind::value};
        rows[1] = {"Resolution", "Higher is sharper, and slower", "1440p", RowKind::chooser};
        rows[1].changed = true;
        rows[1].resettable = true;
        rows[2] = {"Vibration", "Controller rumble in games", "", RowKind::toggle, 1.0f};
        rows[3] = {"Performance overlay", "Frame rate and memory in a corner", "", RowKind::toggle, 0.0f};
        rows[4] = {"Mods", "Files that change the game", "2 of 3 on", RowKind::link};
        rows[4].changed = true;
        rows[5] = {"Update", "", "1.2.0", RowKind::value};
        rows[5].enabled = false;
        rows[5].reason = "The mod Course pack needs update 1.1.0";
    }
};

void rows_sheet(Shooter &s)
{
    Rows sample;
    FocusHighlight left, right;
    for (int frame = 0; frame < 2; ++frame)
    {
        left.update(kFrame);
        right.update(kFrame);
        s.draw([&](Canvas &c)
               {
                   draw_setting_rows(c, left, 120.0f, 200.0f, 820.0f, sample.rows, 1);
                   draw_setting_rows(c, right, 980.0f, 200.0f, 820.0f, sample.rows, 5);
               });
    }
    s.shoot("components-rows", [&](Canvas &c)
            {
                dim_backdrop(c);
                caption(c, "SettingRow: value, chooser (focused, changed: dot + Square Reset), switch on/off, link, "
                           "disabled with its reason");
                text(c, "Focus on a changed chooser", 120.0f, 160.0f, th().size_small, th().muted);
                text(c, "Focus on a disabled row: its reason stays readable", 980.0f, 160.0f, th().size_small,
                     th().muted);
                draw_setting_rows(c, left, 120.0f, 200.0f, 820.0f, sample.rows, 1);
                draw_setting_rows(c, right, 980.0f, 200.0f, 820.0f, sample.rows, 5);
                // Switch states and tags.
                const float y = 820.0f;
                text(c, "Switch", 120.0f, y + 8.0f, th().size_small, th().muted);
                const float positions[] = {0.0f, 0.35f, 0.7f, 1.0f};
                for (int i = 0; i < 4; ++i)
                    draw_switch(c, 320.0f + 100.0f * static_cast<float>(i), y, positions[i]);
                draw_switch(c, 760.0f, y, 1.0f, false);
                text(c, "off / moving / on / disabled", 780.0f, y + 8.0f, th().size_small, th().faint);
                text(c, "Tag", 1180.0f, y + 8.0f, th().size_small, th().muted);
                draw_tag(c, "Last played", 1440.0f, y, th().value, th().row_focus);
                draw_tag(c, "In use", 1580.0f, y, th().value, th().row_focus);
                static constexpr Hint kHints[] = {{Pad::square, TR("Reset")},
                                                  {Pad::dpad, TR("Navigate")},
                                                  {Pad::circle, TR("Back")},
                                                  {Pad::cross, TR("Select")}};
                draw_hint_bar(c, kHints, "Saved for every game");
            });
}

void cards_sheet(Shooter &s)
{
    static const Card kModes[] = {{"Docked", "1080p on the TV", Icon::tv}, {"Handheld", "720p, lighter", Icon::handheld}};
    static const Card kPresets[] = {{"Performance", "Steadier frame rate", Icon::bolt},
                                    {"Balanced", "Recommended", Icon::gauge},
                                    {"Quality", "Sharper, may slow down", Icon::gem}};
    static const Card kLocked[] = {{"Docked", "1080p on the TV", Icon::tv},
                                   {"Handheld", "", Icon::handheld, false, "This version runs docked only"}};
    CardChooser modes, presets, locked;
    modes.reset(2, 0);
    presets.reset(3, 1);
    locked.reset(2, 0);
    const Rect mode_area{120.0f, 230.0f, 816.0f, tok::kCardHeight};
    const Rect preset_area{120.0f, 520.0f, 1224.0f, tok::kCardHeight};
    const Rect locked_area{984.0f, 230.0f, 816.0f, tok::kCardHeight};
    const auto paint = [&](Canvas &c, bool mode_focus)
    {
        dim_backdrop(c);
        caption(c, "CardChooser: moving highlights (white ring) / Cross selects (accent wash + check). Moving never "
                   "changes the value.");
        text(c, "Console mode: Docked selected, highlight moved to Handheld", 120.0f, 200.0f, th().size_small,
             th().muted);
        modes.draw(c, mode_area, kModes, mode_focus);
        text(c, "A card that cannot be chosen: faded, lock, reason", 984.0f, 200.0f, th().size_small, th().muted);
        locked.draw(c, locked_area, kLocked, false);
        text(c, "Graphics preset", 120.0f, 490.0f, th().size_small, th().muted);
        presets.draw(c, preset_area, kPresets, !mode_focus);
        static constexpr Hint kHints[] = {{Pad::leftright, TR("Highlight")}, {Pad::cross, TR("Select")},
                                          {Pad::circle, TR("Back")}};
        draw_hint_bar(c, kHints);
    };
    const auto run = [&](int frames, bool mode_focus)
    {
        for (int i = 0; i < frames; ++i)
        {
            modes.update(kFrame);
            presets.update(kFrame);
            locked.update(kFrame);
            s.draw([&](Canvas &c) { paint(c, mode_focus); });
        }
    };
    run(2, true);
    modes.move(1); // highlight only
    run(30, true);
    s.shoot("components-cards", [&](Canvas &c) { paint(c, true); });
    // Over to the presets: Right to Quality, then Cross; the check draws in, Balanced's fades.
    run(2, false);
    presets.move(1);
    run(30, false);
    s.shoot("components-cards-highlight", [&](Canvas &c) { paint(c, false); });
    presets.choose(kPresets);
    const int marks[] = {0, 3, 6, 9, 13};
    int at = 0;
    for (int f = 0; f <= 13; ++f)
    {
        if (f > 0)
            run(1, false);
        if (at < 5 && marks[at] == f)
        {
            char name[64];
            std::snprintf(name, sizeof name, "components-cards-check-f%02d", f);
            s.shoot(name, [&](Canvas &c) { paint(c, false); });
            ++at;
        }
    }
}

// The Game settings page as phase 2 would build it: categories left, options right.
struct GameSettingsPage
{
    std::array<Category, 8> categories{{{"Console mode", "Docked"},
                                        {"Graphics", "Follows Settings"},
                                        {"Performance", "2 changed", true},
                                        {"Audio", "Follows Settings"},
                                        {"Controls", "Own button mapping", true},
                                        {"Mods", "2 of 3 on"},
                                        {"Versions", "Update 1.2.0 + Course pack"},
                                        {"Save data", "Shared with other versions"}}};
    std::array<SettingRow, 5> rows{};
    CategoryColumn column;
    FocusHighlight options;
    GameSettingsPage()
    {
        rows[0] = {"Graphics preset", "Follows Settings: Balanced", "Balanced", RowKind::value};
        rows[1] = {"Resolution", "Higher is sharper, and slower", "1440p", RowKind::chooser};
        rows[1].changed = true;
        rows[1].resettable = true;
        rows[2] = {"Frame rate limit", "Follows Settings", "60", RowKind::value};
        rows[3] = {"Anti-aliasing", "Smooths edges", "", RowKind::toggle, 1.0f};
        rows[4] = {"Shader cache", "", "Rebuild", RowKind::link};
        rows[4].enabled = false;
        rows[4].reason = "Not available while the game's update is missing";
        column.reset(static_cast<int>(categories.size()), 1);
    }
    void update(float dt)
    {
        column.update(dt);
        options.update(dt);
    }
    void paint(Canvas &c, const char *note)
    {
        dim_backdrop(c, 0.62f);
        page_bar(c, 2);
        caption(c, note, 1100.0f, 40.0f);
        const Rect page{120.0f, 196.0f, 1680.0f, 720.0f};
        column.draw(c, page, categories);
        const Rect area = column.options_area(page);
        // The options: a preview while the column has the focus, focused once entered.
        const float focus = column.slide();
        text(c, categories[static_cast<std::size_t>(column.selected())].label, area.x + 8.0f,
             baseline(page.y, 48.0f, th().size_heading), th().size_heading, th().title);
        draw_setting_rows(c, options, area.x, page.y + 64.0f, area.w, rows, column.entered() ? 1 : -1,
                          0.72f + 0.28f * focus);
        static constexpr Hint kColumn[] = {{Pad::cross, TR("Open")}, {Pad::updown, TR("Category")},
                                           {Pad::circle, TR("Back")}};
        static constexpr Hint kOptions[] = {{Pad::cross, TR("Select")}, {Pad::square, TR("Reset")},
                                            {Pad::circle, TR("Categories")}, {Pad::updown, TR("Navigate")}};
        if (column.entered())
            draw_hint_bar(c, kOptions, "Cafe Nocturne  /  Game settings");
        else
            draw_hint_bar(c, kColumn, "Cafe Nocturne  /  Game settings");
    }
};

void category_sheet(Shooter &s)
{
    GameSettingsPage page;
    const auto run = [&](int frames)
    {
        for (int i = 0; i < frames; ++i)
        {
            page.update(kFrame);
            s.draw([&](Canvas &c) { page.paint(c, ""); });
        }
    };
    run(30);
    s.shoot("components-category", [&](Canvas &c) { page.paint(c, "CategoryColumn: focus in the column"); });
    page.column.move(1);
    run(3);
    s.shoot("components-category-move-mid",
            [&](Canvas &c) { page.paint(c, "Down: highlight 3 frames into its snap"); });
    run(20);
    page.column.move(-1);
    run(20);
    page.column.enter();
    const int marks[] = {4, 8, 12};
    int done = 0;
    for (int f = 1; f <= 30; ++f)
    {
        run(1);
        if (done < 3 && f == marks[done])
        {
            char name[64], note[96];
            std::snprintf(name, sizeof name, "components-category-enter-f%02d", f);
            std::snprintf(note, sizeof note, "Cross: column sliding away, frame %d (%.0f ms)", f, f * 1000.0f / 60.0f);
            s.shoot(name, [&](Canvas &c) { page.paint(c, note); });
            ++done;
        }
    }
    s.shoot("components-category-entered",
            [&](Canvas &c) { page.paint(c, "Entered: options take the width"); });
    page.column.back();
    run(8);
    s.shoot("components-category-back-f08", [&](Canvas &c) { page.paint(c, "Circle: column sliding back, frame 8"); });
    run(30);
    s.shoot("components-category-back", [&](Canvas &c) { page.paint(c, "Back: focus where it was"); });
}

void dialog_sheet(Shooter &s, const std::vector<Game> &games)
{
    static const DialogRow kVersions[] = {
        {"Update 1.2.0 + Course pack", "1 mod  /  Shared save data", "Last played"},
        {"Update 1.2.0", "No mods  /  Shared save data"},
        {"Original 1.0.0", "No update, no mods  /  Shared save data"},
        {"Speedrun 1.0.3", "", "", false, "Update 1.0.3 not found"},
        {"Online fixes", "Update 1.2.0, 2 mods  /  Own save data"},
        {"Practice", "Update 1.1.0  /  Own save data"},
    };
    static const DialogRow kConfirm[] = {{"Remove", "The version's own save data stays on the console"},
                                         {"Cancel", "Keep it"}};
    static constexpr Hint kHints[] = {{Pad::cross, TR("Start")}, {Pad::circle, TR("Cancel")}};
    static constexpr Hint kConfirmHints[] = {{Pad::cross, TR("Select")}, {Pad::circle, TR("Cancel")}};
    ListDialog picker, confirm;
    const std::string cover = games.size() > 7 ? games[7].cover : games.front().cover;
    const auto paint = [&](Canvas &c, ListDialog &dialog, const char *note)
    {
        dim_backdrop(c, 0.45f);
        page_bar(c, 1);
        ui::cover(c, cover, {120.0f, 220.0f, 420.0f, 420.0f}, 16.0f, 0.6f);
        text(c, "Sky Shepherds", 600.0f, 300.0f, 48.0f, th().title);
        caption(c, note, 1100.0f, 40.0f);
        if (&dialog == &picker)
            dialog.draw(c, "Choose a version", "Sky Shepherds has 6 ways to start", kVersions, kHints);
        else
            dialog.draw(c, "Remove this version?", "Online fixes", kConfirm, kConfirmHints);
    };
    const auto run = [&](ListDialog &dialog, int frames, const char *note)
    {
        for (int i = 0; i < frames; ++i)
        {
            dialog.update(kFrame);
            s.draw([&](Canvas &c) { paint(c, dialog, note); });
        }
    };
    picker.open(6, 0);
    run(picker, 5, "");
    s.shoot("components-dialog-rise-f05", [&](Canvas &c) { paint(c, picker, "ListDialog rising, frame 5"); });
    run(picker, 30, "");
    s.shoot("components-dialog", [&](Canvas &c) { paint(c, picker, "ListDialog: tag, disabled row with reason"); });
    for (int i = 0; i < 3; ++i)
    {
        picker.move(1);
        run(picker, 2, "");
    }
    run(picker, 30, "");
    s.shoot("components-dialog-disabled",
            [&](Canvas &c) { paint(c, picker, "Focus on a disabled row: Cross is refused (error cue)"); });
    confirm.open(2, 1);
    run(confirm, 30, "");
    s.shoot("components-dialog-confirm", [&](Canvas &c) { paint(c, confirm, "ListDialog as a confirmation"); });
}

// ---------------------------------------------------------------- motion

// One curve: positions 0..1 of a highlight at each 60 Hz frame after a press.
std::vector<float> trace(bool legacy, float distance, int frames)
{
    motion_spec::legacy_spring() = legacy;
    FocusMotion m;
    m.snap(0.0f);
    m.to(distance);
    std::vector<float> out;
    for (int f = 0; f <= frames; ++f)
    {
        out.push_back(m.value() / distance);
        m.update(kFrame);
    }
    motion_spec::legacy_spring() = false;
    return out;
}

void motion_sheet(Shooter &s)
{
    constexpr int kFrames = 24; // 400 ms
    const std::vector<float> spring = trace(true, 96.0f, kFrames);
    const std::vector<float> snap = trace(false, 96.0f, kFrames);
    const std::vector<float> snap_far = trace(false, 700.0f, kFrames);
    s.shoot("ui2_motion_curves", [&](Canvas &c)
            {
                c.list.rounded_rect({0, 0, 1920, 1080}, 0.0f, th().base);
                text(c, "Focus motion: position after a press, one dot per 60 Hz frame", 120.0f, 100.0f, 36.0f,
                     th().title);
                const Rect plot{160.0f, 180.0f, 1100.0f, 560.0f};
                c.list.bordered_rect(plot, 0.0f, kWhite.with_alpha(0.0f), 1.0f, th().rule);
                for (int f = 0; f <= kFrames; f += 3)
                {
                    const float x = plot.x + plot.w * static_cast<float>(f) / kFrames;
                    c.list.line(x, plot.y, x, plot.y + plot.h, 1.0f, th().rule.with_alpha(0.5f));
                    char label[16];
                    std::snprintf(label, sizeof label, "%d ms", static_cast<int>(f * 1000.0f / 60.0f + 0.5f));
                    text(c, label, x, plot.y + plot.h + 34.0f, 20.0f, th().muted, Align::center);
                }
                for (float level : {0.5f, 0.9f, 1.0f})
                {
                    const float y = plot.y + plot.h * (1.0f - level);
                    c.list.line(plot.x, y, plot.x + plot.w, y, 1.0f, th().rule.with_alpha(0.7f));
                    char label[16];
                    std::snprintf(label, sizeof label, "%d %%", static_cast<int>(level * 100.0f));
                    text(c, label, plot.x - 12.0f, y + 7.0f, 20.0f, th().muted, Align::right);
                }
                const auto curve = [&](const std::vector<float> &v, Color color)
                {
                    for (std::size_t f = 0; f < v.size(); ++f)
                    {
                        const float x = plot.x + plot.w * static_cast<float>(f) / kFrames;
                        const float y = plot.y + plot.h * (1.0f - v[f]);
                        if (f > 0)
                        {
                            const float px = plot.x + plot.w * static_cast<float>(f - 1) / kFrames;
                            const float py = plot.y + plot.h * (1.0f - v[f - 1]);
                            c.list.line(px, py, x, y, 3.0f, color.with_alpha(0.6f));
                        }
                        c.list.circle(x, y, 6.0f, color);
                    }
                };
                curve(spring, Color::rgb(0x8a8f99)); // theme: fixed
                curve(snap, th().accent);
                curve(snap_far, Color::rgb(0x5bc98c)); // theme: fixed
                const float lx = 1320.0f;
                const auto legend = [&](float y, Color color, const char *title, const char *detail)
                {
                    c.list.circle(lx + 8.0f, y - 8.0f, 8.0f, color);
                    text(c, title, lx + 32.0f, y, 26.0f, th().title);
                    text(c, detail, lx + 32.0f, y + 34.0f, 20.0f, th().muted);
                };
                legend(220.0f, Color::rgb(0x8a8f99), "Before: spring (omega 20)", // theme: fixed
                       "starts slowly, 59% at 100 ms, 96% at 250 ms");
                legend(330.0f, th().accent, "After: snap, ease-out quint",
                       "125 ms for a row (96 px): half way after 1 frame");
                legend(440.0f, Color::rgb(0x5bc98c), "After: a long jump (700 px)", // theme: fixed
                       "160 ms: a wrap or a far tile");
                text_block(c,
                           "The snap leaves on the first frame and lands within 8 to 10 frames, with no "
                           "overshoot. The old spring has no speed on its first frames (it reads as a float) "
                           "and a long tail (it reads as a drift).",
                           lx, 600.0f, 22.0f, 32.0f, th().body, 480.0f, 6);
                // Onion skins: the highlight's outline at every frame of the first 200 ms, both motions.
                const auto onion = [&](float y, bool legacy, const char *label)
                {
                    text(c, label, 120.0f, y + 44.0f, 22.0f, th().muted);
                    const std::vector<float> v = trace(legacy, 600.0f, 12);
                    for (std::size_t f = 0; f < v.size(); ++f)
                    {
                        const float x = 420.0f + 1100.0f * v[f];
                        const float a = 0.25f + 0.75f * static_cast<float>(f) / 12.0f;
                        c.list.bordered_rect({x, y, 200.0f, 64.0f}, 12.0f, kWhite.with_alpha(0.0f), 2.0f,
                                             kWhite.with_alpha(a * 0.8f));
                    }
                };
                onion(840.0f, true, "Before, 12 frames");
                onion(940.0f, false, "After, 12 frames");
            });
}

// ---------------------------------------------------------------- Home concepts

struct HomeData
{
    std::vector<Game> games;
    int focused = 0;
};

// Whether a game's background is the blurred copy of its cover (no wide art of its own).
bool blurred_art(const Game &game)
{
    return game.background.find("/blur-") != std::string::npos;
}

// The focused game's wide art (Game::background: 16:9, the screen's shape) over the whole screen,
// faded in as it loads and darkened toward the text. A game without art has the blurred copy of
// its cover there instead (pe::gfx::blurred_backdrop): no zoomed-in, pixelated cover.
void art_backdrop(Canvas &c, const Game &game, float left_dark = 0.94f)
{
    c.list.rounded_rect({0, 0, 1920, 1080}, 0.0f, th().base);
    const Cover image = c.textures.background(game.background);
    if (image.texture != 0)
        c.list.image(image.texture, {0.0f, 0.0f, 1920.0f, 1080.0f}, {0.0f, 0.0f, 1.0f, 1.0f},
                     kWhite.with_alpha(std::clamp(image.age / 0.25f, 0.0f, 1.0f)));
    const Color base = th().base;
    c.list.hgradient_rect({0, 0, 1920, 1080}, 0.0f, base.with_alpha(left_dark), base.with_alpha(0.25f));
    c.list.gradient_rect({0, 0, 1920, 260}, 0.0f, base.with_alpha(0.75f), base.with_alpha(0.0f));
    c.list.gradient_rect({0, 640, 1920, 440}, 0.0f, base.with_alpha(0.0f), base.with_alpha(0.92f));
}

// A Play / Game settings pair; `focus` 0 Play, 1 settings, -1 neither (the focus is elsewhere).
void hero_buttons(Canvas &c, float x, float y, int focus, FocusHighlight &hl)
{
    const Rect play{x, y, 240.0f, 72.0f};
    const Rect settings{x + 264.0f, y, 288.0f, 72.0f};
    plate_rest(c, primary_plate(), play);
    plate_rest(c, button_plate(), settings);
    if (focus >= 0)
    {
        hl.to(focus == 0 ? play : settings, 12.0f);
        hl.draw_fill(c, focus == 0 ? primary_plate() : button_plate());
    }
    text(c, "Play", play.x + play.w * 0.5f, baseline(play.y, play.h, th().size_text), th().size_text, th().text,
         Align::center);
    text(c, "Game settings", settings.x + settings.w * 0.5f, baseline(settings.y, settings.h, th().size_text),
         th().size_text, th().text, Align::center);
    if (focus >= 0)
        hl.draw_ring(c, button_plate());
}

// Small status icons and the clock at the top right.
void status_row(Canvas &c, float cy)
{
    for (int p = 0; p < 2; ++p)
        controller_icon(c, {1560.0f + 52.0f * static_cast<float>(p), cy - 15.0f, 44.0f, 31.0f}, 1.0f);
    text(c, "21:47", 1800.0f, cy + 10.0f, th().size_clock, th().text, Align::right);
}

void top_tabs(Canvas &c, float cy, int page)
{
    const char *names[] = {"Home", "Library", "Settings"};
    float x = 120.0f;
    if (c.textures.brand() != 0)
    {
        c.list.rounded_image(c.textures.brand(), {x, cy - 22.0f, 44.0f, 44.0f}, {0, 0, 1, 1}, 10.0f, kWhite);
        x += 72.0f;
    }
    for (int i = 0; i < 3; ++i)
    {
        text(c, names[i], x, cy + 10.0f, 28.0f, i == page ? th().title : th().muted);
        const float w = text_width(c, names[i], 28.0f);
        if (i == page)
            c.list.rounded_rect({x, cy + 26.0f, w, 3.0f}, 1.5f, th().text);
        x += w + 36.0f;
    }
}

const char *kSummaries[] = {"Docked  /  Update 1.2.0  /  2 of 3 mods on  /  Spanish",
                            "Handheld  /  No update  /  No mods  /  English",
                            "Docked  /  Update 3.0.1  /  Follows Settings",
                            "Docked  /  Update 1.0.2  /  1 mod on",
                            "Handheld  /  Follows Settings",
                            "Docked  /  Version: Online fixes"};

// A: tiles along the top (PS5 home), the focused one larger with its name beside it; the game's
// art fills the screen; title, a one-line summary and Play / Game settings at the lower left.
void concept_a(Canvas &c, const HomeData &d, FocusHighlight &tile_hl, FocusHighlight &button_hl, int button_focus,
               bool tiles_focused)
{
    const Game &game = d.games[static_cast<std::size_t>(d.focused)];
    art_backdrop(c, game);
    top_tabs(c, 72.0f, 0);
    status_row(c, 72.0f);
    // The shelf.
    const float y = 152.0f;
    const float small = 128.0f, big = 192.0f, gap = 20.0f;
    float x = 120.0f;
    Rect focused_rect{};
    for (int i = 0; i < 8 && i < static_cast<int>(d.games.size()); ++i)
    {
        const bool lit = i == d.focused;
        const float size = lit ? big : small;
        const Rect r{x, y, size, size};
        ui::cover(c, d.games[static_cast<std::size_t>(i)].cover, r, tok::kRadiusCard, lit ? 0.8f : 0.3f);
        if (lit)
        {
            focused_rect = r;
            text_fit(c, d.games[static_cast<std::size_t>(i)].name, r.x + r.w + 24.0f, y + big - 20.0f,
                     th().size_text, th().title, 360.0f);
            x += size + 24.0f + std::min(360.0f, text_width(c, d.games[static_cast<std::size_t>(i)].name,
                                                            th().size_text)) + gap + 8.0f;
        }
        else
            x += size + gap;
    }
    // The way to everything else, at the end of the shelf.
    const Rect all{x, y, small, small};
    c.list.bordered_rect(all, tok::kRadiusCard, th().row.with_alpha(0.7f), 1.0f, th().row_edge);
    for (int r = 0; r < 2; ++r)
        for (int q = 0; q < 2; ++q)
            c.list.rounded_rect({all.x + 38.0f + 30.0f * q, all.y + 30.0f + 30.0f * r, 22.0f, 22.0f}, 5.0f,
                                th().body);
    text(c, "Library", all.x + all.w * 0.5f, all.y + all.h - 14.0f, 20.0f, th().muted, Align::center);
    if (tiles_focused)
    {
        tile_hl.to(focused_rect, tok::kRadiusCard);
        Plate style = tile_plate();
        tile_hl.draw_ring(c, style);
    }
    // The game.
    text_block(c, game.name, 120.0f, 640.0f, 72.0f, 84.0f, th().title, 1100.0f, 2);
    text(c, kSummaries[d.focused % 6], 120.0f, 700.0f, th().size_text, th().body);
    text(c, "Played 2 hours ago", 120.0f, 742.0f, th().size_small, th().muted);
    hero_buttons(c, 120.0f, 790.0f, tiles_focused ? -1 : button_focus, button_hl);
    static constexpr Hint kHints[] = {{Pad::cross, TR("Play")}, {Pad::triangle, TR("Game settings")},
                                      {Pad::options, TR("More")}};
    draw_hints(c, kHints, 3, 120.0f, 1000.0f, th().muted);
}

// B: the shelf at the bottom; the game's title, summary and buttons sit high on its art.
void concept_b(Canvas &c, const HomeData &d, FocusHighlight &tile_hl, FocusHighlight &button_hl)
{
    const Game &game = d.games[static_cast<std::size_t>(d.focused)];
    art_backdrop(c, game, 0.90f);
    c.list.gradient_rect({0, 560, 1920, 520}, 0.0f, th().base.with_alpha(0.0f), th().base.with_alpha(0.96f));
    top_tabs(c, 72.0f, 0);
    status_row(c, 72.0f);
    text(c, "Continue", 120.0f, 236.0f, th().size_small, th().muted);
    text_block(c, game.name, 120.0f, 316.0f, 72.0f, 84.0f, th().title, 1100.0f, 2);
    text(c, kSummaries[d.focused % 6], 120.0f, 376.0f, th().size_text, th().body);
    hero_buttons(c, 120.0f, 424.0f, 0, button_hl);
    // The shelf: equal tiles, the focused one lifted and ringed (no size change: calmer).
    text(c, "Recently played", 120.0f, 700.0f, th().size_small, th().muted);
    const float size = 176.0f, gap = 24.0f, y = 728.0f;
    for (int i = 0; i < 8 && i < static_cast<int>(d.games.size()); ++i)
    {
        const Rect r{120.0f + (size + gap) * static_cast<float>(i), y, size, size};
        ui::cover(c, d.games[static_cast<std::size_t>(i)].cover, r, tok::kRadiusCard, 0.4f);
    }
    (void)tile_hl;
    static constexpr Hint kHints[] = {{Pad::cross, TR("Play")}, {Pad::triangle, TR("Game settings")},
                                      {Pad::dpad, TR("Navigate")}};
    draw_hints(c, kHints, 3, 120.0f, 1004.0f, th().muted);
}

// C: one wide card for the focused game, the others as small squares after it; the summary and
// Play / Game settings under it; the game's clean wide picture (Game::background) behind all.
// The card shows the game's key art (Game::card) whole, in its own shape (a banner is 16:9 or
// 2:1): its logo is never cut, and no name is written over it (the logo is the name). A game
// without key art shows the middle of its cover there, with its name. `focus`: 0 the card (the
// ring is on it), 1 Play, 2 Game settings (the ring is on the button; the card then only looks
// chosen: lifted, with an accent line under it). One thing looks focused at a time.
void concept_c(Canvas &c, const HomeData &d, FocusHighlight &tile_hl, FocusHighlight &button_hl, int focus = 0)
{
    const Game &game = d.games[static_cast<std::size_t>(d.focused)];
    art_backdrop(c, game, 0.92f);
    c.list.gradient_rect({0, 560, 1920, 520}, 0.0f, th().base.with_alpha(0.0f), th().base.with_alpha(0.9f));
    top_tabs(c, 72.0f, 0);
    status_row(c, 72.0f);
    const Cover key_art = c.textures.background(game.card);
    const bool has_card = key_art.texture != 0;
    // The card's shape is the art's: 405 high, as wide as the art makes it.
    const float height = 405.0f;
    const float aspect = has_card && key_art.aspect > 0.0f ? std::clamp(key_art.aspect, 1.3f, 2.4f) : 16.0f / 9.0f;
    const bool chosen = focus != 0;
    const float lift = chosen ? -6.0f : 0.0f;
    const Rect card{120.0f, 176.0f + lift, height * aspect, height};
    c.list.shadow({card.x + 6, card.y + 18, card.w - 12, card.h - 6}, 20.0f, chosen ? 44.0f : 36.0f,
                  kBlack.with_alpha(chosen ? 0.6f : 0.5f));
    if (has_card)
        c.list.rounded_image(key_art.texture, card, {0.0f, 0.0f, 1.0f, 1.0f}, tok::kRadiusPanel,
                             kWhite.with_alpha(std::clamp(key_art.age / 0.25f, 0.0f, 1.0f)));
    else
    {
        // No key art: the blurred background filling the card, the square cover whole at its left
        // (never stretched past its 256 pixels), and the name beside it.
        const Cover wash = c.textures.background(game.background);
        if (wash.texture != 0)
            c.list.rounded_image(wash.texture, card, {0.0f, 0.0f, 1.0f, 1.0f}, tok::kRadiusPanel, kWhite);
        else
            c.list.rounded_rect(card, tok::kRadiusPanel, th().row);
        const float side = card.h - 64.0f;
        ui::cover(c, game.cover, {card.x + 32.0f, card.y + 32.0f, side, side}, tok::kRadiusCard, 0.6f);
        text_block(c, game.name, card.x + side + 64.0f, card.y + card.h * 0.5f, 44.0f, 52.0f, th().title,
                   card.w - side - 96.0f, 3);
    }
    if (focus == 0)
    {
        tile_hl.to(card, tok::kRadiusPanel);
        tile_hl.draw_ring(c, tile_plate());
    }
    else
        c.list.rounded_rect({card.x + card.w * 0.5f - 48.0f, 176.0f + height + 14.0f, 96.0f, 6.0f}, 3.0f, th().accent);
    const float size = 150.0f, gap = 20.0f;
    for (int i = 1; i < 6 && i < static_cast<int>(d.games.size()); ++i)
    {
        const Rect r{card.x + card.w + 28.0f + (size + gap) * static_cast<float>(i - 1), 176.0f + height - size, size,
                     size};
        ui::cover(c, d.games[static_cast<std::size_t>((d.focused + i) % d.games.size())].cover, r, tok::kRadiusCard,
                  0.3f);
    }
    // The name over the summary only when the card cannot show it (a cover without key art says it
    // on the card already: the line stays for the reader of the summary alone).
    float y = 652.0f;
    if (has_card)
    {
        text_fit(c, game.name, 120.0f, y, th().size_text, th().title, 1100.0f);
        y += 42.0f;
    }
    text(c, kSummaries[d.focused % 6], 120.0f, y, th().size_text, th().body);
    text(c, "Played 2 hours ago  /  12 h in total", 120.0f, y + 40.0f, th().size_small, th().muted);
    hero_buttons(c, 120.0f, y + 82.0f, focus == 0 ? -1 : focus - 1, button_hl);
    static constexpr Hint kHints[] = {{Pad::cross, TR("Play")}, {Pad::triangle, TR("Game settings")},
                                      {Pad::dpad, TR("Navigate")}};
    draw_hints(c, kHints, 3, 120.0f, 1004.0f, th().muted);
}

// A row of game tiles (150 px squares of each game's key art, as Home's row) on the dark backdrop,
// the highlight on tile `focused` (Lift). Each tile's art is the middle of its key art.
void glint_tiles(Canvas &c, const std::vector<Game> &games, FocusHighlight &hl, int focused)
{
    c.list.rounded_rect({0, 0, 1920, 1080}, 0.0f, th().base);
    const float size = 150.0f, gap = 20.0f;
    for (int i = 0; i < static_cast<int>(games.size()) && i < 6; ++i)
    {
        const Rect r{120.0f + (size + gap) * static_cast<float>(i), 120.0f, size, size};
        const Game &game = games[static_cast<std::size_t>(i)];
        const Cover art = c.textures.background(game.card);
        if (i == focused)
            hl.draw_fill(c, tile_plate());
        if (art.texture != 0 && art.aspect > 0.0f)
        {
            const float u = 0.5f / art.aspect; // a square from the middle
            const Rect uv{0.5f - u, 0.0f, 2.0f * u, 1.0f};
            c.list.rounded_image(art.texture, r, uv, tok::kRadiusCard, kWhite);
        }
        else
            ui::cover(c, game.cover, r, tok::kRadiusCard);
        if (i == focused)
        {
            hl.to(r, tok::kRadiusCard, i);
            hl.draw_ring(c, tile_plate(), 1.0f, true);
        }
    }
}

} // namespace

// PE_SHOTS=glint_tile: the glint on a focused tile (Lift), off (before) and the ring and light (after), over bright
// art (tile 1) and dark art (tile 0): the focus lands, then 1.5 s at 30 pictures a second. Named
// gt-<tag>-tile<n>-fNNN (frames at 60 a second since the focus landed).
bool glint_tile_pictures(PreviewTarget &target)
{
    Shooter s(target);
    std::vector<Game> games;
    for (const Game &game : target.services.games())
        if (!game.card.empty() && !game.remote)
            games.push_back(game);
    // Kart Carnival (bright) at 1, Starfall a 3D platform game (dark) at 0, as Home's row has them.
    std::stable_sort(games.begin(), games.end(), [](const Game &a, const Game &b)
                     { return (a.name == "Starfall Odyssey" ? 0 : a.name == "Kart Carnival Deluxe" ? 1 : 2) <
                              (b.name == "Starfall Odyssey" ? 0 : b.name == "Kart Carnival Deluxe" ? 1 : 2); });
    s.preload(games);
    motion_spec::set_style(FocusStyle::lift);
    for (int pass = 0; pass < 30; ++pass)
    {
        s.draw([&](Canvas &c) { for (const Game &g : games) c.textures.background(g.card); });
        s.t.textures.pump(0.5f, 64);
    }
    for (const bool on : {false, true})
    {
        motion_spec::focus_glint() = on ? motion_spec::FocusGlint::ring_light : motion_spec::FocusGlint::off;
        for (const int focused : {1, 0})
        {
            FocusHighlight hl;
            hl.reset();
            motion_spec::focus_moved();
            for (int f = 0; f <= 90; ++f)
            {
                motion_spec::tick(kFrame);
                hl.update(kFrame);
                s.t.textures.pump(kFrame, 8);
                if (f % 2 == 0)
                {
                    char name[64];
                    std::snprintf(name, sizeof name, "gt-%s-tile%d-f%03d", on ? "after" : "before", focused, f);
                    s.shoot(name, [&](Canvas &c) { glint_tiles(c, games, hl, focused); });
                }
                else
                    s.draw([&](Canvas &c) { glint_tiles(c, games, hl, focused); });
            }
        }
    }
    motion_spec::focus_glint() = motion_spec::FocusGlint::ring_light;
    return s.ok;
}

bool components_pictures(PreviewTarget &target)
{
    Shooter s(target);
    const std::vector<Game> games = target.services.games();
    s.preload(games);
    rows_sheet(s);
    cards_sheet(s);
    category_sheet(s);
    dialog_sheet(s, games);
    return s.ok;
}

bool motion_pictures(PreviewTarget &target)
{
    Shooter s(target);
    motion_sheet(s);
    return s.ok;
}

bool home_concept_pictures(PreviewTarget &target)
{
    Shooter s(target);
    HomeData d;
    for (const Game &game : target.services.games())
        if (!game.cover.empty() && !game.remote)
            d.games.push_back(game);
    // The last played first, as Home orders them.
    s.preload(d.games);
    FocusHighlight a, b;
    const auto settle = [&](const std::function<void(Canvas &)> &paint)
    {
        for (int i = 0; i < 30; ++i)
        {
            a.update(kFrame);
            b.update(kFrame);
            s.draw(paint);
            // Backgrounds load as they are first drawn (one a frame) and fade in.
            s.t.textures.pump(kFrame, 8);
        }
    };
    d.focused = 0;
    settle([&](Canvas &c) { concept_a(c, d, a, b, 0, true); });
    s.shoot("home-concept-a", [&](Canvas &c) { concept_a(c, d, a, b, 0, true); });
    d.focused = 2;
    settle([&](Canvas &c) { concept_a(c, d, a, b, 0, true); });
    s.shoot("home-concept-a2", [&](Canvas &c) { concept_a(c, d, a, b, 0, true); });
    // A game without wide art: its blurred cover behind it.
    for (std::size_t i = 0; i < d.games.size(); ++i)
        if (blurred_art(d.games[i]))
        {
            d.focused = static_cast<int>(i);
            settle([&](Canvas &c) { concept_a(c, d, a, b, 0, true); });
            s.shoot("home-concept-a3-no-art", [&](Canvas &c) { concept_a(c, d, a, b, 0, true); });
            break;
        }
    d.focused = 0;
    a.reset();
    b.reset();
    settle([&](Canvas &c) { concept_b(c, d, a, b); });
    s.shoot("home-concept-b", [&](Canvas &c) { concept_b(c, d, a, b); });
    // C: the card focused; then Play focused (the card only chosen); then a game without key art.
    const auto shoot_c = [&](const char *name, int game, int focus)
    {
        a.reset();
        b.reset();
        d.focused = game;
        settle([&](Canvas &c) { concept_c(c, d, a, b, focus); });
        s.shoot(name, [&](Canvas &c) { concept_c(c, d, a, b, focus); });
    };
    int keyed = 0, plain = -1;
    for (std::size_t i = 0; i < d.games.size(); ++i)
    {
        if (d.games[i].card.empty() && plain < 0)
            plain = static_cast<int>(i);
        if (!d.games[i].card.empty() && d.games[static_cast<std::size_t>(keyed)].card.empty())
            keyed = static_cast<int>(i);
    }
    shoot_c("home-concept-c", keyed, 0);
    shoot_c("home-concept-c-play", keyed, 1);
    // The next two games with key art (the samples have both shapes: 2:1 and 16:9).
    int more = 0;
    for (std::size_t i = static_cast<std::size_t>(keyed) + 1; i < d.games.size() && more < 2; ++i)
        if (!d.games[i].card.empty())
            shoot_c(more++ == 0 ? "home-concept-c2" : "home-concept-c3", static_cast<int>(i), 0);
    if (plain >= 0)
        shoot_c("home-concept-c-no-key-art", plain, 1);
    return s.ok;
}

} // namespace pe::host
