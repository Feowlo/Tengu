// EglantinePS5 - Launcher preview on a PC: draws the real screens to PNG files.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// usage: pe_preview <ui assets dir> <output dir> [width height]
//        pe_preview <ui assets dir> <output dir> --tour [width height]   (raw RGBA frames on stdout)
// Renders with the launcher's own draw list, shaders and font through Mesa's
// surfaceless EGL (llvmpipe), with sample data in place of the console.

#include "components_preview.hpp"
#include "fake_services.hpp"
#include "layout_check.hpp"
#include "menu_overlay.h"
#include "menu_power.h"
#include "spacing_check.hpp"
#include "pe/core/file.hpp"
#include "pe/gfx/figure_file.hpp"
#include "pe/gfx/figure_trial.hpp"
#include "pe/gfx/gl_batch.hpp"
#include "pe/gfx/gl_program.hpp"
#include "pe/gfx/kept_screen.hpp"
#include "pe/gfx/system_fonts.hpp"
#include "pe/ui/achievement_card.hpp"
#include "pe/ui/launcher.hpp"
#include "pe/ui/characters.hpp"
#include "pe/ui/home_layout.hpp"
#include "pe/ui/look_dark.hpp"
#include "pe/ui/look_style.hpp"
#include "pe/ui/motion.hpp"
#include "pe/ui/user_page.hpp"

#include <array>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/glcorearb.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using pe::ui::Key;

// The layout check (layout_check.hpp) over every picture: what it found, screen by screen, goes
// to layout-report.txt in the output folder and a count to stderr. Pictures taken in the middle
// of an animation (a screen sliding in, the launch) are not checked.
struct LayoutTally
{
    std::FILE *report = nullptr;
    int screens = 0;
    int screens_with_issues = 0;
    int issues = 0;
};
LayoutTally layout_tally;
bool in_motion(const char *name)
{
    static constexpr const char *kMoving[] = {"00-arriving", "05-opening-library", "81-update-notes-opening",
                                              "59-update-notice-gone", "N3-page-sliding-to-library",
                                              "N4-page-sliding-to-settings", "N5-page-sliding-back-home",
                                              "N6-page-sliding-to-game-files"};
    for (const char *moving : kMoving)
        if (std::strcmp(name, moving) == 0)
            return true;
    // The focus pictures' frames taken while the highlight moves (PE_SHOTS=focus).
    // The focus styles' frames (PE_SHOTS=focus_styles) likewise.
    return std::strstr(name, "-mid") != nullptr || std::strncmp(name, "fs-", 3) == 0 ||
           std::strncmp(name, "strip-", 6) == 0 ||
           std::strncmp(name, "mv-", 3) == 0 || std::strncmp(name, "ln-", 3) == 0 || std::strncmp(name, "gp-", 3) == 0;
}

bool open_context()
{
    auto get_platform_display = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    EGLDisplay display =
        get_platform_display != nullptr ?
            get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr) :
            eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0;
    EGLint minor = 0;
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, &major, &minor) ||
        !eglBindAPI(EGL_OPENGL_API))
        return false;
    const EGLint attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
                                 EGL_CONTEXT_OPENGL_PROFILE_MASK,
                                 EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    EGLContext context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    return context != EGL_NO_CONTEXT &&
           eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
}

std::string last_shot; // the name of the picture made last

struct Stage
{
    pe::host::FakeServices &services;
    pe::ui::Textures &textures;
    pe::ui::Fonts fonts;
    pe::gfx::GlBatch &batch;
    int width;
    int height;
    std::string output;
    std::string art; // the ui folder
    std::unique_ptr<pe::ui::Launcher> launcher;
    pe::gfx::DrawList list;
    std::vector<unsigned char> pixels;
    bool tour = false;
    bool ok = true;
    std::vector<pe::audio::CueEvent> heard;
    bool every_frame = false; // draw each frame, as the console does (motion that follows what was drawn)

    void restart(bool first_start = false)
    {
        launcher = std::make_unique<pe::ui::Launcher>(services, textures, fonts, first_start);
    }
    bool dry = false; // PE_DRY=1: the walk and its checks, nothing rendered or written
    void frame()
    {
        if (dry)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        launcher->update(1.0f / 60.0f);
        for (const pe::audio::CueEvent &cue : launcher->take_cues())
            heard.push_back(cue);
        if (tour)
            emit();
        else if (every_frame)
            render();
    }
    void wait(float seconds)
    {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f + 0.5f); ++i)
            frame();
    }
    void press(std::initializer_list<Key> keys, float pause = 0.0f)
    {
        for (Key key : keys)
        {
            launcher->press(key);
            frame();
            if (pause > 0.0f)
                wait(pause);
        }
    }
    void render()
    {
        list.clear();
        list.record_text(true);
        launcher->draw(list);
        batch.sync_font_texture(fonts.texture, *fonts.font);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        batch.draw(list, pe::gfx::fit_viewport(width, height), width, height);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    }
    // One frame of the tour, top row first, to stdout.
    void emit()
    {
        render();
        const std::size_t stride = static_cast<std::size_t>(width) * 4;
        for (int y = height - 1; y >= 0; --y)
            std::fwrite(pixels.data() + static_cast<std::size_t>(y) * stride, 1, stride, stdout);
    }
    // The walk names pages and rows in English; what the launcher shows is in its language (PE_LANG).
    // "game/Console mode": each part by itself.
    static std::string local(std::string_view name)
    {
        const std::size_t slash = name.find('/');
        const auto one = [](std::string_view part) { return std::string{pe::tr(std::string{part}.c_str())}; };
        return slash == std::string_view::npos ? one(name) : one(name.substr(0, slash)) + "/" + local(name.substr(slash + 1));
    }
    // Fails the run when another screen or dialog is open than what follows is about
    // (Launcher::showing), so that the walk cannot go stale unnoticed.
    void expect(std::string_view where, const char *what)
    {
        const std::string now = launcher->showing();
        if (now != local(where))
        {
            std::fprintf(stderr, "error: %s: expected %.*s, the launcher shows %s\n", what,
                         static_cast<int>(where.size()), where.data(), now.c_str());
            ok = false;
        }
    }
    // Along the page bar to a page by its name (as Launcher::showing names it), from whichever page is open.
    void page(std::string_view name, float pause = 0.0f)
    {
        static constexpr std::string_view kBar[] = {"home", "library", "achievements", "settings", "credits", "about"};
        const auto at = [](std::string_view which) {
            return static_cast<int>(std::find(std::begin(kBar), std::end(kBar), which) - std::begin(kBar));
        };
        const auto here = [this] {
            const std::string now = launcher->showing();
            return now.substr(0, now.find('/'));
        };
        const int from = at(here()), to = at(name);
        for (int i = from; i < to; ++i)
            press({Key::r1}, pause);
        for (int i = from; i > to; --i)
            press({Key::l1}, pause);
        if (here() != name)
        {
            std::fprintf(stderr, "error: page: expected %.*s, the launcher shows %s\n",
                         static_cast<int>(name.size()), name.data(), launcher->showing().c_str());
            ok = false;
        }
    }
    // One press, and the page as it is then (its rows are built as it is drawn).
    void step(Key key)
    {
        launcher->press(key);
        frame();
        list.clear();
        launcher->draw(list);
    }
    // The page as it is now: its rows and categories are built as it is drawn.
    void look()
    {
        list.clear();
        launcher->draw(list);
    }
    // The category of Settings or of a game's settings, chosen in its column by name.
    void category(const std::string &where)
    {
        look();
        for (int i = 0; i < 3 && !launcher->focused().empty(); ++i)
            step(Key::circle);
        for (int i = 0; i < 20 && launcher->showing() != local(where); ++i)
            step(Key::down);
        for (int i = 0; i < 20 && launcher->showing() != local(where); ++i)
            step(Key::up);
        expect(where, "category");
    }
    // Into that category, and to the row of that name (under "Advanced options" if it is there).
    void row(const std::string &where, const std::string &label)
    {
        category(where);
        step(Key::cross);
        // Down the list until the row, unfolding "Advanced options" on the way if asked.
        const auto seek = [this, &label](bool unfold) {
            for (int i = 0; i < 40 && launcher->focused() != local(label); ++i)
            {
                if (unfold && launcher->focused() == local("Advanced options"))
                {
                    step(Key::cross);
                    unfold = false;
                }
                step(Key::down);
            }
            return launcher->focused() == local(label);
        };
        // A page with tabs: each in turn, from the first. Back and in again is its first row.
        for (int i = 0; i < 3; ++i)
            step(Key::l2);
        for (int tab = 0; tab < 4 && !seek(false); ++tab)
        {
            step(Key::circle);
            step(Key::cross);
            if (seek(true))
                break;
            step(Key::r2);
        }
        if (launcher->focused() != local(label))
        {
            std::fprintf(stderr, "error: %s has no row \"%s\"; seen:", where.c_str(), label.c_str());
            step(Key::circle);
            step(Key::cross);
            for (int i = 0; i < 12; ++i, step(Key::down))
                std::fprintf(stderr, " [%s]", launcher->focused().c_str());
            std::fprintf(stderr, " in %s\n", launcher->showing().c_str());
            ok = false;
        }
    }
    // That row's choice moved by `by` in its dialog (cards take Left/Right, a list Up/Down).
    void choose(const std::string &where, const std::string &label, int by)
    {
        row(where, label);
        press({Key::cross});
        wait(0.5f);
        for (int i = 0; i < std::abs(by); ++i)
            press({by > 0 ? Key::right : Key::left, by > 0 ? Key::down : Key::up});
        press({Key::cross});
        wait(0.6f);
    }
    // `on`: what the picture is of (expect).
    void shoot(const char *name, std::string_view on = {})
    {
        last_shot = name;
        if (tour)
            return;
        if (!on.empty())
        {
            look();
            expect(on, name);
        }
        if (dry)
        {
            list.clear();
            launcher->draw(list);
            return;
        }
        render();
        if (!in_motion(name))
        {
            auto issues = pe::host::check_layout(list);
            for (pe::host::LayoutIssue &issue : pe::host::check_spacing(list, pixels.data(), width, height))
                issues.push_back(std::move(issue));
            ++layout_tally.screens;
            layout_tally.issues += static_cast<int>(issues.size());
            layout_tally.screens_with_issues += issues.empty() ? 0 : 1;
            if (layout_tally.report == nullptr)
                layout_tally.report = std::fopen((output + "/layout-report.txt").c_str(), "w");
            if (layout_tally.report != nullptr)
                for (const pe::host::LayoutIssue &issue : issues)
                    std::fprintf(layout_tally.report, "%s\t%s\t%s\n", name, issue.kind.c_str(),
                                 issue.detail.c_str());
        }
        else
            for (const std::string &issue : pe::host::arrow_covered(list))
            {
                std::fprintf(stderr, "error: %s: %s\n", name, issue.c_str());
                ok = false;
            }
        // PE_NO_PNG=1: the check only (a 4K run would otherwise write some 2 GB of pictures).
        const char *no_png = std::getenv("PE_NO_PNG");
        const std::string path = output + "/" + name + ".png";
        const bool written = (no_png != nullptr && no_png[0] == '1') ||
                             stbi_write_png(path.c_str(), width, height, 4, pixels.data(), width * 4) != 0;
        std::fprintf(stderr, "%s: %zu instances, %zu draw calls, GL error 0x%x%s\n", name,
                     list.instances().size(), batch.last_draw_calls(), glGetError(),
                     written ? "" : " (not written)");
        ok = ok && written;
    }
};

// The pop-up's cards in the look in use, over a made-up picture of a game.
void popup_picture(Stage &s, const std::string &name)
{
    const pe::ui::CardText cards[] = {
        {"Achievement earned", "Collector of Small Things", "", 2},
        {"Achievement earned", "The longest name an achievement could ever have, and then some more",
         "Not confirmed yet", 0},
        {"Starfall Odyssey", "12 achievements were already earned", "", 2},
        {"Achievement earned", "First Light", "", 3},
    };
    std::vector<unsigned char> screen(static_cast<std::size_t>(s.width) * static_cast<std::size_t>(s.height) * 4);
    for (int y = 0; y < s.height; ++y)
        for (int x = 0; x < s.width; ++x)
        {
            unsigned char *p = &screen[static_cast<std::size_t>(y * s.width + x) * 4];
            p[0] = static_cast<unsigned char>(40 + 180 * x / s.width);
            p[1] = static_cast<unsigned char>(60 + 160 * y / s.height);
            p[2] = 150;
            p[3] = 255;
        }
    int top = 44;
    for (const pe::ui::CardText &words : cards)
    {
        // (The chosen character's trophies, or whose look it is.)
        const pe::ui::LookStyle *look = pe::ui::look_style();
        const std::string who = look != nullptr ? look->character : s.services.preferences().home_figure, file = s.services.character_picture(who, "trophies");
        pe::gfx::Image icons;
        if (std::string bytes; !file.empty() && pe::read_file(file, &bytes, 1u << 20))
            (void)pe::gfx::read_png({reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()}, 1024, &icons);
        const pe::ui::CardImage card = pe::ui::draw_achievement_card(*s.fonts.font, words, 1.0f, icons);
        const int left = s.width - 44 - static_cast<int>(card.width);
        for (int y = 0; y < static_cast<int>(card.height); ++y)
            for (int x = 0; x < static_cast<int>(card.width); ++x)
            {
                const std::uint32_t pixel =
                    card.pixels[static_cast<std::size_t>(y) * card.width + static_cast<std::size_t>(x)];
                // (Rows from the bottom, as the screens' pictures are kept.)
                unsigned char *to = &screen[static_cast<std::size_t>((s.height - 1 - top - y) * s.width + left + x) * 4];
                const unsigned a = pixel >> 24;
                for (int i = 0; i < 3; ++i)
                    to[i] = static_cast<unsigned char>((((pixel >> (8 * i)) & 255u) * a + to[i] * (255u - a)) / 255u);
            }
        top += static_cast<int>(card.height) + 24;
    }
    stbi_write_png((s.output + "/" + name + ".png").c_str(), s.width, s.height, 4, screen.data(), s.width * 4);
}

// PE_SHOTS=uimotion: one focus move on each kind of page in Classic and the painted looks, frame by frame as the console
// shows them (60 a second), and a held direction (a press every 110 ms). Named mv-<look>-<where>-<frame>: 00 is the frame
// before the press, 01 the first after it. PE_LOOKS_ONE=<id> or classic: that look only; PE_MOVES=home,list,...: those.
void ui_motion_pictures(Stage &s)
{
    const char *const one = std::getenv("PE_LOOKS_ONE");
    const char *const moves = std::getenv("PE_MOVES");
    const auto wanted = [&](const char *where) { return moves == nullptr || std::string_view{moves}.find(where) != std::string_view::npos; };
    s.services.connected_controllers = 0b0011;
    for (const char *look : {"classic", "street-cut"})
    {
        if (one != nullptr && std::strcmp(one, look) != 0)
            continue;
        const auto settle = [&s](float seconds) {
            for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
                s.frame();
                s.look();
            }
        };
        const auto shoot = [&](const char *where, int frame) {
            char name[96];
            std::snprintf(name, sizeof name, "mv-%s-%s-%02d", look, where, frame);
            s.shoot(name);
        };
        // The presses, `apart` frames from one to the next, and `count` frames in all.
        const auto record = [&](const char *where, std::vector<Key> keys, int count = 14, int apart = 7) {
            shoot(where, 0);
            for (int i = 0; i < count; ++i)
            {
                if (i % apart == 0 && static_cast<std::size_t>(i / apart) < keys.size())
                    s.launcher->press(keys[static_cast<std::size_t>(i / apart)]);
                s.frame();
                shoot(where, i + 1);
            }
            settle(0.8f);
        };
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = std::strcmp(look, "classic") == 0 ? "" : look;
        p.app_background = "tree-house";
        if (const char *const style = std::getenv("PE_FOCUS_MOTION"); style != nullptr) // (another Focus motion: its id)
            p.focus_motion = style;
        s.services.set_preferences(p);
        s.restart();
        settle(2.0f);
        s.page("home");
        settle(1.0f);
        if (wanted("home"))
        {
            for (int i = 0; i < 2; ++i) // (every picture is read)
                s.press({Key::right}), settle(1.0f);
            for (int i = 0; i < 2; ++i)
                s.press({Key::left}), settle(1.0f);
            record("home-game", {Key::right}, 20);
            record("home-hold", {Key::right, Key::right, Key::right}, 34);
            record("home-to-play", {Key::down});
            record("home-buttons", {Key::right});
            record("home-to-card", {Key::up});
        }
        s.page("library");
        settle(1.2f);
        if (wanted("list"))
        {
            s.press({Key::down}), settle(0.6f);
            record("list", {Key::down});
            record("list-hold", {Key::down, Key::down, Key::down, Key::down, Key::down, Key::down}, 48);
            record("list-scroll", {Key::down});
        }
        if (wanted("tabs"))
        {
            record("tabs", {Key::r1}, 20);
            s.page("library");
            settle(0.8f);
        }
        s.page("settings");
        settle(1.0f);
        if (wanted("column"))
            record("column", {Key::down});
        if (wanted("rows"))
        {
            s.row("settings/Appearance", "Theme");
            settle(0.8f);
            s.press({Key::up}), settle(0.6f);
            record("rows", {Key::down});
            s.press({Key::cross});
            settle(0.8f);
            record("cards", {Key::right});
            s.press({Key::circle});
            settle(0.6f);
            s.press({Key::circle});
            settle(0.6f);
        }
        if (wanted("dialog"))
        {
            s.row("settings/Appearance", "Focus motion");
            s.press({Key::cross});
            settle(0.8f);
            record("dialog", {Key::down});
            s.press({Key::circle});
            settle(0.6f);
            s.press({Key::circle});
            settle(0.6f);
        }
        if (wanted("buttons"))
        {
            // The update offer's three buttons.
            s.services.update_version = "v1.000.060";
            s.restart(true);
            settle(3.0f);
            record("buttons", {Key::right});
            s.press({Key::circle});
            settle(0.6f);
        }
    }
}

// PE_SHOTS=more: the arrow under a list that goes on, and the highlight beside it: down Settings' categories and down the
// rows of one of them, frame by frame, up and down again. Every frame is checked (layout_check.hpp, "arrow"); a picture is
// kept of the frames at rest and of every fourth between. PE_LOOKS_ONE=<id> or classic: that look only.
void more_line_pictures(Stage &s)
{
    const char *const one = std::getenv("PE_LOOKS_ONE");
    std::vector<std::string> looks{"classic"};
    for (const pe::ui::LookStyle &style : pe::ui::look_styles())
        looks.push_back(style.id);
    for (const std::string &look : looks)
    {
        if (one != nullptr && look != one)
            continue;
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look == "classic" ? "" : look;
        s.services.set_preferences(p);
        s.restart();
        s.wait(1.0f);
        s.page("settings");
        s.wait(1.0f);
        int shot = 0;
        const auto walk = [&](const char *where, Key key, int presses) {
            for (int press = 0; press < presses; ++press)
            {
                s.launcher->press(key);
                for (int i = 1; i <= 24; ++i)
                {
                    s.frame();
                    char name[96];
                    std::snprintf(name, sizeof name, "%s%s-%s-%02d-%02d", i < 24 ? "ln-" : "", look.c_str(), where, shot, i);
                    if (i % 4 == 0 || i < 4)
                        s.shoot(name);
                }
                ++shot;
            }
        };
        const bool all = one != nullptr;
        walk("column-down", Key::down, all ? 9 : 6);
        if (all)
            walk("column-up", Key::up, 3);
        s.category("settings/Appearance");
        s.step(Key::cross);
        s.wait(0.6f);
        shot = 0;
        walk("rows-down", Key::down, all ? 12 : 6);
        s.step(Key::circle);
        s.wait(0.6f);
    }
}

// PE_SHOTS=parts (PE_CHARACTERS=<repository>/art/characters; PE_LOOKS_ONE as above): the frontend's loop with its rests
// (menu_power.h) in its own time, on every page: ten seconds of nobody pressing, then a few presses. Every picture made of
// parts (gfx/kept_screen.hpp) is compared with the same page drawn whole; what each page costs is printed. PE_SHOTS=overlay
// is a picture of each page with the overlay's line.
void parts_pictures(Stage &s, bool overlay_only)
{
    const char *const one = std::getenv("PE_LOOKS_ONE");
    Eden::HudMachine machine;
    machine.temperature = 47, machine.fan = 75, machine.watts = 20;
    Eden::MenuOverlay overlay;
    overlay.Show(30.0, machine);
    const pe::gfx::Viewport viewport = pe::gfx::fit_viewport(s.width, s.height);
    std::vector<unsigned char> whole(s.pixels.size());
    long wrong = 0, compared = 0;
    for (const std::string look : {"classic", "street-cut"})
    {
        if (one != nullptr && look != one)
            continue;
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look == "classic" ? "" : look;
        p.home_figure = "street";
        s.services.set_preferences(p);
        s.restart();
        pe::gfx::KeptScreen screen;
        Eden::MenuPower power;
        double now = 100.0, seconds = 0.0, cost = 0.0, since = 0.0;
        long looks = 0, drawn = 0, in_parts = 0;
        const auto run = [&](double length)
        {
            for (const double end = now + length; now < end;)
            {
                const int apart = power.Apart(now);
                const double step = apart * Eden::MenuPower::kFrame;
                s.textures.figure_unhurried(apart > 1);
                s.launcher->update(static_cast<float>(step));
                (void)s.launcher->take_cues();
                s.list.clear();
                s.launcher->draw(s.list);
                since += step;
                overlay.Show(static_cast<int>(since) % 2 == 0 ? 30.0 : 29.0, machine); // (its line changes once a second)
                overlay.Draw(s.list, viewport, s.width, s.height, p.hud_fields, p.hud_size, p.hud_corner);
                s.batch.sync_font_texture(s.fonts.texture, *s.fonts.font);
                const auto &change = screen.compare(s.list, s.batch, viewport, s.width, s.height);
                ++looks;
                if (power.Shows(now, change, false))
                {
                    screen.draw(s.list, s.batch, viewport, s.width, s.height, power.Parts());
                    ++drawn;
                    cost += screen.drew_parts() ? static_cast<double>(change.share) : 1.0;
                    in_parts += screen.drew_parts();
                    if (screen.drew_parts())
                    {
                        glReadPixels(0, 0, s.width, s.height, GL_RGBA, GL_UNSIGNED_BYTE, s.pixels.data());
                        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                        glClear(GL_COLOR_BUFFER_BIT);
                        s.batch.draw(s.list, viewport, s.width, s.height);
                        glReadPixels(0, 0, s.width, s.height, GL_RGBA, GL_UNSIGNED_BYTE, whole.data());
                        ++compared;
                        if (whole != s.pixels && ++wrong <= 5)
                        {
                            const std::string path = s.output + "/wrong-" + std::to_string(wrong);
                            stbi_write_png((path + "-parts.png").c_str(), s.width, s.height, 4, s.pixels.data(), s.width * 4);
                            stbi_write_png((path + "-whole.png").c_str(), s.width, s.height, 4, whole.data(), s.width * 4);
                        }
                    }
                }
                now += step;
                seconds += step;
                std::this_thread::sleep_for(std::chrono::milliseconds(1)); // (what reads in the background)
            }
        };
        const auto tell = [&](const std::string &what)
        {
            std::fprintf(stderr, "parts: %-34s %5.1f looks/s %5.1f pictures/s %5.1f in parts/s, whole screens/s %5.2f (was 60)\n",
                         (look + " " + what).c_str(), looks / seconds, drawn / seconds, in_parts / seconds, cost / seconds);
            seconds = cost = 0.0;
            looks = drawn = in_parts = 0;
        };
        for (const char *page : {"home", "library", "achievements", "settings", "credits", "about"})
        {
            while (s.launcher->showing().substr(0, s.launcher->showing().find('/')) != page)
                s.launcher->press(Key::r1), run(0.1);
            power.Input(now);
            run(4.0); // (pictures are read, the figure comes)
            if (overlay_only)
            {
                glReadPixels(0, 0, s.width, s.height, GL_RGBA, GL_UNSIGNED_BYTE, s.pixels.data());
                stbi_write_png((s.output + "/overlay-" + look + "-" + page + ".png").c_str(), s.width, s.height, 4, s.pixels.data(), s.width * 4);
                continue;
            }
            seconds = cost = 0.0, looks = drawn = in_parts = 0;
            run(10.0);
            tell(std::string(page) + " at rest");
            for (const Key key : {Key::down, Key::down, Key::right, Key::up, Key::left})
            {
                s.launcher->press(key);
                power.Input(now);
                run(0.6);
            }
            tell(std::string(page) + " pressed");
        }
        screen.release();
    }
    std::fprintf(stderr, "parts: %ld pictures compared, %ld wrong\n", compared, wrong);
    s.ok = s.ok && wrong == 0;
}

// PE_SHOTS=looks: the painted looks of docs/DESIGN-LANGUAGE.md on every one of the app's paintings. For each frame
// looks.tsv has the least contrast of its words and what it costs. The run fails when a word on a page (Home has a look
// of its own to come) is under 4.5:1. PE_LOOKS=library: the Library only; PE_LOOKS=check: nothing written but the table;
// PE_LOOKS=darker: every look with a light ground as it is and with Darker colors, on the main pages and in a dialog; no
// word of the dark ones may be under 4.5:1 (PE_NO_PNG=1: nothing written but the table);
// PE_LOOKS=pages: every kind of page and dialog once in each look, on one painting (PE_LOOKS_ONE=<id>: in that one only;
// PE_DARKER=1: with Darker colors on, as in setup_next).
struct LookTable
{
    std::FILE *file = nullptr;
};
float channel_light(float v)
{
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}
float light_of(float r, float g, float b)
{
    return 0.2126f * channel_light(r) + 0.7152f * channel_light(g) + 0.0722f * channel_light(b);
}
// Returns how many lines of text are under 4.5:1.
long measure(Stage &s, LookTable &table, const std::string &name)
{
    using pe::gfx::Shape;
    // ---- the cost: every quad's area on the screen, and how much of it reads a picture ----
    float drawn = 0.0f, read = 0.0f, brushed = 0.0f;
    const auto shape_of = [](const pe::gfx::Instance &in) { return static_cast<Shape>(static_cast<int>(in.params[3] + 0.5f)); };
    std::uint32_t covered = 0; // the last picture over the whole screen: text before it is hidden
    struct Plate
    {
        std::uint32_t at;
        float x0, y0, x1, y1;
    };
    std::vector<Plate> plates; // and so is text under a solid panel that came later (a dialog's)
    for (const pe::gfx::Run &run : s.list.runs())
        for (std::uint32_t i = run.first; i < run.first + run.count; ++i)
        {
            const pe::gfx::Instance &in = s.list.instances()[i];
            const Shape shape = shape_of(in);
            const float grow = shape == Shape::shadow ? in.params[2] : 0.0f;
            const bool paint = shape == Shape::stroke || shape == Shape::cut || shape == Shape::splat || shape == Shape::painted_stroke ||
                               shape == Shape::painted_cut;
            float x0 = std::max(0.0f, in.rect[0] - grow), y0 = std::max(0.0f, in.rect[1] - grow);
            float x1 = std::min(1920.0f, in.rect[0] + in.rect[2] + grow), y1 = std::min(1080.0f, in.rect[1] + in.rect[3] + grow);
            if (run.clipped)
            {
                x0 = std::max(x0, run.clip.x), y0 = std::max(y0, run.clip.y);
                x1 = std::min(x1, run.clip.x + run.clip.w), y1 = std::min(y1, run.clip.y + run.clip.h);
            }
            const float area = std::max(0.0f, x1 - x0) * std::max(0.0f, y1 - y0) / (1920.0f * 1080.0f);
            drawn += area;
            if (shape == Shape::glyph || shape == Shape::image || shape == Shape::rounded_image || paint)
                read += area;
            if (paint)
                brushed += area;
            if (shape == Shape::image && area > 0.99f && in.color_top[3] > 0.95f)
                covered = i;
            if (shape == Shape::rounded_rect && area > 0.10f && in.color_top[3] > 0.99f && in.color_bottom[3] > 0.99f)
                plates.push_back({i, x0, y0, x1, y1});
        }
    // ---- the text: drawn again without a letter, the brightest pixel under each line ----
    auto &instances = const_cast<std::vector<pe::gfx::Instance> &>(s.list.instances());
    const std::vector<pe::gfx::Instance> kept = instances;
    for (pe::gfx::Instance &in : instances)
        if (shape_of(in) == Shape::glyph)
            in.color_top[3] = in.color_bottom[3] = 0.0f;
    s.batch.draw(s.list, pe::gfx::fit_viewport(s.width, s.height), s.width, s.height);
    std::vector<unsigned char> under(s.pixels.size());
    glReadPixels(0, 0, s.width, s.height, GL_RGBA, GL_UNSIGNED_BYTE, under.data());
    instances = kept;
    struct Line
    {
        float ratio;
        std::string text;
        unsigned rgb;
    };
    std::vector<Line> lines;
    for (const pe::gfx::TextBox &box : s.list.text_boxes())
    {
        if (box.instance >= kept.size() || box.instance < covered || shape_of(kept[box.instance]) != Shape::glyph ||
            box.alpha < 0.6f)
            continue; // hidden, or a disabled item
        float x0 = box.box.x, y0 = box.box.y, x1 = x0 + box.box.w, y1 = y0 + box.box.h;
        if (box.clipped)
        {
            x0 = std::max(x0, box.clip.x), y0 = std::max(y0, box.clip.y);
            x1 = std::min(x1, box.clip.x + box.clip.w), y1 = std::min(y1, box.clip.y + box.clip.h);
        }
        if (x1 - x0 < 4.0f || y1 - y0 < 8.0f)
            continue;
        if (std::any_of(plates.begin(), plates.end(), [&](const Plate &p) { return p.at > box.instance && x0 >= p.x0 && y0 >= p.y0 && x1 <= p.x1 && y1 <= p.y1; }))
            continue;
        const float *ink = kept[box.instance].color_top;
        float least = 100.0f;
        unsigned at = 0;
        for (int y = static_cast<int>(y0); y < static_cast<int>(y1); ++y)
            for (int x = static_cast<int>(x0); x < static_cast<int>(x1); ++x)
            {
                if (x < 0 || y < 0 || x >= s.width || y >= s.height)
                    continue;
                const unsigned char *p = &under[static_cast<std::size_t>((s.height - 1 - y) * s.width + x) * 4];
                const float b[3] = {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
                const auto over = [&](int c) { return b[c] + (ink[c] - b[c]) * ink[3]; };
                const float back = light_of(b[0], b[1], b[2]), fore = light_of(over(0), over(1), over(2));
                const float ratio = (std::max(back, fore) + 0.05f) / (std::min(back, fore) + 0.05f);
                if (ratio < least)
                    least = ratio, at = unsigned(p[0]) << 16 | unsigned(p[1]) << 8 | p[2];
            }
        lines.push_back({least, box.text, at});
    }
    std::sort(lines.begin(), lines.end(), [](const Line &a, const Line &b) { return a.ratio < b.ratio; });
    const long low = std::count_if(lines.begin(), lines.end(), [](const Line &l) { return l.ratio < 4.5f; });
    if (table.file == nullptr)
        table.file = std::fopen((s.output + "/looks.tsv").c_str(), "w");
    if (table.file == nullptr)
        return low;
    std::fprintf(table.file, "%s\tlayers %.2f\tread %.2f\tpaint %.2f\tquads %zu\tcalls %zu\tlines %zu\tunder4.5 %ld", name.c_str(), drawn,
                 read, brushed, kept.size(), s.batch.last_draw_calls(), lines.size(), low);
    for (std::size_t i = 0; i < std::min<std::size_t>(lines.size(), low > 0 ? 8 : 2); ++i)
        std::fprintf(table.file, "\t%.2f %s @%06x", lines[i].ratio, lines[i].text.c_str(), lines[i].rgb);
    std::fprintf(table.file, "\n");
    std::fflush(table.file);
    return low;
}
// Everyone's looks and those of each character.
std::vector<pe::ui::LookChoice> every_look()
{
    std::vector<pe::ui::LookChoice> out;
    for (const pe::ui::Character &who : pe::ui::kCharacters)
    {
        pe::ui::offer_looks_of(who.id);
        const auto own = pe::ui::looks();
        out.insert(out.end(), own.begin() + (out.empty() ? 0 : 1), own.end());
    }
    return out;
}

// Where the app shows its name and logo and who made it, in every look: Home, Credits, About.
// Too little memory for a game (pe/ui/start_memory.cpp).
void preview_start_memory(Stage &s, const std::string &file)
{
    s.restart();
    s.launcher->ask_start_memory(file, 9830, 11264);
    s.wait(1.2f);
    s.shoot("start_memory");
}

void about_pictures(Stage &s)
{
    s.every_frame = true; // (covers are read as they are drawn)
    for (const pe::ui::LookChoice &look : every_look())
    {
        const std::string name = look.id[0] != 0 ? look.id : "classic";
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look.id;
        s.services.set_preferences(p);
        s.restart();
        s.wait(1.0f);
        s.shoot(("home-" + name).c_str(), "home");
        s.page("credits");
        s.wait(1.0f);
        s.shoot(("credits-" + name).c_str(), "credits");
        s.page("about");
        s.wait(1.0f);
        s.shoot(("about-" + name).c_str(), "about");
    }
}

// PE_LOOKS=darker, above. And the switch itself: only a light look has it, it eases there, and back is as before.
template <class Start, class Pages, class Take> void darker_pictures(Stage &s, const Start &start, const Pages &pages, const Take &take)
{
    const char *const one = std::getenv("PE_LOOKS_ONE");
    long low = 0;
    for (const pe::ui::LookStyle &l : pe::ui::look_styles())
    {
        if (one != nullptr && std::string_view{l.id}.find(one) == std::string_view::npos)
            continue;
        const bool light = pe::ui::light_ground(l);
        for (const bool dark : {false, true})
        {
            if (!light)
                break;
            const std::string name = std::string(l.id) + (dark ? "-on" : "-off");
            start(l.id, "tree-house", false, "", dark);
            long under = pages(name);
            s.page("settings");
            s.row("settings/Appearance", "Darker colors");
            under += take(name + "-switch", true);
            s.press({Key::options}, 0.6f);
            under += take(name + "-dialog", true);
            s.press({Key::circle}, 0.6f);
            low += dark ? under : 0;
        }
        start(l.id, "tree-house");
        s.page("settings");
        s.category("settings/Appearance");
        s.step(Key::cross);
        bool there = false;
        for (int i = 0; i < 6; ++i)
            there = there || s.launcher->focused() == s.local("Darker colors"), s.step(Key::down);
        if (there != light)
        {
            std::fprintf(stderr, "error: %s: Darker colors is %s\n", l.id, there ? "shown" : "not shown");
            s.ok = false;
        }
        if (!light)
            continue;
        s.row("settings/Appearance", "Darker colors");
        s.wait(1.0f);
        const auto ground = [] { return pe::ui::look_style()->cloth; };
        const auto same = [](const auto &a, const auto &b) {
            return std::equal(a.begin(), a.end(), b.begin(), [](const pe::gfx::Color &x, const pe::gfx::Color &y) { return x.r == y.r && x.g == y.g && x.b == y.b; });
        };
        const auto off = ground();
        s.press({Key::cross});
        s.wait(0.1f);
        const auto way = ground();
        s.shoot((std::string(l.id) + "-way").c_str());
        s.wait(0.3f);
        const auto on = ground();
        s.press({Key::cross});
        s.wait(0.4f);
        if (same(off, way) || same(way, on) || same(off, on) || !same(off, ground()) || !same(off, l.cloth))
        {
            std::fprintf(stderr, "error: %s: Darker colors does not ease there and back\n", l.id);
            s.ok = false;
        }
    }
    if (low > 0)
    {
        std::fprintf(stderr, "error: Darker colors: %ld lines of text under 4.5:1 (looks.tsv)\n", low);
        s.ok = false;
    }
}

void looks_pictures(Stage &s)
{
    LookTable table;
    s.services.has_home_tiles = true;
    s.services.connected_controllers = 0b0011;
    const char *const wanted = std::getenv("PE_LOOKS");
    const bool check = wanted != nullptr && std::strcmp(wanted, "check") == 0;
    const bool library_only = wanted != nullptr && std::strcmp(wanted, "library") == 0;
    const auto settle = [&s](float seconds) {
        // Drawn as it goes (covers load and the highlight arrives as they are drawn), nothing rendered.
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
        {
            if (i % 4 == 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            s.frame();
            s.look();
        }
    };
    long low = 0;
    const auto take = [&](const std::string &name, bool picture, bool counts = true) {
        settle(0.7f);
        if (picture && !check)
            s.shoot(name.c_str());
        else
            s.render();
        const long under = measure(s, table, name);
        low += counts ? under : 0;
        return counts ? under : 0;
    };
    const auto start = [&](const char *look, const char *painting, bool contrast = false, const char *accent = "", bool darker = false) {
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look;
        p.darker_colors = darker || std::getenv("PE_DARKER") != nullptr;
        p.app_background = painting;
        p.high_contrast = contrast; p.home_look_figure = std::getenv("PE_NO_FIGURE") == nullptr;
        p.accent = accent;
        s.services.set_preferences(p);
        s.restart();
        settle(2.0f);
    };
    const auto library = [&](const std::string &name, bool picture) {
        s.page("library");
        settle(1.0f);
        s.press({Key::down, Key::down}, 0.4f);
        take(name + "-1-library", picture);
        s.press({Key::down, Key::down}, 0.4f);
        take(name + "-2-library-other-game", picture);
    };
    const auto others = [&](const std::string &name, bool picture) {
        s.press({Key::triangle});
        settle(0.8f);
        s.category("game/Mods and cheats");
        take(name + "-3-game", picture);
        for (int i = 0; i < 8 && s.launcher->showing() != "library"; ++i)
            s.press({Key::circle}, 0.4f);
        s.press({Key::square});
        settle(1.0f);
        take(name + "-4-achievements", picture);
        s.press({Key::circle});
        settle(0.8f);
        s.page("achievements");
        settle(0.8f);
        take(name + "-5-achievements-all", picture);
        s.page("settings");
        settle(0.6f);
        s.category("settings/Audio");
        take(name + "-6-settings", picture);
        s.row("settings/Appearance", "Theme");
        take(name + "-7-settings-rows", picture);
        s.press({Key::cross});
        settle(0.6f);
        take(name + "-8-look-setting", picture);
        s.press({Key::circle});
        settle(0.6f);
        s.press({Key::circle});
        settle(0.4f);
        s.page("credits");
        settle(0.6f);
        take(name + "-9-credits", picture);
        s.page("about");
        settle(0.6f);
        take(name + "-a-about", picture);
        s.page("home");
        settle(1.0f);
        take(name + "-b-home", picture, false);
    };
    const std::function<void(const std::string &)> main_pages = [&](const std::string &name) {
        const auto figure = [&] {
            for (int i = 0; i < 400 && s.textures.figure_state().drawn() == 0 && !s.textures.figure_state().failed(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                settle(0.02f);
            }
            settle(0.6f);
        };
        s.page("library");
        settle(0.6f);
        s.press({Key::down, Key::down}, 0.4f);
        take(name + "-library", true);
        s.page("achievements");
        settle(0.4f);
        s.press({Key::down}, 0.4f);
        figure();
        take(name + "-achievements", true);
        s.page("settings");
        s.category("settings/Audio");
        settle(0.4f);
        take(name + "-settings", true);
        s.row("settings/Appearance", "Theme");
        s.press({Key::cross});
        settle(0.6f);
        take(name + "-look-chooser", true);
        s.press({Key::circle}, 0.5f);
        s.press({Key::circle}, 0.4f);
        s.page("home");
        figure();
        take(name + "-home", true, false);
        s.press({Key::down}, 0.4f);
        take(name + "-home-play", true, false);
    };
    const std::function<void(const std::string &)> pages = [&](const std::string &name) {
        const auto read = [&] {
            for (int i = 0; i < 8; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                settle(0.12f);
            }
        };
        const auto shot = [&](const char *what, bool counts = true) { take(name + "-" + what, true, counts); };
        const auto home_of = [&](std::string_view where) {
            for (int i = 0; i < 8 && s.launcher->showing().substr(0, where.size()) != where; ++i)
                s.press({Key::circle}, 0.5f);
        };
        s.page("library");
        settle(1.0f);
        s.press({Key::down, Key::down}, 0.4f);
        read();
        shot("library");
        s.press({Key::square});
        read();
        shot("achievements-game");
        s.press({Key::cross});
        shot("achievements-aside-question");
        s.press({Key::circle}, 0.5f);
        s.press({Key::up}, 0.5f);
        shot("achievements-game-aside");
        s.press({Key::down}, 0.5f);
        s.press({Key::down, Key::down, Key::down, Key::down, Key::down}, 0.3f);
        read();
        shot("achievements-game-hidden");
        s.press({Key::cross});
        shot("achievements-question");
        s.press({Key::circle}, 0.5f);
        for (int i = 0; i < 28; ++i)
            s.press({Key::down}, 0.05f);
        shot("achievements-game-unconfirmed");
        home_of("library");
        s.page("achievements");
        read();
        s.press({Key::down}, 0.5f);
        read();
        shot("achievements");
        s.page("settings");
        settle(0.6f);
        s.category("settings/Audio");
        shot("settings");
        s.press({Key::cross}, 0.5f);
        s.press({Key::down, Key::down}, 0.5f);
        shot("settings-entered");
        s.press({Key::circle}, 0.5f);
        s.category("settings/Video");
        s.press({Key::cross}, 0.5f);
        shot("settings-video");
        s.press({Key::down}, 0.5f);
        s.press({Key::cross}, 0.5f);
        shot("settings-choice");
        s.press({Key::circle}, 0.5f);
        s.press({Key::options}, 0.5f);
        shot("settings-reset");
        s.press({Key::circle}, 0.5f);
        s.row("settings/Appearance", "Theme");
        s.press({Key::cross}, 0.5f);
        shot("look-chooser");
        s.press({Key::right}, 0.5f);
        shot("look-chooser-moved");
        s.press({Key::circle}, 0.5f);
        s.row("settings/Users", "Users");
        s.press({Key::cross}, 0.6f);
        shot("profiles");
        home_of("settings");
        s.row("settings/Game files", "Game files folder");
        s.press({Key::cross}, 0.9f);
        s.press({Key::down}, 0.5f);
        shot("files");
        home_of("settings");
        s.row("settings/Language", "Game language");
        s.press({Key::cross}, 0.9f);
        s.press({Key::down}, 0.5f);
        shot("language");
        home_of("settings");
        s.row("settings/Multiplayer", "Rooms");
        s.press({Key::cross}, 0.8f);
        shot("multiplayer");
        home_of("settings");
        s.page("credits");
        settle(0.6f);
        shot("credits");
        for (int i = 0; i < 12; ++i)
            s.press({Key::down}, 0.05f);
        settle(0.8f);
        read();
        shot("credits-end");
        s.page("about");
        settle(0.6f);
        shot("about");
        s.page("library");
        settle(0.8f);
        s.press({Key::down}, 0.5f);
        s.press({Key::triangle}, 0.8f);
        s.category("game/Mods and cheats");
        shot("game-settings");
        s.press({Key::cross}, 0.6f);
        shot("game-settings-entered");
        s.press({Key::cross}, 0.8f);
        shot("mods-empty");
        s.press({Key::r1}, 0.8f);
        read();
        shot("mods-browse");
        s.press({Key::triangle}, 0.6f);
        shot("mods-filters");
        s.press({Key::circle}, 0.6f);
        s.press({Key::cross}, 0.8f);
        read();
        shot("mods-page");
        s.press({Key::circle}, 0.5f);
        s.services.mods_everywhere = true;
        s.services.sample_clashes = true;
        s.press({Key::l1}, 0.6f);
        s.press({Key::down, Key::down}, 0.5f);
        shot("mods-installed");
        s.press({Key::r1, Key::r1}, 0.6f);
        s.press({Key::down}, 0.5f);
        shot("mods-cheats");
        s.services.mods_everywhere = false;
        s.services.sample_clashes = false;
        s.restart();
        settle(2.0f);
        s.page("home");
        settle(1.0f);
        if (pe::ui::look_style() != nullptr)
        {
            // A character's look: its figure is there when it is drawn; and the focus on a button, the row at the foot.
            for (int i = 0; i < 1000 && s.textures.figure_state().drawn() == 0 && !s.textures.figure_state().failed(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                settle(0.02f);
            }
            settle(1.0f);
            shot("home-cover");
            s.press({Key::right}, 0.6f);
            read();
            shot("home-third-line");
            s.press({Key::down}, 0.5f);
            shot("home-play");
            pe::ui::Preferences p = s.services.preferences();
            p.home_pictures = 0;
            s.services.set_preferences(p);
            s.restart();
            settle(2.0f);
            read();
            shot("home-row-below");
            p.home_pictures = 1;
            s.services.set_preferences(p);
            s.restart();
            settle(2.0f);
            s.press({Key::right}, 0.6f);
            read();
        }
        shot("home", false);
        // A game with versions.
        s.services.has_versions = true;
        s.restart();
        settle(1.0f);
        s.page("library");
        settle(1.0f);
        for (const pe::ui::Game &game : s.services.games())
        {
            if (game.name == "Sky Shepherds")
                break;
            s.press({Key::down}, 0.05f);
        }
        settle(0.5f);
        s.press({Key::cross}, 0.8f);
        shot("version-picker");
        s.press({Key::triangle}, 0.8f);
        if (s.launcher->showing() == "version_edit")
            shot("version-edit");
        s.services.has_versions = false;
        // The update and the setup guide.
        s.services.update_version = "v1.000.060";
        s.restart(true);
        settle(2.8f);
        shot("update");
        s.press({Key::right, Key::cross}, 0.3f);
        settle(1.0f);
        shot("update-notes");
        s.press({Key::circle, Key::left}, 0.3f);
        s.press({Key::cross}, 3.4f);
        shot("update-working");
        s.services.update_version.clear();
        s.restart();
        settle(1.0f);
        s.page("settings");
        settle(0.6f);
        s.category("settings/Setup guide");
        s.press({Key::cross}, 0.6f);
        s.press({Key::cross}, 0.9f);
        shot("setup");
        s.press({Key::r1}, 0.9f);
        shot("setup-cards");
        s.press({Key::r1}, 0.9f);
        shot("setup-music");
        popup_picture(s, name + "-popup");
    };
    if (wanted != nullptr && std::strcmp(wanted, "home") == 0)
    {
        // Home in Classic and in the painted looks: the same places (PE_SAMPLE_BACKGROUNDS: real pictures to look at).
        for (const char *look : {"classic", "street-cut"})
        {
            start(std::strcmp(look, "classic") == 0 ? "" : look, "tree-house");
            s.page("home");
            const auto shot = [&](const char *what) {
                for (int i = 0; i < 12; ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    settle(0.12f);
                }
                take(std::string(look) + "-home-" + what, true);
            };
            shot("cover");
            s.press({Key::down}, 0.6f);
            shot("cover-play");
            s.press({Key::up}, 0.4f);
            s.press({Key::right}, 0.6f);
            shot("card");
            s.press({Key::down}, 0.6f);
            shot("play");
            s.press({Key::right}, 0.6f);
            shot("settings");
            s.press({Key::up}, 0.5f);
            settle(0.6f);
            s.press({Key::left});
            s.wait(0.05f);
            s.shoot((std::string(look) + "-home-slide").c_str());
            settle(0.6f);
            pe::ui::Preferences p = s.services.preferences();
            p.home_pictures = 0;
            s.services.set_preferences(p);
            s.restart();
            settle(2.0f);
            shot("row-below");
            p.home_pictures = 1;
            s.services.set_preferences(p);
            s.services.setup_ready = false;
            s.restart();
            settle(2.0f);
            shot("setup");
            s.services.setup_ready = true;
        }
        return;
    }
    if (wanted != nullptr && std::strcmp(wanted, "one") == 0)
    {
        // One page in one theme, at rest: PE_LOOKS_ONE=<id>, PE_PAGE=<page>, PE_KEYS=<up,down,left,right,cross,circle,square,..>
        // pressed there, PE_WIDE=0 or 1 (Home's pictures), PE_LOOKS_ONE's own character with PE_CHARACTERS.
        const char *const look = std::getenv("PE_LOOKS_ONE"), *const page = std::getenv("PE_PAGE"), *const keys = std::getenv("PE_KEYS"), *const wide = std::getenv("PE_WIDE");
        pe::ui::Preferences p = s.services.preferences();
        p.home_pictures = wide != nullptr ? std::atoi(wide) : -1;
        p.home_name_side = std::getenv("PE_LETTERS") != nullptr ? 1 : 0; // (Game name on Home)
        const bool guide = page != nullptr && std::strcmp(page, "setup") == 0; // (the setup guide of a new install)
        p.new_install = guide;
        if (guide)
            p.introduced.clear();
        s.services.setup_ready = std::getenv("PE_NO_STORAGE") == nullptr;
        s.services.keys_ready = std::getenv("PE_NO_KEYS") == nullptr;
        if (std::getenv("PE_NO_GAMES") != nullptr)
            s.services.no_games = true;
        s.services.set_preferences(p);
        start(look != nullptr ? look : "", "tree-house", std::getenv("PE_CONTRAST") != nullptr);
        const std::string name = page != nullptr ? page : "home";
        if (name.find('/') != std::string::npos)
        {
            s.page("settings");
            settle(0.6f);
            s.row(name.substr(0, name.rfind('/')), name.substr(name.rfind('/') + 1));
        }
        else if (!guide)
            s.page(name.c_str());
        const auto rest = [&] {
            for (int i = 0; i < 40; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                settle(0.05f);
            }
        };
        rest();
        static constexpr std::pair<const char *, Key> kNames[] = {{"up", Key::up}, {"down", Key::down}, {"left", Key::left}, {"right", Key::right}, {"cross", Key::cross}, {"circle", Key::circle},
                                                                  {"square", Key::square}, {"triangle", Key::triangle}, {"options", Key::options}, {"r1", Key::r1}, {"l1", Key::l1}};
        const std::string all = keys != nullptr ? std::string{keys} + "," : "";
        for (std::size_t at = 0, end = 0; (end = all.find(',', at)) != std::string::npos; at = end + 1)
            for (const auto &[word, key] : kNames)
                if (all.substr(at, end - at) == word)
                    s.press({key}, 0.8f);
        rest();
        const char *const as = std::getenv("PE_AS");
        take(as != nullptr ? as : name.substr(name.rfind('/') + 1), true, false);
        std::printf("showing: %s\n", s.launcher->showing().c_str());
        return;
    }
    if (wanted != nullptr && std::strcmp(wanted, "no-art") == 0)
    {
        // Games without pictures on Home and in the Library, right after one that has them; and L2 to a game's mods and back.
        for (const std::string look : {"classic", "street-cut", "vesper-plates"})
        {
            if (const char *one = std::getenv("PE_LOOKS_ONE"); one != nullptr && look != one)
                continue;
            start(look == "classic" ? "" : look.c_str(), "tree-house");
            s.page("home");
            settle(1.0f);
            for (const char *which : {"none", "unreadable"})
            {
                s.press({Key::right}, 0.8f);
                take(look + "-home-" + which, true);
            }
            s.page("library");
            settle(1.0f);
            for (const pe::ui::Game &game : s.services.games())
            {
                if (game.name == "Kart Carnival Deluxe")
                    break;
                s.press({Key::down}, 0.3f);
            }
            s.press({Key::up}, 0.8f);
            s.press({Key::down});
            s.wait(0.06f);
            s.shoot((look + "-library-changing").c_str());
            take(look + "-library-none", true);
            s.press({Key::l2}, 0.9f);
            s.ok = s.ok && s.launcher->showing() == "mods";
            take(look + "-l2", true);
            s.press({Key::cross}, 1.0f);
            take(look + "-mod", true);
            s.press({Key::left, Key::right}, 0.6f);
            take(look + "-mod-pictures", true);
            s.press({Key::circle, Key::triangle}, 0.6f);
            take(look + "-mod-text", true);
            s.press({Key::circle, Key::circle}, 0.6f);
            s.press({Key::circle}, 0.6f);
            s.ok = s.ok && s.launcher->showing() == "library";
            // Up to the page bar, with the row it comes from; L1 on Home; a new user's character.
            s.press({Key::up, Key::up, Key::up, Key::up, Key::up, Key::up, Key::up, Key::up}, 0.3f);
            take(look + "-library-up", true);
            s.press({Key::circle}, 0.4f);
            s.page("settings");
            s.category("settings/Video");
            settle(0.6f);
            take(look + "-settings", true);
            s.press({Key::cross}, 0.8f);
            take(look + "-settings-entered", true);
            s.press({Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down}, 0.3f);
            take(look + "-settings-down", true);
            s.press({Key::circle}, 0.4f);
            s.row("settings/Appearance", "Theme");
            s.press({Key::cross}, 0.8f);
            take(look + "-looks", true);
            s.press({Key::circle, Key::circle}, 0.5f);
            s.page("home");
            settle(0.6f);
            s.press({Key::up, Key::left}, 0.5f);
            take(look + "-corner", true);
            s.press({Key::circle}, 0.3f);
            s.launcher->release(Key::l1); // (a press here holds it)
            s.press({Key::l1}, 0.8f);
            s.ok = s.ok && s.launcher->showing() == "profiles";
            take(look + "-users", true);
            s.press({Key::right, Key::cross}, 0.8f);
            for (const char *which : {"1", "2", "3", "4", "5", "6", "7"})
            {
                for (int i = 0; i < 600 && (i < 60 || s.textures.figure_state().drawn() == 0); ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    settle(0.02f);
                }
                take(look + "-character-" + which, true);
                s.press({Key::right}, 0.3f);
            }
            s.press({Key::circle, Key::r1}, 0.6f);
            s.ok = s.ok && s.launcher->showing() == "home";
            s.press({Key::square}, 0.8f);
            take(look + "-achievements", true);
            s.press({Key::circle}, 0.6f);
        }
        return;
    }
    if (wanted != nullptr && std::strcmp(wanted, "home-paint") == 0)
    {
        // Home's painted picture (PE_HOME_PAINT) in one look (PE_LOOKS_ONE): a game with only a cover, one with wide art,
        // Play, and the third game of the row; PE_LOOKS_MORE=play, motion, pages, or 1: on its way
        // to the next game and with the row below too.
        const char *const one = std::getenv("PE_LOOKS_ONE");
        const std::string look = one != nullptr ? one : "street-cut";
        start(look == "classic" ? "" : look.c_str(), "tree-house");
        s.page("home");
        const auto shot = [&](const char *what) {
            for (int i = 0; i < 12; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                settle(0.12f);
            }
            take(what, true);
        };
        shot("cover");
        s.press({Key::right}, 0.6f);
        shot("card");
        const char *const more = std::getenv("PE_LOOKS_MORE");
        if (more == nullptr)
            return;
        if (std::strcmp(more, "play") == 0)
        {
            s.press({Key::down}, 0.6f);
            shot("play");
            return;
        }
        if (std::strcmp(more, "motion") == 0)
        {
            // Run through, then a change with reduced motion.
            s.press({Key::right});
            s.wait(0.12f);
            s.press({Key::right});
            s.wait(0.05f);
            s.shoot("running");
            settle(1.0f);
            pe::ui::Preferences p = s.services.preferences();
            p.reduce_motion = true;
            s.services.set_preferences(p);
            s.restart();
            settle(2.0f);
            shot("calm");
            s.press({Key::right});
            s.wait(0.08f);
            s.shoot("calm-changing");
            return;
        }
        if (std::strcmp(more, "pages") == 0)
        {
            // Where the chosen game's own colour shows: the tenth game of the Library has a yellow cover.
            s.page("library");
            settle(1.0f);
            for (int i = 0; i < 9; ++i)
                s.press({Key::down}, 0.3f);
            shot("library");
            s.press({Key::square});
            shot("achievements-game");
            s.press({Key::circle}, 0.6f);
            s.press({Key::triangle}, 0.8f);
            shot("game-settings");
            return;
        }
        s.press({Key::down}, 0.6f);
        shot("play");
        s.press({Key::up}, 0.5f);
        s.press({Key::right}, 0.6f);
        shot("third");
        s.press({Key::left});
        s.wait(0.06f);
        s.shoot("lay");
        settle(0.8f);
        pe::ui::Preferences p = s.services.preferences();
        p.home_pictures = 0;
        s.services.set_preferences(p);
        s.restart();
        settle(2.0f);
        shot("row-below");
        return;
    }
    if (wanted != nullptr && std::strcmp(wanted, "darker") == 0)
    {
        darker_pictures(s, start, [&](const std::string &name) { const long before = low; main_pages(name); return low - before; }, take);
        if (table.file != nullptr)
            std::fclose(table.file);
        return;
    }
    if (wanted != nullptr && std::strcmp(wanted, "pages") == 0)
    {
        const char *const one = std::getenv("PE_LOOKS_ONE");
        // PE_LOOKS_ONE: one look or a part of the names of several ("street-"); PE_LOOKS_FEW: the pages that show most of it.
        const bool few = std::getenv("PE_LOOKS_FEW") != nullptr;
        for (const pe::ui::LookChoice &look : every_look())
            if (look.id[0] != 0 && (one == nullptr || std::string_view{look.id}.find(one) != std::string_view::npos))
            {
                start(look.id, "tree-house");
                (few ? main_pages : pages)(look.id);
            }
        if (table.file != nullptr)
            std::fclose(table.file);
        return;
    }
    for (const char *look : {"street-cut", "street-beat"})
        for (const pe::ui::tok::AppBackground &painting : pe::ui::tok::kBackgrounds)
        {
            const std::string name = std::string(look) + "-" + painting.id;
            const bool first = &painting == &pe::ui::tok::kBackgrounds.front();
            start(look, painting.id);
            library(name, true);
            if (!library_only)
                others(name, first);
            if (first && !check)
            {
                // The page being painted in, and a press on its way, frame by frame.
                s.page("settings");
                settle(0.8f);
                for (int i = 0; i < 2; ++i)
                    s.press({Key::l1}, i == 0 ? 0.6f : 0.0f);
                for (int i = 1; i <= 15; ++i)
                {
                    s.frame(), s.look();
                    if (i == 4 || i == 8 || i == 12)
                        s.shoot((name + "-open-mid-" + std::to_string(i)).c_str());
                }
                settle(1.0f);
                s.press({Key::up});
                for (int i = 1; i <= 10; ++i)
                {
                    s.frame(), s.look();
                    if (i == 2 || i == 5 || i == 9)
                        s.shoot((name + "-press-mid-" + std::to_string(i)).c_str());
                }
                settle(0.6f);
            }
        }
    if (!library_only)
    {
        for (const char *look : {"street-cut"}) // the player's own accent
        {
            start(look, "tree-house", false, "steel");
            library(std::string("accent-steel-") + look, true);
        }
        start("street-cut", "tree-house", true);
        library("contrast-street-cut", true);
    }
    if (low > 0)
    {
        std::fprintf(stderr, "error: %ld lines of text under 4.5:1 (looks.tsv)\n", low);
        s.ok = false;
    }
    if (table.file != nullptr)
        std::fclose(table.file);
}

// PE_SHOTS=mods: a game's Mods and cheats page, each part, a mod's page and its download.
// PE_SHOTS=nexus: a mod of the other site and its phone's code alone, in the look PE_LOOKS_ONE.
void mods_browser_pictures(Stage &s, bool nexus = false)
{
    if (const char *const one = std::getenv("PE_LOOKS_ONE"); nexus && one != nullptr)
    {
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = one;
        s.services.set_preferences(p);
    }
    s.restart();
    s.wait(1.0f);
    s.page("library");
    s.wait(1.0f);
    s.press({Key::triangle});
    s.wait(0.8f);
    s.category("game/Mods and cheats");
    s.wait(0.6f);
    s.shoot("mods_row", "game/Mods and cheats");
    s.press({Key::cross, Key::cross});
    s.wait(0.8f);
    s.shoot("mods_installed");
    s.press({Key::r1});
    s.wait(1.0f);
    // The focus frame on a picture arrives over frames that are drawn (as on the console).
    const auto arrive = [&s] {
        for (int i = 0; i < 90; ++i)
        {
            s.look();
            s.frame();
        }
    };
    arrive();
    s.shoot("mods_browse"); // the focus on the first card
    if (nexus)
    {
        s.press({Key::right, Key::cross}, 0.3f);
        s.wait(1.0f);
        arrive();
        s.shoot("nexus_page");
        s.press({Key::cross});
        s.wait(0.6f);
        s.shoot("nexus_phone");
        return;
    }
    s.press({Key::triangle});
    s.wait(0.8f);
    s.shoot("mods_filters");
    // Featured on, then down to a category and on: two chips.
    s.press({Key::down});
    s.press({Key::cross});
    for (int i = 0; i < 4; ++i)
        s.press({Key::down}, 0.1f);
    s.press({Key::cross});
    s.wait(0.5f);
    s.shoot("mods_filters_on");
    s.press({Key::circle});
    s.wait(0.8f);
    s.press({Key::up}, 0.1f); // the bar
    s.wait(0.4f);
    s.shoot("mods_bar");
    s.press({Key::up, Key::up}, 0.2f);
    s.press({Key::down});
    s.press({Key::down});
    s.press({Key::down});
    s.press({Key::right});
    s.wait(0.8f);
    arrive();
    s.shoot("mods_browse_focus"); // the third row: scrolled
    s.press({Key::cross});
    s.wait(1.0f);
    s.shoot("mods_page"); // the button has the focus
    // Up past "Other links" and the mirror to the first other source, chosen: its address and code.
    s.press({Key::up, Key::up, Key::up}, 0.2f);
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("mods_source");
    s.press({Key::cross}); // what happens next, asked
    s.wait(0.6f);
    s.shoot("mods_explain");
    s.press({Key::cross}); // several files
    s.wait(0.6f);
    s.shoot("mods_choose");
    s.press({Key::circle});
    s.wait(0.4f);
    s.press({Key::circle}); // the list again
    s.wait(0.6f);
    s.press({Key::r1});
    s.wait(0.8f);
    s.shoot("mods_cheats_empty");
    // With mods: a paused download under them, and the cheats in their list.
    s.services.mods_everywhere = true;
    s.services.has_paused_download = true;
    s.press({Key::l1, Key::l1}, 0.4f);
    s.wait(0.6f);
    s.press({Key::down, Key::down, Key::down}, 0.15f);
    s.wait(0.6f);
    s.shoot("mods_paused");
    s.press({Key::r1, Key::r1}, 0.4f);
    s.wait(0.8f);
    s.shoot("mods_cheats");
    s.press({Key::triangle});
    s.wait(0.8f);
    s.shoot("mods_cheats_show");
    s.press({Key::down, Key::cross}, 0.2f);
    s.wait(0.6f);
    s.press({Key::up}, 0.2f);
    s.wait(0.6f);
    s.shoot("mods_cheats_bar");
    // What can't be on together: on the rows, and asked before such a thing is turned on.
    s.services.sample_clashes = true;
    s.press({Key::triangle});
    s.wait(0.6f);
    s.press({Key::up, Key::cross}, 0.2f);
    s.wait(0.8f);
    s.press({Key::down, Key::down, Key::down, Key::down, Key::down, Key::down}, 0.2f);
    s.wait(0.6f);
    s.shoot("mods_clash");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("mods_clash_ask");
    s.press({Key::circle});
    s.wait(0.6f);
    s.services.sample_clashes = false;
    s.press({Key::circle});
    s.wait(0.8f);
    s.services.mods_everywhere = false;
    s.services.has_paused_download = false;
}

// PE_SHOTS=achievements: Home's and the Library's Square, the Library's count, a game's page (focus, a hidden one, the question, filter and
// sort), the page of all games and the settings. (The lists are read on a thread: each wait gives it time.)
void achievements_pictures(Stage &s)
{
    const auto read = [&s] {
        for (int i = 0; i < 40; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            s.wait(0.05f);
        }
    };
    s.services.has_home_tiles = true;
    s.restart();
    read();
    s.shoot("ach_home", "home");
    s.press({Key::square});
    read();
    s.shoot("ach_home_page", "achievements");
    s.press({Key::circle});
    s.wait(0.8f);
    s.page("library");
    read();
    s.shoot("ach_library", "library");
    s.press({Key::square});
    read();
    s.shoot("ach_page", "achievements");
    for (int i = 0; i < 5; ++i) // the sixth is hidden and not earned
        s.press({Key::down}, 0.15f);
    s.wait(0.6f);
    s.shoot("ach_page_hidden");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("ach_reveal");
    s.press({Key::circle});
    s.wait(0.6f);
    s.press({Key::down, Key::down, Key::down}, 0.15f);
    s.wait(0.6f);
    s.shoot("ach_unavailable"); // the seventh cannot be earned here
    for (int i = 0; i < 28; ++i) // on into "Not confirmed yet"
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("ach_unconfirmed");
    s.press({Key::square, Key::square});
    s.wait(0.6f);
    s.shoot("ach_closest");
    s.press({Key::triangle, Key::square});
    s.wait(0.6f);
    s.shoot("ach_earned");
    s.press({Key::circle});
    s.wait(0.8f);
    s.page("achievements", 0.3f);
    read();
    s.shoot("ach_all", "achievements");
    s.press({Key::down, Key::down}, 0.2f);
    s.wait(0.6f);
    s.shoot("ach_all_focus");
    s.restart();
    s.wait(1.0f);
    s.page("library");
    s.wait(1.0f);
    s.press({Key::triangle});
    s.wait(0.8f);
    s.category("game/Achievements");
    read();
    s.shoot("ach_game_menu", "game/Achievements");
    s.press({Key::circle});
    s.wait(0.8f);
    s.page("settings", 0.4f);
    s.wait(0.8f);
    s.category("settings/Achievements");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("ach_settings", "settings/Achievements");
    // A game without a list.
    s.restart();
    s.wait(1.0f);
    s.page("library");
    s.wait(1.0f);
    for (int i = 0; i < 11; ++i) // Tiny Harbor, the last by name
        s.press({Key::down}, 0.1f);
    read();
    s.press({Key::square});
    s.expect("library", "Square on a game without a list");
    s.press({Key::triangle});
    s.wait(0.8f);
    s.category("game/Achievements");
    s.press({Key::cross, Key::cross});
    read();
    s.shoot("ach_none");
    // The pop-up's cards as they are drawn over a game, at 1080p, on a made-up game picture.
    if (!s.dry)
        popup_picture(s, "ach_popup");
}

// PE_SHOTS=packs: the way to the packs that players made, the notice, the lists, a pack's page and its questions, one's own packs, and
// what is said when something is wrong. PE_LOOKS_ONE=<look> or classic.
void packs_pictures(Stage &s)
{
    const char *const one = std::getenv("PE_LOOKS_ONE");
    const std::string look = one != nullptr ? one : "classic";
    pe::host::FakePacks &market = s.services.market;
    pe::ui::Preferences prefs = s.services.preferences();
    prefs.surfaces = look == "classic" ? "" : look;
    prefs.theme = "slate";
    s.services.set_preferences(prefs);
    const auto settle = [&s] {
        for (int i = 0; i < 24; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            s.wait(0.05f);
        }
    };
    const auto shoot = [&](const char *name) {
        settle();
        s.shoot((look + "-" + name).c_str(), "packs");
    };
    const auto press = [&](std::initializer_list<Key> keys) { s.press(keys, 0.15f), settle(); };
    s.restart();
    settle();
    s.page("achievements");
    settle();
    s.shoot((look + "-00-achievements").c_str(), "achievements");
    press({Key::options});
    shoot("01-notice");
    press({Key::cross});
    shoot("02-popular");
    press({Key::down, Key::down});
    shoot("03-update-there");
    press({Key::cross});
    shoot("04-pack-update");
    press({Key::cross});
    shoot("05-update-asked");
    press({Key::cross});
    shoot("06-updated");
    press({Key::circle, Key::up, Key::cross, Key::down, Key::down, Key::down});
    shoot("07-pack-two-games");
    press({Key::square});
    shoot("08-report");
    press({Key::down, Key::down, Key::cross});
    shoot("09-reported");
    press({Key::cross});
    shoot("10-installed");
    press({Key::cross});
    shoot("11-remove");
    press({Key::circle, Key::circle, Key::down, Key::down});
    shoot("12-long-name");
    press({Key::down});
    shoot("13-likes");
    press({Key::down, Key::down});
    shoot("14-ours");
    // A code goes straight to its pack; words to a list.
    market.typed = "#k7q2";
    press({Key::triangle});
    shoot("15-by-code");
    press({Key::circle});
    market.typed = "harbo";
    press({Key::circle, Key::triangle});
    shoot("16-search");
    market.typed = "nothing like it";
    press({Key::triangle});
    shoot("17-search-none");
    press({Key::circle, Key::r1, Key::r1});
    shoot("18-installed-tab");
    press({Key::r1});
    shoot("19-my-packs");
    press({Key::down, Key::cross});
    shoot("20-computer");
    press({Key::cross, Key::up, Key::cross});
    shoot("21-files");
    press({Key::down, Key::cross});
    shoot("22-publish-no-name");
    market.typed = "Harbour, Again";
    press({Key::cross});
    market.trouble = "name";
    press({Key::down, Key::cross});
    shoot("23-refused");
    market.trouble = "closed";
    press({Key::cross});
    shoot("24-closed");
    market.slow = true;
    press({Key::cross});
    shoot("25-publishing");
    market.slow = false;
    settle();
    shoot("26-edit-code");
    press({Key::cross, Key::down, Key::down});
    shoot("27-mine");
    press({Key::cross});
    shoot("28-mine-menu");
    press({Key::down, Key::down, Key::cross});
    shoot("29-erase");
    press({Key::circle});
    market.files.clear();
    press({Key::up, Key::up, Key::cross});
    shoot("30-no-files");
    press({Key::circle});
    // Something is wrong, and nothing there.
    for (const char *why : {"offline", "off", "busy"})
    {
        market.trouble = why;
        press({Key::l1, Key::r1, Key::l1});
        market.trouble = why;
        press({Key::l1});
        shoot((std::string{"31-"} + why).c_str());
        press({Key::r1, Key::r1});
    }
    market.slow = true;
    press({Key::l1, Key::l1, Key::l1});
    shoot("32-reading");
    market.slow = false;
    settle();
    press({Key::circle});
    // From a game's page: its own packs first.
    s.page("achievements");
    settle();
    press({Key::cross});
    s.shoot((look + "-33-game").c_str(), "achievements");
    press({Key::options});
    shoot("34-of-game");
    press({Key::circle});
    s.expect("achievements", "back on the game's page");
}

// PE_SHOTS=reports: "Send crash reports?" on Home, a game's report from its first page to the end, what is said when it does not get
// there, and the switch in Settings; and nothing of it while the site is not open. PE_LOOKS_ONE=<look> or classic.
void reports_pictures(Stage &s)
{
    const char *const one = std::getenv("PE_LOOKS_ONE");
    const std::string look = one != nullptr ? one : "classic";
    pe::host::FakeReports &site = s.services.game_reports;
    pe::ui::Preferences prefs = s.services.preferences();
    prefs.surfaces = look == "classic" ? "" : look;
    prefs.theme = "slate";
    s.services.set_preferences(prefs);
    const auto settle = [&s] {
        for (int i = 0; i < 24; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            s.wait(0.05f);
        }
    };
    const auto shoot = [&](const char *name, const char *on = "report") {
        settle();
        s.shoot((look + "-" + name).c_str(), on);
    };
    const auto press = [&](std::initializer_list<Key> keys) { s.press(keys, 0.15f), settle(); };
    const auto settings = [&] {
        s.page("library");
        settle();
        press({Key::triangle});
    };
    // Not open yet: no question, and no way in.
    site.crashed = true;
    s.restart();
    settle(), settle();
    s.expect("home", "nothing is asked while the site is not open");
    settings();
    s.category("game/Art");
    press({Key::down});
    s.expect("game/Storage", "no category for reports while the site is not open");
    press({Key::circle, Key::circle});
    // It opens: the question comes by itself.
    site.there = true;
    s.restart();
    settle(), settle();
    shoot("01-crash-question", "crash_question");
    press({Key::down, Key::cross});
    s.expect("home", "answered");
    if (site.sends || site.crashed)
        std::fprintf(stderr, "error: No was not taken as no\n"), s.ok = false;
    // A game's report: one with mods, of which one was on the last time.
    s.services.has_mods = s.services.mods_everywhere = true;
    site.start.mods = {"60 FPS"};
    site.start.settings = std::vector<int>{0, 8};
    settings();
    s.category("game/How it runs");
    s.shoot((look + "-02-way-in").c_str(), "game/How it runs");
    press({Key::cross, Key::cross});
    shoot("03-form-empty");
    press({Key::right, Key::right});
    shoot("04-form-status");
    press({Key::down, Key::cross, Key::cross, Key::down, Key::down, Key::cross});
    shoot("05-problems");
    press({Key::circle, Key::down, Key::right, Key::right, Key::right});
    shoot("05b-when");
    press({Key::down, Key::down, Key::cross});
    shoot("06-mods");
    press({Key::circle, Key::down, Key::cross}); // frame generation was on: the row of its target comes
    press({Key::down, Key::right});
    shoot("06b-frames");
    press({Key::down, Key::cross});
    shoot("06c-settings");
    press({Key::down, Key::cross, Key::circle});
    shoot("06d-settings-said");
    press({Key::down, Key::cross});
    shoot("07-form-filled");
    site.trouble = "note", site.gone = true;
    press({Key::down, Key::cross});
    shoot("08-words-refused");
    site.slow = true;
    press({Key::down, Key::cross});
    shoot("09-sending");
    site.trouble.clear(), site.gone = false, site.slow = false;
    shoot("10-sent");
    press({Key::cross});
    s.expect("game/How it runs", "back in the game's settings");
    for (const char *why : {"offline", "daily", "blocked"})
    {
        site.trouble = why, site.gone = std::string_view{why} == "blocked";
        press({Key::cross, Key::cross, Key::right, Key::up, Key::up, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::cross});
        shoot((std::string{"11-"} + why).c_str());
        press({Key::circle});
    }
    press({Key::circle, Key::circle});
    s.page("settings");
    settle();
    s.row("settings/Diagnostics", "Send crash reports");
    settle();
    s.shoot((look + "-12-settings").c_str(), "settings/Diagnostics");
}

// PE_SHOTS=achievement-saves: a game's versions with saves of their own on the achievements pages: apart, one opened, as one
// entry, that opened, on to its second version, and the page after a save was read again. PE_LOOKS_ONE as below.
void achievement_saves_pictures(Stage &s)
{
    const auto read = [&s] {
        for (int i = 0; i < 40; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            s.wait(0.05f);
        }
    };
    s.services.has_home_tiles = true;
    const char *const one = std::getenv("PE_LOOKS_ONE");
    for (const std::string look : {"classic", "street-cut"})
    {
        if (one != nullptr && look != one)
            continue;
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look == "classic" ? "" : look;
        p.achievement_groups = false;
        s.services.set_preferences(p);
        s.services.version_saves = true;
        s.restart();
        s.wait(0.8f);
        s.page("achievements");
        read();
        s.shoot(("achsaves-" + look + "-apart").c_str(), "achievements");
        s.press({Key::down, Key::down, Key::down, Key::down, Key::cross}, 0.2f);
        read();
        s.shoot(("achsaves-" + look + "-one").c_str());
        s.press({Key::circle, Key::square}, 0.4f);
        read();
        s.shoot(("achsaves-" + look + "-group").c_str());
        s.press({Key::cross}, 0.4f);
        read();
        s.shoot(("achsaves-" + look + "-group-opened").c_str());
        s.press({Key::r2}, 0.4f);
        s.wait(0.6f);
        s.shoot(("achsaves-" + look + "-group-second").c_str());
        ++s.services.achievements_read;
        read();
        s.shoot(("achsaves-" + look + "-read-again").c_str());
        s.press({Key::circle}, 0.4f);
        s.wait(0.6f);
    }
}

// PE_SHOTS=trophies: the achievements pages with the character who carries what was won. PE_WON=<case>,<case>..: none, few, all, done, or
// counts by tier ("12-5-1-0"; a "g" before them: on a game's page); PE_LOOKS_ONE=<id>,..: those looks ("classic" too); PE_AT=<s>,<s>..: moments
// of her movement; PE_FILM=<seconds>: these at 30 a second, numbered. PE_STILL=1: motion off
// (EDEN_FIGURE_PARTS=1 and 3 must give the same); PE_HEAPS=<folder>: where laid heaps are kept.
void trophies_pictures(Stage &s)
{
    using Won = pe::host::FakeServices::Won;
    const auto parts = [](const char *name, const char *otherwise) {
        const char *const value = std::getenv(name);
        std::vector<std::string> out;
        std::string all = value != nullptr ? value : otherwise;
        for (std::size_t at = 0; at <= all.size();)
        {
            const std::size_t end = std::min(all.find(',', at), all.size());
            out.push_back(all.substr(at, end - at));
            at = end + 1;
        }
        return out;
    };
    const auto settle = [&s](float seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
        {
            if (i % 4 == 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            s.frame(), s.look();
        }
    };
    s.services.has_home_tiles = true;
    s.services.connected_controllers = 0b0011;
    for (const std::string &look : parts("PE_LOOKS_ONE", "classic,street-cut,street-beat"))
        for (const std::string &name : parts("PE_WON", "none,few,all,done"))
        {
            s.services.won = {{{14, 7, 7, 1}, {14, 7, 7, 1}}, {{12, 5, 1, 0}, {15, 8, 8, 1}}, {{7, 3, 1, 0}, {10, 5, 5, 1}}, {{5, 2, 0, 0}, {8, 4, 4, 1}},
                              {{6, 3, 2, 1}, {6, 3, 2, 1}},   {{6, 2, 0, 0}, {18, 10, 9, 1}}, {{6, 2, 2, 0}, {16, 8, 8, 1}}};
            const bool page = name != "all" && !(name[0] >= '0' && name[0] <= '9');
            if (name == "none")
                s.services.won = {Won{{0, 0, 0, 0}, {12, 6, 5, 1}}};
            else if (name == "few")
                s.services.won = {Won{{2, 1, 0, 0}, {16, 8, 8, 1}}};
            else if (name == "done")
                s.services.won.resize(1);
            else if (name != "all")
            {
                Won one{};
                std::sscanf(name.c_str() + (page ? 1 : 0), "%d-%d-%d-%d", &one.won[0], &one.won[1], &one.won[2], &one.won[3]);
                one.all = {one.won[0] + 3, one.won[1] + 2, one.won[2] + 2, std::max(1, one.won[3])};
                s.services.won = {one};
            }
            pe::ui::Preferences p = s.services.preferences();
            p.home_figure = "street";
            p.surfaces = look == "classic" ? "" : look;
            p.reduce_motion = std::getenv("PE_STILL") != nullptr;
            s.services.set_preferences(p);
            s.restart();
            settle(1.0f);
            s.page("achievements");
            settle(0.4f);
            if (page)
                s.press({Key::cross}, 0.4f);
            const auto start = std::chrono::steady_clock::now();
            const pe::gfx::Figure &figure = s.textures.figure_state();
            // (How many frames of a sixtieth of a second go by until she is there is not what the console needs: software draws here.)
            for (int i = 0; i < 4000 && !(figure.carrying() && figure.drawn() > 0) && !figure.failed(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                s.frame(), s.look();
            }
            settle(0.5f);
            std::printf("trophies %s %s: there after %d ms, %.1f MB\n", look.c_str(), name.c_str(),
                        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()),
                        static_cast<double>(figure.bytes()) / 1048576.0);
            for (const std::string &when : parts("PE_AT", "0.5"))
            {
                s.textures.figure_stand_at(std::max(0.0f, std::strtof(when.c_str(), nullptr) - 0.25f));
                settle(0.25f);
                s.shoot((look + "-" + name + "-" + when).c_str());
            }
            if (const std::string times = figure.times(); !times.empty()) // (EDEN_FIGURE_TIMES=1)
                std::printf("trophies %s %s: ms a step: %s\n", look.c_str(), name.c_str(), times.c_str());
            if (const char *film = std::getenv("PE_FILM"); film != nullptr)
                for (int i = 0; i < static_cast<int>(std::strtof(film, nullptr) * 30.0f); ++i)
                {
                    char number[16];
                    std::snprintf(number, sizeof(number), "-film-%04d", i);
                    s.frame(), s.look(), s.frame(), s.look();
                    s.shoot((look + "-" + name + number).c_str());
                }
        }
}

// PE_SHOTS=versions: a game with several versions (headless/game_versions.h): its Library row and
// details, the picker when it starts, Game settings > Versions, the editor, a rename.
void versions_pictures(Stage &s)
{
    s.services.has_versions = true;
    s.restart();
    s.wait(1.0f);
    s.page("library");
    s.wait(1.2f);
    int index = 0;
    const std::vector<pe::ui::Game> games = s.services.games();
    for (int i = 0; i < static_cast<int>(games.size()); ++i)
        if (games[static_cast<std::size_t>(i)].name == "Sky Shepherds")
            index = i;
    for (int i = 0; i < index; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.8f);
    s.shoot("versions_library");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("versions_picker");
    s.press({Key::down});
    s.wait(0.6f);
    s.shoot("versions_picker_missing");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("versions_picker_refused");
    s.press({Key::circle});
    s.wait(0.6f);
    s.press({Key::triangle});
    s.wait(0.8f);
    for (int i = 0; i < 7; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("versions_game_settings");
    s.press({Key::cross}); // into the Versions category
    s.wait(0.6f);
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("versions_list");
    s.press({Key::down, Key::down, Key::down, Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("versions_list_per_mod");
    s.press({Key::up, Key::up, Key::up, Key::up}, 0.05f);
    s.press({Key::down});
    s.wait(0.4f);
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("versions_edit");
    for (int i = 0; i < 4; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("versions_edit_dlc");
    for (int i = 0; i < 4; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("versions_edit_mods");
    s.press({Key::down, Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("versions_edit_save");
    s.press({Key::right});
    s.wait(0.6f);
    s.shoot("versions_edit_save_shared");
    s.press({Key::left});
    // Rename: back to the top, the keyboard answers.
    for (int i = 0; i < 10; ++i)
        s.press({Key::up}, 0.03f);
    s.services.typed_name = "Course pack";
    s.press({Key::cross});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    s.wait(0.6f);
    s.shoot("versions_edit_renamed");
    s.press({Key::circle});
    s.wait(0.6f);
    s.shoot("versions_list_after");
    s.press({Key::square});
    s.wait(0.4f);
    s.shoot("versions_remove_ask");
    // Down to its save data, then Right: only versions with the same update share save data.
    s.press({Key::down});
    s.wait(0.4f);
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("versions_edit_other");
    // A PS5 home screen tile of the game: the launcher opens with the picker over Home.
    s.restart();
    for (const pe::ui::Game &game : games)
        if (game.name == "Sky Shepherds")
            s.launcher->ask_version(game.file);
    s.wait(1.2f);
    s.shoot("versions_tile_picker");
    preview_start_memory(s, games.front().file);
    // Which mods and DLC fit which update (headless/content_compat.h): the 2.2.0 version in the
    // editor (Storm Isles needs 3.0.0), then 3.1.0 chosen, which its Starter pack (cheats for
    // 2.2.0) does not fit: asked, then switched with it turned off.
    s.press({Key::triangle});
    s.wait(0.8f);
    s.press({Key::down, Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("versions_compat_edit");
    s.press({Key::left});
    s.wait(0.6f);
    s.shoot("versions_compat_update_ask");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("versions_compat_switched");
    for (int i = 0; i < 5; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("versions_compat_mods");
    // A mod made for another update is not turned on there.
    s.press({Key::down});
    s.press({Key::down});
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("versions_compat_mod_refused");
    // The game's Mods screen: each mod with what it works with, against the update the versions
    // following the game's Mods settings start with.
    s.restart();
    s.wait(1.0f);
    s.page("library");
    s.wait(1.2f);
    int at = 0;
    for (int i = 0; i < static_cast<int>(games.size()); ++i)
        if (games[static_cast<std::size_t>(i)].name == "Sky Shepherds")
            at = i;
    for (int i = 0; i < at; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.press({Key::triangle});
    s.wait(0.8f);
    for (int i = 0; i < 6; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.4f);
    s.shoot("versions_compat_settings_row");
    s.press({Key::cross}); // into the Mods category
    s.wait(0.6f);
    s.press({Key::cross}); // its Mods row: the Mods screen
    s.wait(0.8f);
    s.shoot("versions_compat_mods_screen");
    s.press({Key::down});
    s.press({Key::triangle});
    s.wait(0.6f);
    s.shoot("versions_compat_works_with");
}

// PE_SHOTS=p3: the fixes of round 3. compat: a version following the game's Mods settings with
// a mod said to work with another update (as CTGPDX with 3.0.3 when 4.0.1 starts): the start
// leaves it out, so the editor and the Mods screen show it faded with why. rows: the Update
// picker (one-line rows centred, the "Current" tag on the row's middle), and rows whose ">" now
// follows what Cross does.
void p3_pictures(Stage &s)
{
    s.services.has_versions = true;
    s.restart();
    const std::vector<pe::ui::Game> games = s.services.games();
    std::uint64_t title = 0;
    int index = 0;
    for (int i = 0; i < static_cast<int>(games.size()); ++i)
        if (games[static_cast<std::size_t>(i)].name == "Sky Shepherds")
        {
            index = i;
            title = games[static_cast<std::size_t>(i)].title_id;
        }
    // Sharper textures: on in the game's Mods settings, said to work with 2.2.0 only.
    s.services.set_mod_enabled(title, "Sharper textures", true);
    pe::ui::WorksWith works;
    works.updates = {(2u << 26) | (2u << 20)};
    s.services.set_mod_works_with(title, "Sharper textures", works);
    s.wait(1.0f);
    s.press({Key::r1});
    s.wait(1.2f);
    for (int i = 0; i < index; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.press({Key::triangle});
    s.wait(0.8f);
    s.shoot("p3_game_settings");
    for (int i = 0; i < 7; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.press({Key::cross});
    s.wait(0.6f);
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("p3_versions_list");
    // The first version: 3.1.0, following the game's Mods settings (Triangle edits it).
    s.press({Key::up});
    s.wait(0.4f);
    s.press({Key::triangle});
    s.wait(0.8f);
    s.shoot("p3_editor_version");
    s.press({Key::right});
    s.wait(0.6f);
    s.press({Key::down, Key::down}, 0.05f);
    s.wait(0.4f);
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("p3_update_picker");
    s.press({Key::down});
    s.wait(0.6f);
    s.shoot("p3_update_picker_moved");
    s.press({Key::circle});
    s.wait(0.6f);
    s.press({Key::left});
    s.wait(0.4f);
    s.press({Key::down});
    s.wait(0.6f);
    s.shoot("p3_editor_dlc_column");
    s.press({Key::down});
    s.wait(0.6f);
    s.press({Key::right});
    s.wait(0.6f);
    s.shoot("p3_editor_mods_follow");
    s.press({Key::down, Key::down, Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("p3_editor_mods_left_out");
    s.press({Key::cross});
    s.wait(0.4f);
    s.shoot("p3_editor_mods_refused");

    // Video's tabs on L2/R2, frame by frame: the pill glides, the rows come in from that side.
    s.services.has_versions = false;
    s.every_frame = true;
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.0f);
    s.wait(1.0f);
    s.press({Key::cross});
    s.wait(0.8f);
    s.press({Key::down, Key::down}, 0.1f);
    s.wait(0.5f);
    s.shoot("p3_tabs_picture");
    const auto strip = [&](Key key, const char *what) {
        s.press({key});
        for (int i = 0; i < 8; ++i)
        {
            char name[48];
            std::snprintf(name, sizeof name, "p3_tabs_%s_%d", what, i);
            s.shoot(name);
            s.wait(0.04f);
        }
        s.wait(0.5f);
    };
    strip(Key::r2, "right");
    s.shoot("p3_tabs_quality");
    strip(Key::r2, "right2");
    strip(Key::l2, "left");
    s.every_frame = false;
}

// PE_SHOTS=p3home: Home driven as a player does: along the whole row to its last game and once
// more (it stops), back, quick presses (the row keeps up, the card follows), up to the page bar
// and down again, to Play and back, a game started and the launcher opened again after it.
void p3_home_pictures(Stage &s)
{
    s.every_frame = true;
    pe::ui::Preferences p = s.services.preferences();
    p.home_pictures = 1;
    s.services.set_preferences(p);
    s.restart(true);
    s.wait(3.0f);
    s.shoot("p3h-start");
    const int count = static_cast<int>(s.services.games().size());
    for (int i = 1; i < count; ++i)
        s.press({Key::right}, 0.35f);
    s.wait(0.6f);
    s.shoot("p3h-last");
    s.press({Key::right}, 0.4f);
    s.shoot("p3h-last-stops");
    // Quick presses back: frames while the row catches up.
    for (int i = 0; i < 4; ++i)
        s.press({Key::left}, 0.06f);
    for (int f = 0; f < 6; ++f)
    {
        char name[32];
        std::snprintf(name, sizeof name, "p3h-quick-f%d", f);
        s.shoot(name);
        s.wait(0.05f);
    }
    s.wait(0.6f);
    s.shoot("p3h-quick-settled");
    s.press({Key::up}, 0.5f);
    s.shoot("p3h-page-bar");
    s.press({Key::down}, 0.5f);
    s.shoot("p3h-back-on-card");
    s.press({Key::down}, 0.5f);
    s.shoot("p3h-play");
    s.press({Key::right}, 0.5f);
    s.shoot("p3h-game-settings");
    s.press({Key::up}, 0.5f);
    s.shoot("p3h-card-again");
    s.press({Key::cross}, 1.0f);
    s.shoot("p3h-starting");
    // The game ran; the launcher opens again (as after a game on the console).
    s.restart(false);
    s.wait(2.0f);
    s.shoot("p3h-returned");
    s.every_frame = false;
}

// PE_SHOTS=presets: Settings > Video with its Preset row and the overlay's render size switch,
// the presets' cards (moving highlights, Cross chooses), and a game's own with a recommendation.
void presets_pictures(Stage &s)
{
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.6f);
    s.wait(1.0f);
    s.press({Key::down}); // Video
    s.wait(0.6f);
    s.shoot("presets_settings_category");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("presets_video_dialog");
    s.press({Key::cross}); // the Preset row
    s.wait(0.8f);
    s.shoot("presets_settings_cards");
    s.press({Key::right});
    s.wait(0.5f);
    s.shoot("presets_settings_highlight");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("presets_settings_chosen");
    s.press({Key::circle});
    s.wait(0.6f);
    s.shoot("presets_video_after");
    for (int i = 0; i < 17; ++i)
        s.press({Key::down}, 0.04f);
    s.wait(0.6f);
    s.shoot("presets_overlay_render_size");
    s.press({Key::circle});
    s.wait(0.5f);
    // A game's own: the first sample game has a measurement of its last session (High).
    s.restart();
    s.wait(1.0f);
    s.page("library");
    s.wait(1.2f);
    const std::vector<pe::ui::Game> games = s.services.games();
    for (const std::uint64_t title : {0x0100A00000001000ull, 0x0100A00000011000ull})
    {
        int at = 0;
        for (int i = 0; i < static_cast<int>(games.size()); ++i)
            if (games[static_cast<std::size_t>(i)].title_id == title)
                at = i;
        s.restart();
        s.wait(1.0f);
        s.page("library");
        s.wait(1.2f);
        for (int i = 0; i < at; ++i)
            s.press({Key::down}, 0.05f);
        s.wait(0.6f);
        s.press({Key::triangle});
        s.wait(0.8f);
        s.press({Key::down}); // Video
        s.wait(0.3f);
        s.press({Key::cross});
        s.wait(0.8f);
        const std::string tag = title == 0x0100A00000001000ull ? "measured" : "tested";
        s.shoot(("presets_game_video_" + tag).c_str());
        s.press({Key::cross});
        s.wait(0.8f);
        s.shoot(("presets_game_cards_" + tag).c_str());
        if (tag == "measured")
        {
            s.press({Key::right, Key::right, Key::right});
            s.wait(0.5f);
            s.press({Key::cross});
            s.wait(0.6f);
            s.shoot("presets_game_chosen_high");
            s.press({Key::circle});
            s.wait(0.6f);
            s.shoot("presets_game_video_after");
        }
    }
}

// A list dialog of each length by itself (normal and Larger text), over the hint bar it must not
// reach: it grows with its rows and scrolls only past the screen's safe area.
void list_dialog_pictures(Stage &s)
{
    const pe::ui::Backdrop backdrop{};
    for (const bool large : {false, true})
    {
        pe::ui::Preferences p = s.services.preferences();
        p.large_text = large;
        s.services.set_preferences(p);
        s.restart();
        s.wait(0.5f);
        for (const int count : {3, 6, 8, 20})
            for (const bool two : {true, false})
            {
                pe::ui::ListDialog dialog;
                dialog.open(count, 0);
                for (int i = 0; i < 60; ++i)
                    dialog.update(1.0f / 60.0f);
                std::vector<pe::ui::DialogRow> rows(static_cast<std::size_t>(count));
                for (int i = 0; i < count; ++i)
                {
                    rows[static_cast<std::size_t>(i)].title = "A row of the list";
                    if (two)
                        rows[static_cast<std::size_t>(i)].detail = "A line of help about it.";
                    rows[static_cast<std::size_t>(i)].tick = i % 2;
                }
                static constexpr pe::ui::Hint kHints[] = {{pe::ui::Pad::cross, "Choose"}, {pe::ui::Pad::circle, "Back"}};
                s.list.clear();
                pe::ui::Canvas c{s.list, s.fonts, s.textures, backdrop, 0.0f};
                pe::ui::draw_hint_bar(c, kHints);
                dialog.draw(c, "A list", "What it is about", rows, kHints);
                s.batch.sync_font_texture(s.fonts.texture, *s.fonts.font);
                glClear(GL_COLOR_BUFFER_BIT);
                s.batch.draw(s.list, pe::gfx::fit_viewport(s.width, s.height), s.width, s.height);
                glReadPixels(0, 0, s.width, s.height, GL_RGBA, GL_UNSIGNED_BYTE, s.pixels.data());
                const std::string path = s.output + "/music_list_" + std::to_string(count) + (two ? "_two" : "_one") +
                                         (large ? "_large" : "") + ".png";
                s.ok = stbi_write_png(path.c_str(), s.width, s.height, 4, s.pixels.data(), s.width * 4) != 0 && s.ok;
            }
    }
}

// PE_SHOTS=updates: Settings > Updates in each of its states, the channel's choices, and the offer a
// check the player asked for puts before them.
void update_pictures(Stage &s)
{
    using State = pe::ui::UpdateCheck::State;
    const auto rows = [&s](const char *name, int channel, State state, const char *version, const char *when) {
        pe::ui::Preferences p = s.services.preferences();
        p.update_channel = channel;
        s.services.set_preferences(p);
        s.services.update_checked = {state, version, when};
        s.restart();
        s.wait(1.0f);
        s.page("settings", 0.6f);
        s.wait(0.6f);
        s.category("settings/Updates");
        s.press({Key::cross});
        s.wait(0.8f);
        s.shoot(name);
    };
    rows("updates-beta-never", UPDATE_CHANNEL_BETA, State::never, "", "");
    rows("updates-beta-current", UPDATE_CHANNEL_BETA, State::up_to_date, "", "2026-12-26 18:05");
    s.press({Key::down});
    s.press({Key::cross});
    s.wait(0.3f);
    s.shoot("updates-beta-checking");
    s.ok = s.services.update_checks_asked == 1 && s.ok;
    rows("updates-stable-none", UPDATE_CHANNEL_STABLE, State::no_release, "", "2026-12-26 18:05");
    rows("updates-stable-ahead", UPDATE_CHANNEL_STABLE, State::ahead, "1.000.040", "2026-12-26 18:05");
    rows("updates-failed", UPDATE_CHANNEL_BETA, State::failed, "", "2026-12-25 09:12");
    rows("updates-available", UPDATE_CHANNEL_BETA, State::available, "1.000.060", "2026-12-26 18:05");
    // No stable release yet: Stable is shown and cannot be chosen.
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("updates-channel-choices");
    s.press({Key::down, Key::cross});
    s.wait(0.4f);
    s.shoot("updates-channel-blocked-pressed");
    s.ok = s.services.preferences().update_channel == UPDATE_CHANNEL_BETA && s.ok;
    s.press({Key::circle});
    s.wait(0.6f);
    // The first one is out: said once, and Stable can be chosen.
    s.services.update_checked.stable_available = true;
    s.services.stable_note = true;
    s.wait(1.5f);
    s.shoot("updates-stable-note");
    s.press({Key::cross});
    s.wait(0.8f);
    s.press({Key::down});
    s.wait(0.4f);
    s.shoot("updates-channel-choices-stable");
    s.press({Key::cross});
    s.wait(0.8f);
    s.ok = s.services.preferences().update_channel == UPDATE_CHANNEL_STABLE && s.ok;
    s.wait(10.0f);
    // Back from a game, the player looks: the offer comes to them.
    s.services.update_version = "v1.000.060";
    s.services.update_asked = true;
    s.wait(2.0f);
    s.shoot("updates-offer-asked");
    s.services.update_asked = false;
}

// PE_SHOTS=music: Settings > Audio's music rows: Home music and Menu music (lists with a check badge
// on what is on, all three of the app's pieces at first; Cross switches a row and the list stays;
// all off is silence), Music volume, which waits while both are silent, About and Credits.
// PE_SHOTS=bg: the pages on two app backgrounds, the chooser, the setup guide's steps for them and
// Credits.
void background_pictures(Stage &s)
{
    s.every_frame = true;
    for (const std::string picture : {"tree-house", "village-in-the-air"})
    {
        pe::ui::Preferences p = s.services.preferences();
        p.app_background = picture;
        s.services.set_preferences(p);
        s.restart();
        s.wait(1.6f);
        s.shoot((picture + "-1-home").c_str());
        s.page("library", 1.0f);
        s.shoot((picture + "-2-library").c_str());
        s.page("settings", 1.0f);
        s.shoot((picture + "-3-settings").c_str());
        s.page("credits", 1.0f);
        s.shoot((picture + "-4-credits").c_str(), "credits");
        s.page("about", 1.0f);
        s.shoot((picture + "-5-about").c_str(), "about");
    }
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.6f);
    s.row("settings/Appearance", "App background");
    s.press({Key::cross}, 0.8f);
    s.shoot("chooser", "settings/Appearance");

    pe::ui::Preferences p = s.services.preferences();
    p.app_background = "tree-house";
    p.new_install = true;
    p.introduced.clear();
    s.services.set_preferences(p);
    s.restart(true);
    s.wait(1.8f);
    s.press({Key::r1}, 0.9f);
    s.shoot("setup-app-background", "setup");
    s.press({Key::r1}, 0.9f);
    s.press({Key::down, Key::down}, 0.3f);
    s.shoot("setup-home-music", "setup");
    s.press({Key::r1}, 0.9f);
    s.shoot("setup-menu-music", "setup");

    p = s.services.preferences();
    p.new_install = false;
    p.introduced.assign(std::begin(pe::ui::kSetupSteps), std::end(pe::ui::kSetupSteps));
    p.shown_choices = {{"app-background", {"tree-house", "village-in-the-air", "low-tide-island"}}};
    s.services.set_preferences(p);
    s.restart(true);
    s.wait(1.8f);
    s.shoot("setup-new-choice", "setup");
}

void music_pictures(Stage &s)
{
    s.every_frame = true; // (badges and lists move as they are drawn)
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.6f);
    s.wait(1.0f);
    s.press({Key::down, Key::down}); // Audio
    s.wait(0.6f);
    s.press({Key::cross});
    s.wait(0.8f);
    for (int i = 0; i < 4; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("music_rows");
    s.press({Key::down, Key::cross}); // Home music
    s.wait(0.8f);
    s.shoot("music_home_list");
    const bool still_default = s.services.preferences().home_pieces == 7;
    s.press({Key::cross}, 0.06f); // Happy Dance off: going
    s.shoot("music_home_unticking");
    s.wait(0.6f);
    const bool unticked = s.services.preferences().home_pieces == 6;
    s.shoot("music_home_unticked");
    s.press({Key::cross}, 0.12f); // on again: popping
    s.shoot("music_home_ticking");
    s.wait(0.6f);
    for (int i = 0; i < 3; ++i) // to PS5 Settings, alone
        s.press({Key::down}, 0.05f);
    s.press({Key::cross});
    s.wait(0.6f);
    const bool alone = s.services.preferences().home_pieces == 0 && s.services.preferences().home_music == 3;
    s.shoot("music_home_alone");
    s.press({Key::cross}); // and off: silence
    s.wait(0.6f);
    const bool silent = s.services.preferences().home_pieces == 0 && s.services.preferences().home_music == 0;
    s.press({Key::circle});
    s.wait(0.6f);
    s.shoot("music_home_off");
    // The menus silent too: Music volume waits.
    s.press({Key::down, Key::cross});
    s.wait(0.6f);
    for (int i = 0; i < 3; ++i) // all three pieces off
    {
        s.press({Key::cross}, 0.3f);
        s.press({Key::down}, 0.05f);
    }
    s.press({Key::circle});
    s.wait(0.6f);
    s.press({Key::down});
    s.wait(0.6f);
    s.shoot("music_volume_waits");
    const pe::ui::Preferences after = s.services.preferences();
    if (!still_default || !unticked || !alone || !silent || after.menu_pieces != 0 || after.menu_music != 0)
    {
        std::fprintf(stderr, "error: music rows: default=%d unticked=%d alone=%d silent=%d menu=%d/%d\n",
                     still_default, unticked, alone, silent, after.menu_pieces, after.menu_music);
        s.ok = false;
    }
    // Credits and About.
    s.restart();
    s.wait(1.0f);
    s.page("credits", 0.8f);
    s.shoot("music_credits", "credits");
    for (int i = 0; i < 12; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.6f);
    s.shoot("music_credits_end", "credits");
    s.press({Key::r1});
    s.wait(0.8f);
    s.shoot("music_about", "about");
    s.press({Key::circle});
    s.wait(0.8f);
}

void focus_pictures(Stage &s)
{
    s.every_frame = true;
    s.restart();
    s.wait(3.0f);
    s.shoot("ui-home-launch");
    s.press({Key::right});
    s.wait(0.07f);
    s.shoot("ui-home-to-details-mid");
    s.wait(0.6f);
    s.shoot("ui-home-details");
    s.press({Key::down});
    s.wait(0.07f);
    s.shoot("ui-home-to-recent-mid");
    s.wait(0.6f);
    s.shoot("ui-home-recent");
    s.press({Key::right});
    s.wait(0.07f);
    s.shoot("ui-home-recent-right-mid");
    s.wait(0.6f);
    s.shoot("ui-home-recent-right");

    s.restart();
    s.wait(1.0f);
    s.page("library");
    s.wait(1.2f);
    s.shoot("ui-library");
    s.press({Key::down});
    s.wait(0.07f);
    s.shoot("ui-library-down-mid");
    s.wait(0.6f);
    for (int i = 0; i < 7; ++i)
        s.press({Key::down}, 0.3f);
    s.wait(0.6f);
    s.shoot("ui-library-at-edge");
    s.press({Key::down}); // the list scrolls a row under the highlight
    s.wait(0.05f);
    s.shoot("ui-library-scroll-mid1");
    s.wait(0.05f);
    s.shoot("ui-library-scroll-mid2");
    s.wait(0.6f);
    s.shoot("ui-library-scrolled");
    s.press({Key::down, Key::down, Key::down}); // fast presses: it turns toward each new row
    s.wait(0.07f);
    s.shoot("ui-library-fast-mid");
    s.wait(0.8f);
    s.restart();
    s.wait(1.0f);
    s.page("library");
    s.wait(1.2f);
    s.press({Key::up}); // from the first row to the last (the list wraps)
    s.wait(0.07f);
    s.shoot("ui-library-wrap-mid");
    s.wait(0.8f);
    s.shoot("ui-library-wrapped");
}

// PE_SHOTS=motion: the Library's highlight frame by frame after a press, with the old spring
// ("before") and the focus snap ("after"), for the motion strips; then the curves
// (components_preview.cpp).
void motion_strip_pictures(Stage &s)
{
    s.every_frame = true;
    for (const bool legacy : {true, false})
    {
        pe::ui::motion_spec::legacy_spring() = legacy;
        const std::string tag = legacy ? "before" : "after";
        const auto frames = [&](const char *what, int count)
        {
            for (int f = 0; f <= count; ++f)
            {
                if (f > 0)
                    s.wait(1.0f / 60.0f);
                char name[96];
                std::snprintf(name, sizeof name, "ui2-%s-%s-mid-f%02d", tag.c_str(), what, f);
                s.shoot(name);
            }
        };
        s.restart();
        s.wait(1.0f);
        s.page("library");
        s.wait(1.2f);
        s.press({Key::down}); // a row down (press() runs its first frame)
        frames("down", 16);
        s.wait(0.6f);
        for (int i = 0; i < 4; ++i)
            s.press({Key::down}, 0.4f);
        s.wait(0.6f);
        s.press({Key::down}); // at the window's edge: the list scrolls under the highlight
        frames("scroll", 16);
        s.wait(0.6f);
        s.restart();
        s.wait(3.0f);
        s.press({Key::right}); // Home: Launch game -> Game details
        frames("home", 16);
    }
    pe::ui::motion_spec::legacy_spring() = false;
}

// PE_SHOTS=lift_nofill: Lift frame by frame with the focus fill (before) and without it (after):
// the Library a row down and Home's Launch game -> Game details. Named ln-<tag>-<what>-f<frame>.
void lift_nofill_pictures(Stage &s)
{
    s.every_frame = true;
    pe::ui::Preferences p = s.services.preferences();
    p.focus_motion = "lift";
    s.services.set_preferences(p);
    for (const bool before : {true, false})
    {
        pe::ui::motion_spec::legacy_fill() = before;
        const char *tag = before ? "before" : "after";
        const auto frames = [&](const char *what, int count)
        {
            for (int f = 0; f <= count; ++f)
            {
                if (f > 0)
                    s.wait(1.0f / 60.0f);
                char name[96];
                std::snprintf(name, sizeof name, "ln-%s-%s-f%02d", tag, what, f);
                s.shoot(name);
            }
        };
        s.restart();
        s.wait(1.0f);
        s.page("library");
        s.wait(1.2f);
        s.press({Key::down});
        frames("down", 24);
        s.restart();
        s.wait(3.0f);
        s.press({Key::right}); // Launch game -> Game details
        frames("home", 24);
        s.wait(0.6f);
        s.press({Key::down}); // to the tiles
        s.wait(0.8f);
        s.press({Key::right}); // along the tiles
        frames("tiles", 24);
    }
    pe::ui::motion_spec::legacy_fill() = false;
}

// PE_SHOTS=glow: the focus at rest in its two variants (motion_spec::FocusRest: still, the
// default, and breathe), 7 s of Home at 15 pictures a second: the row sliding twice, down to Play,
// across to Game settings, back up to the card, then resting there. Named gl-<variant>-f<frame>.
void glow_pictures(Stage &s)
{
    s.every_frame = true;
    pe::ui::Preferences p = s.services.preferences();
    p.focus_motion = "lift";
    p.home_pictures = 1;
    s.services.set_preferences(p);
    for (const pe::ui::FocusRest rest : {pe::ui::FocusRest::still, pe::ui::FocusRest::breathe})
    {
        pe::ui::motion_spec::rest() = rest;
        s.restart();
        s.wait(3.0f);
        for (int f = 0; f < 105; ++f)
        {
            switch (f)
            {
            case 3:
            case 12:
                s.launcher->press(Key::right);
                break;
            case 20:
                s.launcher->press(Key::down);
                break;
            case 25:
                s.launcher->press(Key::right);
                break;
            case 30:
                s.launcher->press(Key::up);
                break;
            default:
                break;
            }
            char name[64];
            std::snprintf(name, sizeof name, "gl-%s-f%03d", rest == pe::ui::FocusRest::still ? "still" : "breathe", f);
            s.shoot(name);
            s.wait(1.0f / 15.0f);
        }
    }
    pe::ui::motion_spec::rest() = pe::ui::FocusRest::still;
    s.every_frame = false;
}

// PE_SHOTS=glint: the focus glint (motion.hpp FocusGlint) on Home's card, Lift, in each setting (P3
// ring_light, P2 ring, off): the row slides from the game before (the focus arriving) and the card
// rests 8.5 s, 20 pictures a second, on bright key art (Kart Carnival) and dark (Starfall a 3D platform game);
// then the ring and light with reduce motion (at rest). Named gp-<P3|P2|off|calm>-<bright|dark>-fNNN
// (frames at 60 a second since the press).
void glint_pictures(Stage &s)
{
    s.every_frame = true;
    static constexpr const char *kNames[] = {"P3", "P2", "off", "calm"};
    for (int v = 0; v < 4; ++v)
    {
        pe::ui::Preferences p = s.services.preferences();
        p.focus_motion = "lift";
        p.home_pictures = 1;
        p.focus_glint = v == 3 ? 0 : v;
        p.reduce_motion = v == 3;
        s.services.set_preferences(p);
        s.restart();
        s.wait(3.0f);
        for (const char *what : {"bright", "dark"})
        {
            s.launcher->press(Key::right);
            for (int f = 0; f <= (v >= 2 ? 60 : 510); ++f)
            {
                if (f % 3 == 0)
                {
                    char name[96];
                    std::snprintf(name, sizeof name, "gp-%s-%s-f%03d", kNames[v], what, f);
                    s.shoot(name);
                }
                s.frame();
            }
        }
    }
    pe::ui::Preferences p = s.services.preferences();
    p.focus_glint = 0;
    p.reduce_motion = false;
    s.services.set_preferences(p);
    s.every_frame = false;
}

// PE_SHOTS=space: games and mods made to take less room (pe/ui/space.cpp) and the screen of a long job (pe/ui/job.cpp): a
// game's Storage category, the question, the work, during which nothing else can be reached, Cancel, its end; no room; a
// game's mods; one that was interrupted, at the next start; Settings > Game files; a game that is only measured.
void space_pictures(Stage &s)
{
    using pe::ui::JobStage;
    s.every_frame = true;
    s.services.mods_everywhere = true;
    s.restart();
    s.wait(1.0f);
    s.page("library", 1.0f);
    s.press({Key::triangle}, 0.8f);
    for (int i = 0; i < 13; ++i)
        s.press({Key::down}, 0.08f);
    s.press({Key::cross}, 0.8f);
    s.expect("game/Storage", "the fourteenth category");
    s.shoot("space-1-game");
    s.press({Key::cross}, 0.8f);
    s.expect("job", "the question");
    s.shoot("space-2-question");
    s.press({Key::circle}, 0.8f);
    s.expect("game/Storage", "not now");
    s.press({Key::cross}, 0.8f);
    s.press({Key::up}, 0.2f);
    s.press({Key::cross}, 0.8f);
    s.expect("job", "the job");
    s.shoot("space-3-working");
    // Whatever is pressed, it stays, and no game starts. (Its own question, whether to cancel, is answered with Continue.)
    static constexpr Key kKeys[] = {Key::cross, Key::square, Key::triangle, Key::options, Key::l1, Key::r1, Key::up, Key::left,
                                    Key::right, Key::l2, Key::r2, Key::touchpad, Key::cross, Key::circle, Key::circle};
    for (int round = 0; round < 12; ++round)
        for (const Key key : kKeys)
        {
            s.press({key});
            s.expect("job", "nothing else can be reached");
        }
    if (!s.launcher->selected_game().empty() || s.services.job.stage != JobStage::running)
    {
        std::fprintf(stderr, "error: a game was started, or the job ended\n");
        s.ok = false;
    }
    s.wait(0.5f);
    s.press({Key::cross}, 0.8f);
    s.shoot("space-4-cancel");
    s.press({Key::down}, 0.2f);
    s.press({Key::cross}, 0.8f);
    s.shoot("space-5-cancelled");
    s.press({Key::cross}, 0.8f);
    s.expect("game/Storage", "back where it was asked for");
    s.press({Key::cross}, 0.8f);
    s.services.job.possible = false;
    s.services.job.missing = 1900000000ull;
    s.press({Key::up}, 0.5f);
    s.shoot("space-6-no-room");
    s.press({Key::circle}, 0.8f);
    s.press({Key::circle}, 0.4f);
    for (int i = 0; i < 7; ++i)
        s.press({Key::up}, 0.08f);
    s.press({Key::cross}, 0.8f);
    s.press({Key::down, Key::down}, 0.2f);
    s.shoot("space-7-mods");
    s.press({Key::cross}, 0.8f);
    s.expect("space", "the list of mods");
    s.press({Key::cross}, 0.8f);
    s.shoot("space-8-mods-all");
    s.press({Key::cross}, 0.8f);
    s.expect("job", "the question for the mods");
    s.shoot("space-9-mods-question");
    s.services.job.stage = JobStage::none;
    s.wait(0.5f);
    // The next start after an interruption.
    s.services.job = {};
    s.services.job.stage = JobStage::interrupted;
    s.services.job.name = "Sky Shepherds";
    s.services.job.can_continue = true;
    s.restart();
    s.wait(3.0f);
    s.expect("job", "asked at the start");
    s.shoot("space-10-interrupted");
    s.press({Key::circle}, 0.8f);
    s.expect("home", "not now");
    s.page("settings", 0.0f);
    s.wait(1.0f);
    for (int i = 0; i < 10; ++i)
        s.press({Key::down}, 0.08f);
    s.press({Key::cross}, 0.8f);
    s.expect("settings/Game files", "the category with every game that can be made smaller");
    s.shoot("space-13-settings-files");
    s.press({Key::down}, 0.2f);
    s.press({Key::cross}, 0.8f);
    s.expect("job", "gone on with from the menu");
    s.press({Key::circle}, 0.8f);
    s.expect("settings/Game files", "Back leads to Settings");
    // A game with its updates in files of their own: only measured.
    s.services.has_versions = true;
    s.restart();
    s.wait(1.0f);
    s.page("library", 1.0f);
    for (const pe::ui::Game &game : s.services.games())
    {
        if (game.name == "Sky Shepherds")
            break;
        s.press({Key::down}, 0.05f);
    }
    s.wait(0.5f);
    s.press({Key::triangle}, 0.8f);
    for (int i = 0; i < 13; ++i)
        s.press({Key::down}, 0.08f);
    s.press({Key::cross}, 0.8f);
    s.expect("game/Storage", "a game with updates");
    s.shoot("space-11-measure");
    s.press({Key::cross}, 0.8f);
    s.expect("game/Storage", "it is measured at once");
    s.shoot("space-12-measuring");
    // Measured: made one file. That: its old files, then an update of it.
    s.services.stop_space_job();
    s.services.measured = true;
    s.wait(0.5f);
    s.shoot("space-14-measured");
    s.press({Key::cross}, 0.8f);
    s.expect("job", "the question before it");
    s.shoot("space-15-join");
    s.press({Key::circle}, 0.8f);
    s.services.one_file = s.services.old_there = true;
    s.press({Key::circle}, 0.5f);
    s.press({Key::cross}, 0.8f);
    s.shoot("space-16-old-files-row");
    s.press({Key::cross}, 0.8f);
    s.expect("space", "the old files");
    s.shoot("space-17-old-files");
    s.press({Key::circle}, 0.8f);
    s.services.old_there = false;
    s.press({Key::circle}, 0.5f);
    s.press({Key::cross}, 0.8f);
    s.press({Key::cross}, 0.8f);
    s.expect("space", "which update");
    s.shoot("space-18-updates");
    s.press({Key::down}, 0.2f);
    s.press({Key::cross}, 0.8f);
    s.shoot("space-19-update");
    s.press({Key::up}, 0.2f);
    s.press({Key::cross}, 0.8f);
    s.expect("job", "the question before it is taken out");
    // Moved to a drive: which one, what of it, and what of a name that is there already.
    s.press({Key::circle}, 0.8f);
    s.services.drive_there = true;
    s.press({Key::circle}, 0.5f);
    s.press({Key::cross}, 0.8f);
    s.press({Key::down}, 0.3f);
    s.shoot("space-20-move-row");
    s.press({Key::cross}, 0.8f);
    s.expect("space", "where to");
    s.shoot("space-21-move-to");
    s.press({Key::cross}, 0.8f);
    s.shoot("space-22-move-what");
    s.press({Key::cross}, 0.8f);
    s.shoot("space-23-move-same");
    s.press({Key::up}, 0.2f); // (Don't move this one)
    s.press({Key::up}, 0.2f);
    s.press({Key::cross}, 0.8f); // Keep both
    s.shoot("space-24-move-same-mod");
    s.press({Key::up}, 0.2f);
    s.press({Key::cross}, 0.8f); // the mod stays
    s.expect("job", "the question before it is moved");
    s.shoot("space-25-move-job");
    if (s.services.moved.size() != 2 || s.services.moved[0].same != pe::ui::MoveItem::Same::both)
        s.expect("moved", "the game under another name and its update, not the mod");
}

// PE_SHOTS=art: Game settings > Art (art.cpp, settings_model.cpp) with the samples' art
// (fake_services.hpp): Home's quiet line for a game whose art needs a choice (Echoes of the Valley:
// no clear SteamGridDB game; Kart Carnival Deluxe: its cards too close to call); Cafe Nocturne's Art
// category, Try another card, the upload screen with its QR code, a picture arrived, Reset to
// automatic; the unsure and the unclear games, which open on Art, and the game chosen.
void art_pictures(Stage &s)
{
    s.every_frame = true;
    s.restart();
    s.wait(3.0f);
    s.shoot("art-home-unclear-game");
    s.press({Key::right}, 1.0f);
    s.shoot("art-home-unsure-card");
    s.restart();
    s.wait(1.0f);
    s.page("library", 1.0f);
    s.press({Key::triangle}, 0.8f);
    for (int i = 0; i < 11; ++i)
        s.press({Key::down}, 0.08f);
    s.wait(0.6f);
    s.shoot("art-category");
    s.press({Key::cross}, 0.6f);
    s.shoot("art-rows");
    s.press({Key::down, Key::down, Key::down}, 0.15f);
    s.wait(0.4f);
    s.shoot("art-try-another-focused");
    s.press({Key::cross}, 1.0f);
    s.shoot("art-try-another-done");
    s.press({Key::up}, 0.3f);
    s.press({Key::cross}, 0.8f);
    s.shoot("art-upload");
    s.services.upload_done = true;
    s.wait(1.2f);
    s.shoot("art-upload-done");
    s.services.upload_done = false;
    s.press({Key::cross}, 0.8f);
    s.shoot("art-after-upload");
    s.press({Key::down, Key::down}, 0.2f);
    s.wait(0.3f);
    s.shoot("art-reset-focused");
    s.press({Key::cross}, 1.0f);
    s.shoot("art-reset-done");
    // Kart Carnival Deluxe (4th in the Library): its cards were too close to call.
    s.press({Key::circle, Key::circle}, 0.5f);
    for (int i = 0; i < 4; ++i)
        s.press({Key::down}, 0.08f);
    s.wait(0.5f);
    s.press({Key::triangle}, 0.8f);
    s.shoot("art-unsure-opens-on-art");
    s.press({Key::cross}, 0.6f);
    s.shoot("art-unsure-rows");
    // Echoes of the Valley (2nd): no clear game.
    s.press({Key::circle, Key::circle}, 0.5f);
    s.press({Key::up, Key::up}, 0.2f);
    s.wait(0.4f);
    s.press({Key::triangle}, 0.8f);
    s.shoot("art-unclear-opens-on-art");
    s.press({Key::cross}, 0.6f);
    s.shoot("art-unclear-rows");
    s.press({Key::cross}, 0.8f);
    s.shoot("art-unclear-choices");
    s.press({Key::down}, 0.3f);
    s.press({Key::cross}, 1.2f);
    s.shoot("art-unclear-chosen");
    s.every_frame = false;
}

// PE_SHOTS=glint_settings: Settings > Appearance with the Focus glint row focused, and its cards.
void glint_settings_pictures(Stage &s)
{
    s.every_frame = true;
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.0f);
    s.wait(1.0f);
    for (int i = 0; i < 4; ++i)
        s.press({Key::down}, 0.1f);
    s.press({Key::cross}, 0.6f);
    for (int i = 0; i < 7; ++i)
        s.press({Key::down}, 0.15f);
    s.wait(0.6f);
    s.shoot("glint-settings-row");
    s.press({Key::cross}, 0.6f);
    s.shoot("glint-settings-cards");
    s.press({Key::circle}, 0.6f);
    s.every_frame = false;
}

// PE_SHOTS=arrive: Home as it comes when the launcher opens (row_arrivals.hpp), step by step.
void home_arrival_pictures(Stage &s)
{
    pe::ui::Preferences p = s.services.preferences();
    p.surfaces = "vesper";
    p.home_pictures = 1;
    s.services.set_preferences(p);
    pe::ui::use_surfaces("vesper");
    s.restart(false);
    for (int i = 1; i <= 110; ++i)
    {
        s.look();
        s.frame();
        if (i % 10 == 0 && i <= 90)
            s.shoot(("arrive-" + std::to_string(i)).c_str());
    }
    s.shoot("arrive-done");
}

// PE_SHOTS=homev3: Home as the approved concept C, beside the mockups (home_concepts): the row in the
// order the fake history plays it (Echoes, Kart Carnival, Starfall, Cafe Nocturne, Cloudline, Ember
// Knights II..). Cafe Nocturne on the card (the mockup's home-concept-c), then Play (-c-play),
// Cloudline and Ember Knights II (-c2, -c3), and Echoes, which has no key art, with Play (-c-no-key-art).
// Then the row sliding from Cafe Nocturne to Cloudline frame by frame (v3-slide-fNN, 60 a second),
// and the row at the bottom.
// PE_SHOTS=figure_row: the row without its last square beside a character: chosen in Settings with the buttons, then Home
// with that square and without it, the row slid along to its last game, and the row at the bottom.
void figure_row_pictures(Stage &s)
{
    const auto wrong = [&](const char *what) {
        std::fprintf(stderr, "error: figure row: %s\n", what);
        s.ok = false;
    };
    const auto set = [&](const char *look, bool top) {
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look;
        p.home_pictures = top ? 1 : 0;
        s.services.set_preferences(p);
        pe::ui::use_surfaces(look);
    };
    // Every frame asks for what it shows, as on the console (the covers and the figure go when nothing does); only the
    // pictures are rendered.
    const auto run = [&](float seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
        {
            s.look();
            s.frame();
        }
    };
    const auto settle = [&] {
        run(0.2f);
        for (int i = 0; i < 1000 && s.textures.figure_state().bytes() == 0 && !s.textures.figure_state().failed(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            run(0.02f);
        }
        run(2.0f);
    };
    const std::string where = "settings/Appearance", who = "Character on Home", last = "Last game in the row";
    for (const char *look : {"", "street-cut"})
    {
        const std::string name = std::string("figrow-") + (look[0] == 0 ? "classic" : look) + "-";
        set(look, true);
        s.restart(false);
        s.wait(2.0f);
        s.page("settings");
        // Nobody yet: the second row is there but does nothing.
        s.row(where, last);
        s.press({Key::cross});
        run(0.5f);
        s.shoot((name + "settings-off").c_str(), where);
        if (!s.services.preferences().home_last_game || !s.services.preferences().home_figure.empty())
            wrong("it changed with nobody on Home");
        // Up to the character: moving changes nothing, X and O leave it, X and X choose.
        s.press({Key::up, Key::down, Key::up}, 0.2f);
        s.press({Key::cross}, 0.5f);
        s.press({Key::right, Key::down, Key::circle}, 0.3f);
        if (!s.services.preferences().home_figure.empty())
            wrong("moving chose a character");
        s.choose(where, who, 1);
        run(0.5f);
        if (s.services.preferences().home_figure != "street")
            wrong("X did not choose the character");
        s.shoot((name + "settings-on").c_str(), where);
        s.page("home");
        settle();
        s.shoot((name + "shown").c_str());
        s.page("settings");
        s.row(where, last);
        s.press({Key::cross});
        run(0.5f);
        if (s.services.preferences().home_last_game)
            wrong("X did not take the last square away");
        s.shoot((name + "settings-hidden").c_str(), where);
        s.page("home");
        settle();
        s.shoot((name + "hidden").c_str());
        s.press({Key::right});
        run(0.07f);
        s.shoot((name + "hidden-sliding").c_str());
        settle();
        s.shoot((name + "hidden-second").c_str());
        for (int i = 0; i < 6; ++i)
            s.press({Key::right}), run(0.15f);
        settle();
        s.shoot((name + "hidden-near-end").c_str());
        for (int i = 0; i < 12; ++i)
            s.press({Key::right}), run(0.15f);
        settle();
        s.shoot((name + "hidden-end").c_str());
        set(look, false);
        s.restart(false);
        settle();
        s.shoot((name + "hidden-bottom").c_str());
        pe::ui::Preferences p = s.services.preferences();
        p.home_figure.clear();
        p.home_last_game = true;
        s.services.set_preferences(p);
    }
}

// PE_SHOTS=figure_who (PE_CHARACTERS=<repository>/art/characters): each further character on Home, standing and at the
// height of its habit, with the row's last square and without; and its habit never comes while it nods, or where nothing
// may move.
void figure_who_pictures(Stage &s)
{
    const auto wrong = [&](const char *what) {
        std::fprintf(stderr, "error: figure who: %s\n", what);
        s.ok = false;
    };
    const auto set = [&](const char *look, bool top, const char *who, bool last, bool calm = false) {
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look;
        p.home_pictures = top ? 1 : 0;
        p.home_figure = who;
        p.home_last_game = last;
        p.reduce_motion = calm;
        s.services.set_preferences(p);
        pe::ui::use_surfaces(look);
    };
    const auto one = [&] {
        s.look();
        s.frame();
        const auto &figure = s.textures.figure_state();
        if (figure.habit() >= 0.0f && figure.nod() >= 0.0f)
            wrong("its habit and a nod at once");
    };
    const auto run = [&](float seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
            one();
    };
    const auto settle = [&] {
        run(0.2f);
        for (int i = 0; i < 1000 && s.textures.figure_state().drawn() == 0 && !s.textures.figure_state().failed(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            run(0.02f);
        }
        run(1.2f);
    };
    // Home anew, with the figure given back first (else the habit of the picture before would go on).
    const auto anew = [&] {
        s.restart(false);
        s.page("library");
        run(1.5f);
        s.page("home");
        settle();
    };
    // To `at` seconds into the habit; returns the seconds it took to begin. `soon`: its wait is skipped.
    const auto to_habit = [&](float at, bool soon) {
        if (soon)
            s.textures.figure_habit_soon();
        int waited = 0;
        for (int i = 0; i < 60 * 60 && s.textures.figure_state().habit() < at; ++i)
        {
            one();
            if (s.textures.figure_state().habit() < 0.0f)
                ++waited;
        }
        if (s.textures.figure_state().habit() < at)
            wrong("its habit never came");
        return static_cast<float>(waited) / 60.0f;
    };
    for (const char *look : {"", "street-cut"})
    {
        for (const char *who : {"emo", "vesper"})
        {
            const std::string name = std::string("who-") + who + "-" + (look[0] == 0 ? "classic" : look) + "-";
            const float peak = std::strcmp(who, "emo") == 0 ? 3.5f : 3.0f;
            for (const bool last : {true, false})
            {
                const std::string row = last ? "shown-" : "hidden-";
                set(look, true, who, last);
                anew();
                if (s.textures.figure_state().failed())
                    return wrong("it was not shown");
                s.shoot((name + row + "stand").c_str());
                const float after = to_habit(peak, !last || look[0] != 0);
                std::fprintf(stderr, "figure who: %s habit after %.1f s more, %zu bytes\n", who, after,
                             s.textures.figure_state().bytes());
                s.shoot((name + row + "habit").c_str());
            }
            set(look, false, who, false);
            anew();
            to_habit(peak, true);
            s.shoot((name + "hidden-bottom-habit").c_str());
        }
    }
    // Where nothing may move: never.
    set("", true, "emo", true, true);
    s.restart(false);
    settle();
    for (int i = 0; i < 50 * 60; ++i)
    {
        one();
        if (s.textures.figure_state().habit() >= 0.0f)
        {
            wrong("a habit where nothing may move");
            break;
        }
    }
    // The settings row and its choices.
    for (const char *look : {"", "street-cut"})
    {
        const std::string name = std::string("who-settings-") + (look[0] == 0 ? "classic" : look);
        set(look, true, "vesper", true);
        s.restart(false);
        s.wait(2.0f);
        s.page("settings");
        s.row("settings/Appearance", "Character on Home");
        run(0.5f);
        s.shoot((name + "-row").c_str(), "settings/Appearance");
        s.press({Key::cross});
        run(0.8f);
        s.shoot((name + "-choices").c_str(), "settings/Appearance");
    }
    set("", true, "", true);
}

// PE_TOUR=alive (--tour, PE_CHARACTERS=<repository>/art/characters): the film of a character with moves laid on its loop:
// standing, its first act, the player moving along the row, something opened, then "Reduce motion".
void alive_tour(Stage &s)
{
    const char *const who = std::getenv("PE_FIGURE");
    const auto set = [&](bool calm) {
        pe::ui::Preferences p = s.services.preferences();
        p.home_figure = who != nullptr ? who : "jacket";
        p.reduce_motion = calm;
        s.services.set_preferences(p);
        pe::ui::use_surfaces("");
    };
    std::string did;
    int frame = 0;
    // Frames of the film, with a note of when the figure does what.
    const auto film = [&](float seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
        {
            s.look();
            s.launcher->update(1.0f / 60.0f);
            for (const pe::audio::CueEvent &cue : s.launcher->take_cues())
                s.heard.push_back(cue);
            if (++frame % 2 == 0) // 30 frames a second
                s.emit();
            const auto &figure = s.textures.figure_state();
            const std::string now = std::string(figure.act()) + (figure.reacting() ? " +answer" : "");
            if (now != did)
                std::fprintf(stderr, "alive: %.1f s: %s (%d pictures)\n", static_cast<double>(frame) / 60.0, now.c_str(), figure.drawn());
            did = now;
        }
    };
    const auto ready = [&] {
        for (int i = 0; i < 2000 && s.textures.figure_state().drawn() == 0 && !s.textures.figure_state().failed(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            s.look();
            s.launcher->update(1.0f / 60.0f);
            (void)s.launcher->take_cues();
        }
    };
    set(false);
    s.restart(false);
    ready();
    film(10.0f); // the loop, then its first act (after 6 s)
    for (const Key key : {Key::right, Key::right, Key::right, Key::left})
    {
        s.launcher->press(key);
        film(1.1f);
    }
    s.launcher->press(Key::square); // its achievements: something opened
    film(0.25f);
    s.launcher->press(Key::circle);
    film(2.0f);
    std::fprintf(stderr, "alive: %zu bytes, %d pictures in %.1f s\n", s.textures.figure_state().bytes(), s.textures.figure_state().drawn(),
                 static_cast<double>(frame) / 60.0);
    set(true);
    s.restart(false);
    ready();
    film(6.0f);
    s.launcher->press(Key::right);
    film(1.5f);
    if (s.textures.figure_state().reacting() || s.textures.figure_state().act()[0] != 0)
    {
        std::fprintf(stderr, "error: alive: it acts where nothing may move\n");
        s.ok = false;
    }
}

// PE_SHOTS=figure: a character standing on Home (PE_CHARACTERS=<repository>/art/characters), in Classic and a painted
// look: without one, standing, nodding; and what must not happen: a figure drawn or kept where none is shown.
void figure_pictures(Stage &s)
{
    const char *const who = std::getenv("PE_FIGURE");
    const auto start = [&](const char *look, const char *figure) {
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look;
        p.home_figure = figure;
        s.services.set_preferences(p);
        pe::ui::use_surfaces(look);
        s.restart(false);
        s.wait(2.0f);
    };
    const auto settle = [&] {
        for (int i = 0; i < 400 && s.textures.figure_state().drawn() == 0 && !s.textures.figure_state().failed(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            s.frame();
        }
    };
    const auto wrong = [&](const char *what) {
        std::fprintf(stderr, "error: figure: %s\n", what);
        s.ok = false;
    };
    s.every_frame = false;
    for (const char *look : {"", "street-cut"})
    {
        const std::string name = look[0] == 0 ? "classic" : look;
        start(look, "");
        s.render();
        s.wait(1.0f);
        if (s.textures.figure_state().bytes() != 0)
            wrong("nobody was asked for, and something is held");
        s.shoot(("figure-" + name + "-none").c_str());
        s.every_frame = true;
        start(look, who != nullptr ? who : "street");
        settle();
        if (s.textures.figure_state().failed())
            return wrong("it was not shown");
        s.wait(0.6f);
        s.shoot(("figure-" + name + "-stand").c_str());
        int drawn = s.textures.figure_state().drawn();
        s.wait(2.0f);
        std::fprintf(stderr, "figure: %d pictures in 2 s of standing, %zu bytes\n", s.textures.figure_state().drawn() - drawn,
                     s.textures.figure_state().bytes());
        s.wait(1.0f + 1.2f * 0.35f);
        s.shoot(("figure-" + name + "-nod").c_str());
        // On another page it is given back.
        s.page("library");
        s.wait(2.0f);
        if (s.textures.figure_state().bytes() != 0)
            wrong("it is kept on another page");
        s.every_frame = false;
    }
}

void home_v3_pictures(Stage &s)
{
    const auto set_row_top = [&](bool top)
    {
        pe::ui::Preferences p = s.services.preferences();
        p.home_pictures = top ? 1 : 0;
        p.focus_motion = "lift";
        s.services.set_preferences(p);
    };
    s.every_frame = true;
    set_row_top(true);
    s.restart(true);
    s.wait(3.0f);
    s.press({Key::right, Key::right, Key::right}, 0.3f);
    s.wait(1.2f);
    s.shoot("v3-card");
    s.press({Key::down}, 0.8f);
    s.shoot("v3-play");
    s.press({Key::up}, 0.8f);
    // The slide, frame by frame.
    s.launcher->press(Key::right);
    for (int f = 0; f <= 18; ++f)
    {
        if (f == 0 || f == 2 || f == 4 || f == 6 || f == 9 || f == 18)
        {
            char name[40];
            std::snprintf(name, sizeof name, "v3-slide-f%02d", f);
            s.shoot(name);
        }
        s.frame();
    }
    s.wait(1.2f);
    s.shoot("v3-c2");
    s.press({Key::right}, 1.2f);
    s.shoot("v3-c3");
    // The end of the row: the last game on the card.
    for (int i = 0; i < 12; ++i)
        s.press({Key::right}, 0.12f);
    s.wait(1.0f);
    s.shoot("v3-end");
    s.restart(true);
    s.wait(3.0f);
    s.press({Key::down}, 0.8f);
    s.shoot("v3-no-key-art");
    // The row at the bottom: the card focused, slid once, then Play.
    set_row_top(false);
    s.restart(true);
    s.wait(3.0f);
    s.shoot("v3-bottom");
    s.press({Key::right, Key::right, Key::right}, 0.3f);
    s.wait(1.0f);
    s.shoot("v3-bottom-slid");
    s.press({Key::up}, 0.8f);
    s.shoot("v3-bottom-play");
    set_row_top(true);
    s.every_frame = false;
}

// PE_SHOTS=focus_styles: every focus style (Settings > Accessibility > Focus motion) frame by
// frame after a press: the Library a row down, the Library scrolling at its edge, Home's Launch
// game -> Game details, and along the recently played tiles; then the Focus motion list itself.
// Named fs-<style>-<what>-f<frame>.
void focus_style_pictures(Stage &s)
{
    s.every_frame = true;
    for (const pe::ui::FocusStyleSpec &spec : pe::ui::motion_spec::styles())
    {
        pe::ui::Preferences p = s.services.preferences();
        p.focus_motion = spec.id;
        s.services.set_preferences(p);
        const auto frames = [&](const char *what, int count)
        {
            for (int f = 0; f <= count; ++f)
            {
                if (f > 0)
                    s.wait(1.0f / 60.0f);
                char name[96];
                std::snprintf(name, sizeof name, "fs-%s-%s-f%02d", spec.id, what, f);
                s.shoot(name);
            }
        };
        s.restart();
        s.wait(1.0f);
        s.page("library");
        s.wait(1.2f);
        s.press({Key::down});
        frames("down", 24);
        s.wait(0.6f);
        for (int i = 0; i < 6; ++i)
            s.press({Key::down}, 0.5f);
        s.wait(0.6f);
        s.press({Key::down}); // at the window's edge: the list scrolls
        frames("scroll", 24);
        s.restart();
        s.wait(3.0f);
        s.press({Key::right}); // Launch game -> Game details
        frames("home", 24);
        s.wait(0.6f);
        s.press({Key::down}); // to the tiles
        s.wait(0.8f);
        s.press({Key::right}); // along the tile row
        frames("tiles", 24);
        s.wait(2.0f); // at rest (Pulse and Fluent breathe)
        char rest[96];
        std::snprintf(rest, sizeof rest, "fs-%s-tiles-rest", spec.id);
        s.shoot(rest);
    }
    // The Focus motion list: Settings > Accessibility > Focus motion.
    pe::ui::Preferences p = s.services.preferences();
    p.focus_motion.clear();
    s.services.set_preferences(p);
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.6f);
    for (int i = 0; i < 5; ++i)
        s.press({Key::down}, 0.2f);
    s.press({Key::cross}, 0.6f);
    s.press({Key::up}, 0.5f); // the list wraps to its last row: Focus motion
    s.shoot("fs-accessibility");
    s.press({Key::cross}, 0.8f);
    s.shoot("fs-chooser");
    s.press({Key::down}, 0.6f);
    s.press({Key::cross}, 0.6f);
    s.shoot("fs-chooser-lift");
}

// PE_SHOTS=p2home: Home (concept C) with every game in its row, the most recently played first,
// and each game's play time under the card. The fake services' history (FakeServices::play_time):
// Echoes of the Valley 2 hours ago, Kart Carnival yesterday, Starfall, Cafe Nocturne, Cloudline,
// Ember Knights II, Neon Drifters, Sky Shepherds, then the four never played, by name.
// Row on top: the card focused as Home opens, Play focused (the play-time line), the row sliding
// as the focus moves along it (half-way and settled), its end (a game not played yet), that game
// chosen, and Left on the card choosing the game before. Then the row under the buttons, scrolled
// and at its end, and the Library's details with the play time.
void home_p2_pictures(Stage &s)
{
    const auto set_row_top = [&](bool top)
    {
        pe::ui::Preferences p = s.services.preferences();
        p.home_pictures = top ? 1 : 0;
        s.services.set_preferences(p);
    };
    // Drawn every frame, as on the console: art loads as it is first drawn.
    s.every_frame = true;
    set_row_top(true);
    s.restart(true);
    s.wait(3.0f);
    s.shoot("home-c2-start");
    s.press({Key::down}, 0.6f);
    s.shoot("home-c2-play");
    // Up to the card, then along the row: from the sixth game it slides.
    s.press({Key::up}, 0.6f);
    for (int i = 0; i < 6; ++i)
        s.press({Key::right}, 0.2f);
    s.press({Key::right});
    s.wait(0.1f);
    s.shoot("home-c2-scroll-mid");
    s.wait(0.8f);
    s.shoot("home-c2-scrolled");
    // On to the last game: the row stops there.
    for (int i = 0; i < 8; ++i)
        s.press({Key::right}, 0.15f);
    s.wait(0.8f);
    s.shoot("home-c2-end");
    // Down: it is chosen (the card), Play focused; Up: the card; Left: the game before it.
    s.press({Key::down}, 0.8f);
    s.shoot("home-c2-end-chosen");
    s.press({Key::up, Key::left}, 0.2f);
    s.wait(0.8f);
    s.shoot("home-c2-card-left");

    // The row under the buttons: Down twice lands on the chosen game, then along the row.
    set_row_top(false);
    s.restart(true);
    s.wait(3.0f);
    s.shoot("home-c2-bottom");
    s.press({Key::down, Key::down}, 0.3f);
    for (int i = 0; i < 9; ++i)
        s.press({Key::right}, 0.15f);
    s.wait(0.8f);
    s.shoot("home-c2-bottom-scrolled");
    for (int i = 0; i < 4; ++i)
        s.press({Key::right}, 0.15f);
    s.wait(0.8f);
    s.shoot("home-c2-bottom-end");
    set_row_top(true);

    // The Library's details: the play time of the game chosen there.
    s.restart(true);
    s.wait(2.0f);
    s.press({Key::r1}, 1.2f);
    s.shoot("home-c2-library");
    s.every_frame = false;
}

// PE_SHOTS=p2: the redesign's Settings and Game settings pages (the category column, entering a
// category and its strip, tabs, choices as a list and as cards, Advanced options, a reset), the
// page bar with the focus, and the L1 glyph held.
void settings_p2_pictures(Stage &s)
{
    s.every_frame = true;
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.0f);
    s.wait(1.0f);
    s.shoot("settings-column");
    // Entering Video, frame by frame (the column narrows to its strip), and back.
    s.press({Key::cross});
    for (int i = 0; i < 6; ++i)
    {
        char name[40];
        std::snprintf(name, sizeof name, "strip-enter-%d", i);
        s.shoot(name);
        s.wait(0.05f);
    }
    s.press({Key::circle});
    for (int i = 0; i < 6; ++i)
    {
        char name[40];
        std::snprintf(name, sizeof name, "strip-back-%d", i);
        s.shoot(name);
        s.wait(0.05f);
    }
    s.wait(0.5f);
    s.press({Key::cross});
    s.wait(0.10f);
    s.shoot("settings-entering-mid");
    s.wait(0.6f);
    s.shoot("settings-video-picture");
    s.press({Key::down, Key::down, Key::down}, 0.15f);
    s.wait(0.4f);
    s.shoot("settings-video-row-focus");
    s.press({Key::cross});
    s.wait(0.5f);
    s.shoot("settings-choice-list");
    s.press({Key::circle}, 0.4f);
    s.press({Key::up, Key::up, Key::up}, 0.15f);
    s.press({Key::cross});
    s.wait(0.5f);
    s.shoot("settings-choice-cards");
    s.press({Key::right}, 0.3f);
    s.press({Key::cross});
    s.wait(0.08f);
    s.shoot("settings-choice-cards-chosen");
    s.wait(0.8f);
    s.shoot("settings-after-choice");
    s.press({Key::r2}, 0.6f);
    s.shoot("settings-video-quality");
    s.press({Key::r2}, 0.6f);
    s.shoot("settings-video-overlay");
    s.press({Key::r2}, 0.6f);
    s.shoot("settings-video-frame-generation");
    s.press({Key::circle});
    s.wait(0.10f);
    s.shoot("settings-leaving-mid");
    s.wait(0.6f);
    s.shoot("settings-back-in-column");
    s.press({Key::down, Key::cross}, 0.5f);
    s.shoot("settings-performance");
    for (int i = 0; i < 10; ++i)
        s.press({Key::down}, 0.08f);
    s.wait(0.5f);
    s.shoot("settings-performance-advanced-row");
    s.press({Key::cross}, 0.2f);
    s.press({Key::down, Key::cross}, 0.5f);
    s.shoot("settings-performance-advanced-open");
    s.press({Key::square}, 0.5f);
    s.shoot("settings-performance-row-reset");
    s.press({Key::options}, 0.5f);
    s.shoot("settings-reset-dialog");
    s.press({Key::circle}, 0.4f);
    s.press({Key::circle}, 0.4f);
    for (int i = 0; i < 4; ++i)
        s.press({Key::down}, 0.1f);
    s.wait(0.5f);
    s.shoot("settings-appearance");
    s.press({Key::cross}, 0.5f);
    s.shoot("settings-appearance-entered");
    s.press({Key::down, Key::down, Key::cross}, 0.6f);
    s.shoot("settings-games-row-cards");
    s.press({Key::circle, Key::circle}, 0.4f);
    for (int i = 0; i < 8; ++i)
        s.press({Key::down}, 0.1f);
    s.wait(0.6f);
    s.shoot("settings-library-network");
    // The page bar: Up from the first category, the pill, Left along it, Cross opens that page.
    for (int i = 0; i < 14; ++i)
        s.press({Key::up}, 0.05f);
    s.wait(0.6f);
    s.shoot("navbar-focus-settings");
    s.press({Key::left}, 0.3f);
    s.press({Key::left});
    s.wait(0.06f);
    s.shoot("navbar-pill-moving-mid");
    s.wait(0.5f);
    s.shoot("navbar-pill-library");
    s.press({Key::cross}, 0.8f);
    s.shoot("navbar-opened-library");
    s.launcher->press(Key::l1);
    s.wait(0.25f);
    s.shoot("navbar-l1-held");
    s.launcher->release(Key::l1);
    s.wait(0.8f);
    s.shoot("navbar-at-rest-home");

    // A game's own settings, from the Library.
    s.restart();
    s.wait(1.0f);
    s.page("library", 1.0f);
    s.press({Key::triangle}, 0.8f);
    s.shoot("game-settings");
    s.press({Key::cross}, 0.6f);
    s.shoot("game-console-mode");
    s.press({Key::cross}, 0.6f);
    s.shoot("game-console-mode-cards");
    s.press({Key::right}, 0.3f);
    s.press({Key::cross}, 0.9f);
    s.shoot("game-console-mode-handheld");
    s.press({Key::circle, Key::down}, 0.3f);
    s.press({Key::cross}, 0.6f);
    s.shoot("game-video");
    s.press({Key::down, Key::down, Key::cross}, 0.6f);
    s.shoot("game-video-choice");
    s.press({Key::down, Key::down, Key::cross}, 0.9f);
    s.shoot("game-video-changed");
    s.press({Key::circle}, 0.6f);
    s.shoot("game-settings-statuses");
    for (int i = 0; i < 10; ++i)
        s.press({Key::down}, 0.08f);
    s.wait(0.6f);
    s.shoot("game-settings-library-section");

    // The Library: the list and the selected game's art and summary; Up on the first game goes
    // to the page bar.
    s.services.has_versions = true;
    s.restart();
    s.wait(1.0f);
    s.page("library", 1.2f);
    s.shoot("library");
    int index = 0;
    const std::vector<pe::ui::Game> games = s.services.games();
    for (int i = 0; i < static_cast<int>(games.size()); ++i)
        if (games[static_cast<std::size_t>(i)].name == "Sky Shepherds")
            index = i;
    for (int i = 0; i < index; ++i)
        s.press({Key::down}, 0.05f);
    s.wait(0.8f);
    s.shoot("library-versions-game");
    // Its versions: the same dialog from Cross (starting it) and from Options / Game settings.
    s.press({Key::cross}, 0.8f);
    s.shoot("versions-picker");
    s.press({Key::down}, 0.5f);
    s.shoot("versions-picker-missing");
    s.press({Key::options}, 0.6f);
    s.shoot("versions-more-menu");
    s.press({Key::circle}, 0.4f);
    s.press({Key::up, Key::triangle}, 0.8f);
    s.shoot("versions-editor");
    s.press({Key::cross}, 0.6f);
    s.press({Key::down, Key::down}, 0.2f);
    s.press({Key::cross}, 0.6f);
    s.shoot("versions-editor-update-choices");
    s.press({Key::circle, Key::circle}, 0.4f);
    s.press({Key::down, Key::down}, 0.5f);
    s.shoot("versions-editor-mods");
    s.press({Key::circle}, 0.8f);
    s.shoot("versions-back-in-dialog");
    s.press({Key::circle}, 0.6f);
    s.press({Key::triangle}, 0.8f);
    for (int i = 0; i < 7; ++i)
        s.press({Key::down}, 0.05f);
    s.press({Key::cross}, 0.5f);
    s.shoot("game-settings-versions");
    s.press({Key::cross}, 0.8f);
    s.shoot("versions-from-game-settings");
    s.press({Key::circle}, 0.6f);
    s.press({Key::circle}, 0.3f);
    s.press({Key::circle}, 0.6f);
    for (int i = 0; i < 20; ++i)
        s.press({Key::up}, 0.03f);
    s.wait(0.6f);
    s.shoot("library-page-bar");
    s.services.has_versions = false;
    s.every_frame = false;
}

// PE_SHOTS=setup: the setup guide (pe/ui/setup.cpp). A new install: every step in turn (the
// language and its list, background art and its key, the video preset, the PS5 home screen tiles,
// the interface sounds, the focus motion, the other games' row, console memory, logs), the slide
// from one step to the next frame by frame and back, Done. Then an update that adds one step ("New
// options"), and Settings > Setup guide running it again.
// PE_SHOTS=setup_next: the guide's Back and Next, in Classic and a painted look (PE_LOOKS_ONE): walked through with the
// D-pad and Cross alone, which must change nothing and end on Home, then the steps with the focus on them; words under 4.5:1
// in a painted look fail the run.
// PE_SHOTS=folders: the setup guide's steps about folders and what is good to know, then "Restart?" (restart.cpp).
void folder_pictures(Stage &s)
{
    s.every_frame = true;
    s.services.folders_to_ask = true;
    pe::ui::Preferences p = s.services.preferences();
    p.new_install = true;
    p.introduced = {};
    s.services.set_preferences(p);
    s.restart(true);
    s.wait(1.7f);
    s.shoot("folders-1-which", "setup");
    s.press({Key::right, Key::cross}, 0.5f);
    s.shoot("folders-1-which-other", "setup");
    s.press({Key::r1}, 0.8f);
    s.shoot("folders-2-other-emulator", "setup");
    s.press({Key::down, Key::cross}, 0.5f);
    s.press({Key::down, Key::cross}, 0.5f);
    s.shoot("folders-2-saves-on-move-armed", "setup");
    s.press({Key::cross}, 0.5f);
    s.shoot("folders-2-moved", "setup");
    s.press({Key::r1}, 0.8f);
    s.shoot("folders-3-game-files", "setup");
    s.press({Key::cross}, 0.6f);
    s.shoot("folders-3-game-files-list", "setup");
    s.press({Key::circle}, 0.5f);
    for (int i = 0; i < 16; ++i)
        s.press({Key::r1}, 0.5f);
    s.shoot("folders-4-features", "setup");
    s.press({Key::options}, 1.2f);
    s.shoot("folders-5-restart", "restart");
    s.press({Key::down}, 0.4f);
    s.shoot("folders-5-restart-later", "restart");
    s.press({Key::cross}, 0.8f);
    s.shoot("folders-6-home", "home");
    // Whether the character stands on Home: in Classic and in a look, with and without.
    s.services.folders_to_ask = false;
    for (const char *look : {"", "vesper-plates", "street-cut"})
    {
        pe::ui::Preferences of = s.services.preferences();
        const pe::ui::Preferences before = of;
        of.new_install = false;
        of.surfaces = look;
        of.introduced.clear();
        for (const char *step : pe::ui::kSetupSteps)
            if (std::string_view{step} != "home-character")
                of.introduced.emplace_back(step);
        s.services.set_preferences(of);
        s.restart(true);
        s.wait(4.0f);
        const std::string name = std::string{"character-"} + (*look != 0 ? look : "classic");
        s.shoot(name.c_str(), "setup");
        s.press({*look != 0 ? Key::right : Key::left}, 0.3f);
        s.wait(1.2f);
        s.shoot((name + "-other").c_str(), "setup");
        // Which of several pictures: asked once Home has rested on the game.
        s.services.set_preferences(before);
        of = before;
        of.surfaces = look;
        of.background_art = of.art_questions = true;
        s.services.set_preferences(of);
        for (const pe::ui::Game &game : s.services.games())
            if (game.title_id != 0)
            {
                s.services.asks_about = game.title_id;
                break;
            }
        s.restart(true);
        s.wait(5.0f);
        for (int i = 0; i < 8 && s.launcher->showing() != "art_question"; ++i)
        {
            s.press({Key::right}, 0.2f);
            s.wait(2.0f);
        }
        s.shoot(("ask-" + name.substr(10)).c_str(), "art_question");
        s.press({Key::right}, 0.8f);
        s.expect("art_question", "it stays open while its pictures are there");
        s.shoot(("ask-" + name.substr(10) + "-second").c_str(), "art_question");
        s.press({Key::cross}, 0.8f);
        s.expect("home", "the answer closes the question");
        s.wait(3.5f);
        s.expect("home", "asked once");
        s.services.set_preferences(before);
    }
    s.restart(true);
    s.wait(1.5f);
    // Settings: a switch that only a start reads, turned over and back, asks nothing; turned over, it asks as Settings is left.
    s.page("settings", 0.6f);
    s.row("settings/Performance", "Compact shader memory");
    s.press({Key::cross}, 0.6f);
    s.press({Key::cross}, 0.6f);
    s.expect("settings/Performance", "a switch turned over and back");
    s.press({Key::circle});
    s.page("home", 1.0f);
    s.expect("home", "Settings left as it was");
    s.page("settings", 0.6f);
    s.row("settings/Performance", "Compact shader memory");
    s.press({Key::cross}, 0.6f);
    s.expect("settings/Performance", "nothing is asked while Settings is open");
    s.press({Key::circle});
    s.press({Key::l1}, 1.2f); // (asked on the next page already)
    s.shoot("folders-7-restart-after-settings", "restart");
}

void setup_next_pictures(Stage &s)
{
    LookTable table;
    const char *const one = std::getenv("PE_LOOKS_ONE");
    s.services.has_home_tiles = true;
    const auto settle = [&s](float seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
        {
            if (i % 4 == 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            s.frame();
            s.look();
        }
    };
    const auto press = [&](std::initializer_list<Key> keys) {
        for (Key key : keys)
            s.press({key}), s.look(), settle(0.25f);
    };
    for (const std::string look : {"classic", "street-cut"})
    {
        if (one != nullptr && look != one)
            continue;
        const auto open = [&](std::vector<std::string> introduced, bool fresh) {
            pe::ui::Preferences p = s.services.preferences();
            p.surfaces = look == "classic" ? "" : look;
            p.darker_colors = std::getenv("PE_DARKER") != nullptr;
            p.new_install = fresh;
            p.introduced = std::move(introduced);
            p.shown_choices.clear();
            s.services.set_preferences(p);
            s.restart(true);
            settle(2.0f);
            s.look();
            s.expect("setup", "the guide opens");
        };
        const auto shot = [&](const char *what) {
            settle(0.5f);
            s.shoot((look + "-" + what).c_str());
            if (look != "classic" && measure(s, table, look + "-" + what) > 0)
            {
                std::fprintf(stderr, "error: words under 4.5:1 (looks.tsv)%c", 10);
                s.ok = false;
            }
        };
        open({}, true);
        const pe::ui::Preferences before = s.services.preferences();
        const int steps = static_cast<int>(std::size(pe::ui::kSetupSteps));
        // (Not every step of the list has something to ask on this console.)
        for (int i = 0; i < steps && s.launcher->showing() == "setup"; ++i)
        {
            press({Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::cross});
        }
        settle(0.5f);
        s.expect("home", "Next through every step");
        const pe::ui::Preferences now = s.services.preferences();
        if (now.surfaces != before.surfaces || now.app_background != before.app_background || now.language != before.language ||
            now.logs != before.logs || now.interface_sounds != before.interface_sounds || now.focus_motion != before.focus_motion)
        {
            std::fprintf(stderr, "error: Next changed a setting\n");
            s.ok = false;
        }
        open({}, true);
        shot("1-language");
        press({Key::down});
        shot("2-language-skip");
        press({Key::cross});
        shot("3-look");
        press({Key::cross, Key::down});
        shot("4-look-next");
        press({Key::left});
        shot("5-look-back");
        press({Key::up});
        shot("6-look-up-again");
        press({Key::r1, Key::r1}); // (the app background, then Home music: ticks)
        shot("7-music");
        press({Key::right});
        shot("8-music-next");
        while (s.launcher->showing() == "setup")
        {
            press({Key::r1});
            static int guard = 0;
            if (++guard % 11 == 0)
                break;
        }
        shot("9-last");
        press({Key::down});
        shot("a-last-done");
        std::vector<std::string> seen;
        for (const char *id : pe::ui::kSetupSteps)
            if (std::string_view{id} != "app-background") // (a new step; the theme and Home's pictures open no guide)
                seen.emplace_back(id);
        open(seen, false);
        press({Key::down});
        shot("b-new-options-done");
        press({Key::cross});
        settle(0.5f);
        s.expect("home", "Done");
    }
}

void setup_pictures(Stage &s)
{
    const auto prefs = [&](bool new_install, std::vector<std::string> introduced) {
        pe::ui::Preferences p = s.services.preferences();
        p.new_install = new_install;
        p.introduced = std::move(introduced);
        s.services.set_preferences(p);
    };
    s.every_frame = true;
    s.services.has_home_tiles = true;
    prefs(true, {});
    s.restart(true);
    s.wait(0.5f);
    s.shoot("setup-00-arriving-mid");
    s.wait(1.2f);
    s.shoot("setup-01-language");
    s.press({Key::cross}, 0.5f);
    s.shoot("setup-01b-language-list");
    s.press({Key::circle}, 0.5f);
    // R1: the step slides away as the next comes in.
    s.press({Key::r1});
    for (int i = 0; i < 4; ++i)
    {
        s.wait(0.06f);
        char name[48];
        std::snprintf(name, sizeof name, "setup-02-slide-%d-mid", i);
        s.shoot(name);
    }
    s.wait(0.5f);
    // The looks: moving shows each in the small picture, Cross changes the guide itself.
    s.wait(0.6f);
    s.shoot("setup-01a-look-classic", "setup");
    for (const char *look : {"street-cut", "street-beat"})
    {
        s.press({Key::right}, 1.0f);
        s.shoot((std::string("setup-01a-look-") + look + "-highlighted").c_str(), "setup");
        s.press({Key::cross}, 1.0f);
        s.shoot((std::string("setup-01a-look-") + look + "-chosen").c_str(), "setup");
    }
    if (const char *part = std::getenv("PE_MOVES"); part != nullptr && std::strcmp(part, "look") == 0)
    {
        std::vector<std::string> seen(std::begin(pe::ui::kSetupSteps), std::end(pe::ui::kSetupSteps));
        std::erase_if(seen, [](const std::string &id) { return id == "look" || id == "home-pictures"; });
        prefs(false, seen);
        s.restart(true);
        s.wait(2.0f);
        s.shoot("setup-12-no-guide-for-a-theme", "home"); // (nor for Home's pictures: both are asked of a new install only)
        return;
    }
    s.press({Key::left, Key::left, Key::left, Key::cross}, 0.6f);
    // Home's pictures: nothing is chosen until Cross chooses.
    s.press({Key::r1}, 0.8f);
    s.shoot("setup-01b-home-pictures", "setup");
    if (s.services.preferences().home_pictures != -1)
        std::fprintf(stderr, "error: Home's pictures were chosen before the player did\n"), s.ok = false;
    s.press({Key::right, Key::cross}, 0.6f);
    s.shoot("setup-01b-home-pictures-wide", "setup");
    if (s.services.preferences().home_pictures != 1)
        std::fprintf(stderr, "error: the wide banner was not kept\n"), s.ok = false;
    s.press({Key::r1}, 0.8f);
    s.shoot("setup-01b-home-name", "setup");
    s.press({Key::right, Key::cross}, 0.6f);
    s.shoot("setup-01b-home-name-letters", "setup");
    if (s.services.preferences().home_name_side != 1)
        std::fprintf(stderr, "error: the letters' side was not kept\n"), s.ok = false;
    s.press({Key::r1}, 0.8f);
    s.shoot("setup-01c-app-background", "setup");
    s.press({Key::right, Key::cross}, 0.6f);
    s.shoot("setup-01d-app-background-chosen", "setup");
    s.press({Key::left, Key::cross}, 0.6f);
    s.press({Key::r1}, 0.8f);
    s.shoot("setup-01e-home-music", "setup");
    s.press({Key::down, Key::cross}, 0.6f);
    s.shoot("setup-01f-home-music-switched", "setup");
    s.press({Key::cross}, 0.4f);
    s.press({Key::r1}, 0.8f);
    s.shoot("setup-01g-menu-music", "setup");
    s.press({Key::r1}, 0.8f);
    s.shoot("setup-02-background-art", "setup");
    s.press({Key::cross}, 0.4f);
    s.shoot("setup-02b-art-on");
    s.press({Key::down}, 0.4f);
    s.shoot("setup-02c-key-row");
    s.services.typed_art_key = std::string{"0123456789abcdef0123456789abcdef"};
    s.press({Key::cross}, 0.6f); // the key's dialog: its keyboard row, typed, Done
    s.press({Key::down, Key::cross}, 0.6f);
    s.press({Key::cross}, 0.6f);
    s.shoot("setup-02d-key-set");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-03-video-preset");
    s.press({Key::right, Key::right}, 0.3f);
    s.shoot("setup-03b-high-highlighted");
    s.press({Key::cross}, 0.5f);
    s.shoot("setup-03c-high-chosen");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-04-home-tiles");
    s.press({Key::cross}, 0.5f);
    s.shoot("setup-04b-tiles-on");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-05-interface-sounds");
    s.press({Key::right, Key::cross}, 0.4f);
    s.shoot("setup-05b-classic-chosen");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-06-focus-motion");
    s.press({Key::right}, 0.4f);
    s.shoot("setup-06b-pulse-highlighted");
    s.press({Key::cross}, 0.5f);
    s.shoot("setup-06c-pulse-chosen");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-06d-focus-glint");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-07-games-row");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-07a-achievement-sharing");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-07b-mods-cheats");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-08-console-memory");
    s.press({Key::r1}, 0.6f);
    s.shoot("setup-09-logs");
    // Circle: back a step, sliding the other way.
    s.press({Key::circle});
    s.wait(0.12f);
    s.shoot("setup-10-back-mid");
    s.wait(0.5f);
    s.press({Key::r1}, 0.6f);
    s.press({Key::r1}, 0.8f);
    s.shoot("setup-11-done-home");

    // An update that adds a step the player has not seen: "New options", that step alone.
    std::vector<std::string> seen;
    for (const char *id : pe::ui::kSetupSteps)
        if (std::string_view{id} != "background-art")
            seen.emplace_back(id);
    prefs(false, seen);
    s.restart(true);
    s.wait(1.8f);
    s.shoot("setup-12-new-options");
    s.press({Key::r1}, 0.8f);

    // Settings > Setup guide: every step again.
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.0f);
    s.wait(0.6f);
    for (int i = 0; i < 7; ++i)
        s.press({Key::down}, 0.1f);
    s.wait(0.5f);
    s.shoot("setup-13-settings-row");
    s.press({Key::cross}, 0.4f);
    s.press({Key::cross}, 0.8f);
    s.shoot("setup-14-guide-again");
    s.press({Key::options}, 0.6f);
    s.services.has_home_tiles = false;
    s.every_frame = false;
}

// PE_SHOTS=ui4: Home's row frame by frame, one press and quick presses both ways and at its ends (a
// game coming in at a side is the exact reverse of one going out), and the highlight on the chosen card.
void ui4_scroll_pictures(Stage &s)
{
    s.every_frame = true;
    pe::ui::Preferences p = s.services.preferences();
    p.home_pictures = 1;
    s.services.set_preferences(p);
    s.restart(true);
    s.wait(3.0f);
    const auto strip = [&](const char *what, Key key, int presses, int every, int frames) {
        for (int i = 0; i < presses; ++i)
        {
            s.launcher->press(key);
            if (i + 1 < presses)
                for (int f = 0; f < every; ++f)
                    s.frame();
        }
        for (int f = 0; f < frames; ++f)
        {
            s.frame();
            char name[64];
            std::snprintf(name, sizeof name, "strip-%s-%02d", what, f * 2);
            s.shoot(name);
            s.frame();
        }
        s.wait(0.8f);
    };
    strip("a-right", Key::right, 1, 0, 8);
    strip("b-left", Key::left, 1, 0, 8);
    strip("c-quick-right", Key::right, 3, 4, 8);
    strip("d-quick-left", Key::left, 3, 4, 8);
    // At the first game: Left does nothing. At the last ones: no square comes in at the right.
    const int count = static_cast<int>(s.services.games().size());
    for (int i = 0; i + 2 < count; ++i)
        s.press({Key::right}, 0.35f);
    strip("e-last-right", Key::right, 1, 0, 8);
    strip("f-last-left", Key::left, 1, 0, 8);
    if (const char *only = std::getenv("PE_UI4"); only != nullptr && std::strcmp(only, "scroll") == 0)
    {
        s.every_frame = false;
        return;
    }

    // ---- the guide: each step with its preview, the highlight on another choice than the chosen ----
    p.new_install = true;
    p.introduced.clear();
    s.services.set_preferences(p);
    s.restart(true);
    s.wait(1.8f);
    s.press({Key::r1}, 1.0f);
    s.shoot("g-art-without");
    s.wait(2.8f);
    s.shoot("g-art-with");
    s.press({Key::down, Key::cross}, 0.8f);
    s.shoot("k-guide-dialog");
    s.press({Key::cross}, 0.5f);
    s.shoot("k-browser-failed");
    s.services.browser_opens = true;
    s.press({Key::cross}, 0.5f);
    s.shoot("k-browser-open");
    s.services.sent_key = std::string{"0123456789abcdef0123456789abcdef"};
    s.wait(0.6f);
    s.shoot("k-done");
    s.press({Key::cross}, 0.6f);
    s.shoot("k-back-in-guide");
    s.press({Key::r1}, 0.8f);
    s.shoot("g-video-low");
    s.press({Key::right, Key::right}, 0.6f);
    s.shoot("g-video-high");
    s.press({Key::r1}, 0.6f);
    s.shoot("g-sounds");
    s.press({Key::r1}, 0.8f);
    for (int style = 0; style < 6; ++style)
    {
        for (int i = 0; i < 6 && style == 0; ++i)
            s.press({Key::left}, 0.05f);
        s.wait(0.30f);
        char name[48];
        std::snprintf(name, sizeof name, "g-motion-%d-mid", style);
        s.shoot(name);
        s.press({Key::right}, 0.0f);
    }
    s.press({Key::r1}, 1.0f);
    s.shoot("g-glint-ring-light");
    s.press({Key::right}, 1.0f);
    s.shoot("g-glint-ring");
    s.press({Key::right}, 1.0f);
    s.shoot("g-glint-off");
    s.press({Key::r1}, 0.8f);
    s.shoot("g-row-top");
    s.press({Key::right}, 0.8f);
    s.shoot("g-row-bottom");
    s.press({Key::options}, 0.8f);
    // Settings > Appearance: the glint's cards with the same preview.
    s.restart();
    s.wait(1.0f);
    s.page("settings", 0.0f);
    s.wait(1.0f);
    for (int i = 0; i < 4; ++i)
        s.press({Key::down}, 0.1f);
    s.press({Key::cross}, 0.6f);
    for (int i = 0; i < 7; ++i)
        s.press({Key::down}, 0.15f);
    s.press({Key::cross}, 0.9f);
    s.shoot("g-settings-glint");
    s.every_frame = false;
}

// Settings > Users, from Settings: a new user, their page, hidden, off the list again; then the corner's own page.
void profile_steps(Stage &s)
{
    const auto fail = [&s](const char *what) {
        std::fprintf(stderr, "error: the users' page: %s\n", what);
        s.ok = false;
    };
    // (The keyboard's answer comes from a thread of its own.)
    const auto typed = [&s] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        s.wait(0.5f);
    };
    s.row("settings/Users", "Users");
    s.press({Key::cross}, 0.8f);
    s.shoot("60-users-settings", "profiles");
    // Add user: a character, then a name.
    s.press({Key::right, Key::cross}, 0.5f);
    s.press({Key::right, Key::cross}, 0.5f);
    typed();
    s.shoot("61-user-added", "profiles");
    if (const auto people = s.services.profiles();
        people.size() != 2 || people[1].name != s.services.typed_profile || people[1].picture != 2 || people[1].playing)
        return fail("adding a user did not reach the services");
    // Their page: the character's name typed, hidden from the picker.
    s.press({Key::cross}, 0.5f);
    s.press({Key::down, Key::down, Key::cross}, 0.5f);
    typed();
    s.press({Key::down, Key::cross}, 0.5f);
    s.shoot("62-user-page", "profiles");
    if (const auto people = s.services.profiles(); people[1].character.empty() || !people[1].hidden)
        return fail("the user's page did not reach the services");
    s.press({Key::circle, Key::circle}, 0.6f);
    // The corner's page, by the touchpad: the hidden one is asked for and plays.
    s.press({Key::touchpad}, 0.6f);
    s.press({Key::right, Key::right, Key::cross}, 0.5f);
    s.press({Key::cross}, 0.6f);
    if (!s.services.profiles()[1].playing || s.launcher->showing() == "profiles")
        return fail("choosing a user did not switch");
    // Deleted from their page, asked twice.
    s.press({Key::cross}, 0.6f);
    s.look();
    s.press({Key::left, Key::cross}, 0.5f);
    // (Not in the other one's games, and offered again.)
    for (int i = 0; i < 4; ++i)
        s.press({Key::down});
    s.press({Key::cross, Key::cross}, 0.5f);
    if (s.services.profiles()[0].left_out != std::vector<int>{1})
        return fail("leaving a user out did not reach the services");
    s.press({Key::cross, Key::circle}, 0.5f);
    if (!s.services.profiles()[0].left_out.empty())
        return fail("taking a user back did not reach the services");
    s.press({Key::down});
    s.press({Key::cross}, 0.5f);
    s.shoot("63-user-remove-asked", "profiles");
    if (s.services.profiles().size() != 2)
        return fail("a user went after one press");
    s.press({Key::cross}, 0.5f);
    if (s.services.profiles().size() != 1 || !s.services.profiles()[0].playing)
        return fail("deleting a user did not reach the services");
}

// The users' page and the notice over a game: drawn as the console does (user_page_look.cpp), on one of the app's
// paintings in place of a game, darkened as headless/vulkan_hud.frag does it.
void users_in_game(Stage &s)
{
    pe::gfx::Image game;
    if (!pe::gfx::load_jpeg(s.art + "/art/bg/" + std::string(pe::ui::tok::kBackgrounds[1].id) + ".jpg", &game))
    {
        s.ok = false;
        return;
    }
    game = pe::gfx::fill_resize(game, 1920, 1080);
    const auto save = [&](const char *name, const pe::ui::CardImage &over, int left, int top, float dark) {
        std::vector<unsigned char> out(1920u * 1080u * 3u);
        const float veil[3] = {0.020f * 255.0f, 0.027f * 255.0f, 0.035f * 255.0f};
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x)
            {
                const std::size_t at = static_cast<std::size_t>(y * 1920 + x);
                const int ox = x - left, oy = y - top;
                const std::uint32_t pixel = ox >= 0 && oy >= 0 && ox < static_cast<int>(over.width) && oy < static_cast<int>(over.height) ?
                                                over.pixels[static_cast<std::size_t>(oy) * over.width + static_cast<std::size_t>(ox)] :
                                                0u;
                const float alpha = static_cast<float>(pixel >> 24) / 255.0f;
                for (int channel = 0; channel < 3; ++channel)
                {
                    const float below = static_cast<float>(game.rgba[at * 4 + static_cast<std::size_t>(channel)]) * (1.0f - dark) + veil[channel] * dark;
                    out[at * 3 + static_cast<std::size_t>(channel)] = static_cast<unsigned char>(
                        static_cast<float>(pixel >> (8 * channel) & 255u) * alpha + below * (1.0f - alpha) + 0.5f);
                }
            }
        stbi_flip_vertically_on_write(0); // (these rows are from the top)
        stbi_write_png((s.output + "/" + name + ".png").c_str(), 1920, 1080, 3, out.data(), 1920 * 3);
        stbi_flip_vertically_on_write(1);
        std::fprintf(stderr, "%s\n", name);
    };
    pe::ui::UserHost host;
    host.people = [&s] {
        std::vector<pe::ui::UserPerson> people;
        const auto from = s.services.profiles();
        for (std::size_t i = 0; i < from.size(); ++i)
        {
            auto &person = people.emplace_back();
            person.id = std::to_string(i);
            person.name = from[i].name;
            if (!from[i].pictures.empty())
                person.picture = from[i].pictures[static_cast<std::size_t>(from[i].picture)];
            person.current = from[i].playing;
            person.hidden = from[i].hidden;
            person.player = i == 0 ? 1 : i == 1 ? 2 : 0;
            for (const int other : from[i].left_out)
                person.left_out.push_back(std::to_string(other));
        }
        return people;
    };
    pe::ui::UserPage page;
    pe::ui::UserPictures files;
    pe::ui::UserRequest request;
    request.running = true;
    page.open(host, request);
    save("U6-in-game-users", pe::ui::draw_user_picture(page, *s.fonts.font, files), 0, 0, 0.84f);
    page.press(pe::ui::UserKey::right);
    page.press(pe::ui::UserKey::right);
    page.press(pe::ui::UserKey::cross);
    page.settle();
    save("U7-in-game-restart-as", pe::ui::draw_user_picture(page, *s.fonts.font, files), 0, 0, 0.84f);
    page.close();
    // A game's question: Kit is not in this user's games, Nox is hidden and comes last.
    const auto as_they_were = s.services.people;
    s.services.people.push_back({"Nox", false, {}, {}, 2, false, true});
    s.services.people.push_back({"Kit", false, {}, {}, 1, false, false});
    s.services.people.push_back({"Robin", false, {}, {}, 2, false, false});
    s.services.people[0].left_out = {4};
    pe::ui::UserRequest asked;
    asked.everyone = true;
    asked.taken = {"0", "1"};
    asked.mark = "2";
    pe::ui::UserPage question;
    question.open(host, asked);
    save("U12-game-asks-hidden-and-left-out", pe::ui::draw_user_picture(question, *s.fonts.font, files), 0, 0, 0.84f);
    question.close();
    s.services.people = as_they_were;
    const auto who = host.people();
    pe::gfx::Image picture;
    (void)pe::gfx::load_jpeg(who[0].picture, &picture);
    save("U8-start-notice", pe::ui::draw_user_notice(*s.fonts.font, who[0].name, picture, 1.0f), 44, 44, 0.0f);
}

// PE_SHOTS=users: who is playing, at the top left of Home and the Library, and its page (with
// PE_CHARACTERS=<repository>/art/characters): three users, one of them hidden, a long name, one from the right to the left.
void user_pictures(Stage &s)
{
    // (Pictures are read once something draws them.)
    const auto shoot = [&s](const char *name, const char *on) {
        for (int i = 0; i < 12; ++i)
        {
            s.look();
            s.wait(0.05f);
        }
        s.shoot(name, on);
    };
    s.services.people = {{"Eden", true, {}, {}, 1, false, false}, {"Marina", false, "Nox", {}, 2, false, false},
                         {"Alexandra the Third", false, {}, {}, 1, false, false}};
    s.restart();
    s.wait(2.0f);
    shoot("U1-home-corner", "home");
    s.press({Key::up, Key::left}, 0.5f);
    s.page("library");
    s.wait(1.0f);
    s.press({Key::up}, 0.3f);
    s.press({Key::left, Key::left}, 0.6f);
    shoot("U2-library-corner-focus", "library");
    s.press({Key::cross}, 0.8f);
    s.press({Key::right}, 0.6f);
    shoot("U3-users", "profiles");
    s.press({Key::triangle}, 0.6f);
    shoot("U4-user-page", "profiles");
    s.press({Key::circle, Key::circle}, 0.6f);
    // "Not in my games", with as many users as there can be.
    const auto three = s.services.people;
    for (const char *name : {"Kit", "Nox", "Robin", "Player 7", "Player 8"})
        s.services.people.push_back({name, false, {}, {}, 1, false, name == std::string{"Nox"}});
    s.press({Key::touchpad}, 0.6f);
    s.press({Key::right, Key::triangle}, 0.6f);
    s.press({Key::down, Key::down, Key::down, Key::down, Key::cross}, 0.6f);
    s.press({Key::down, Key::cross, Key::down, Key::cross}, 0.4f);
    shoot("U10-not-in-my-games", "profiles");
    s.press({Key::circle}, 0.6f);
    shoot("U11-user-page-two-left-out", "profiles");
    s.press({Key::circle, Key::circle}, 0.6f);
    s.services.people = three;
    s.services.people[1].hidden = true;
    s.services.people.push_back({"\xD7\x90\xD7\x91\xD7\x99\xD7\x92\xD7\x99\xD7\x9C 2", false, {}, {}, 2, false, false});
    s.press({Key::touchpad}, 0.6f);
    s.press({Key::right, Key::right, Key::right, Key::right}, 0.2f);
    s.press({Key::cross}, 0.8f);
    shoot("U5-users-hidden-shown", "profiles");
    s.services.people[1].hidden = false;
    s.services.people.pop_back();
    // The narrowest: a long name in a painted look.
    s.services.choose_profile(2);
    pe::ui::Preferences prefs = s.services.preferences();
    const std::string look = std::exchange(prefs.surfaces, "street-cut");
    s.services.set_preferences(prefs);
    s.restart();
    s.page("library");
    shoot("U9-library-look-long-name", "library");
    prefs.surfaces = look;
    s.services.set_preferences(prefs);
    s.services.choose_profile(0);
    users_in_game(s);
}

// PE_SHOTS=profiles: the profiles alone, with their pictures (PE_CHARACTERS=<repository>/art/characters).
void profile_pictures(Stage &s)
{
    s.restart();
    s.wait(1.0f);
    s.page("settings");
    s.wait(1.0f);
    profile_steps(s);
}

void pictures(Stage &s)
{
    // Home, as it settles after the app opens.
    s.restart(true);
    s.wait(0.42f);
    s.shoot("00-arriving");
    s.wait(3.0f);
    s.shoot("01-home");
    s.press({Key::right});
    s.wait(0.6f);
    s.shoot("02-home-details-focus");
    // Down from Game details: the recent game under it (the third), not the first in the row.
    s.press({Key::down, Key::right});
    s.wait(0.6f);
    s.shoot("03-home-recent-focus");
    // Up from the last recent game: All games, right above it.
    s.press({Key::up});
    s.wait(0.6f);
    s.shoot("04-home-all-games-focus");
    // Right at the end of the row stays there (nothing wraps), and Right from All games does too.
    s.press({Key::down, Key::right, Key::right, Key::up, Key::right});
    s.wait(0.6f);
    s.shoot("04b-home-all-games-still");

    // The page bar: R1 to the Library and on to Settings, L1 back; the pages slide the way the bar
    // reads. At its right end the bar does not wrap; before its first page are the users.
    s.restart();
    s.wait(1.0f);
    s.press({Key::l1});
    s.wait(0.5f);
    s.shoot("N0-users-from-home-l1", "profiles"); // before the first page: who is playing
    s.press({Key::r1});
    s.wait(0.8f);
    s.shoot("N0-home-again-from-r1", "home");
    s.press({Key::r1});
    s.wait(0.12f);
    s.shoot("N3-page-sliding-to-library");
    s.wait(0.8f);
    s.shoot("N1-library-from-r1");
    s.press({Key::r1});
    s.wait(0.8f);
    s.press({Key::r1});
    s.wait(0.12f);
    s.shoot("N4-page-sliding-to-settings");
    s.wait(0.8f);
    s.press({Key::r1});
    s.wait(0.8f);
    s.shoot("N2-credits-from-r1", "credits");
    s.press({Key::r1});
    s.wait(0.8f);
    s.shoot("N2-about-from-r1", "about");
    s.press({Key::r1});
    s.wait(0.5f);
    s.shoot("N2b-about-r1-stays", "about");
    s.page("home");
    s.wait(0.12f);
    s.shoot("N5-page-sliding-back-home", "home");
    s.wait(0.8f);
    // A page under Settings (Game files) has no page bar: L1 and R1 page its list there.
    s.page("settings");
    s.wait(0.8f);
    for (int i = 0; i < 7; ++i)
        s.press({Key::down});
    s.press({Key::cross});
    s.wait(0.12f);
    s.shoot("N6-page-sliding-to-game-files");
    s.wait(0.8f);
    s.press({Key::r1});
    s.wait(0.6f);
    s.shoot("N7-game-files-r1-pages");

    // Library.
    s.restart();
    s.wait(1.0f);
    s.press({Key::r1}); // the Library: the next page of the bar
    s.wait(0.14f);
    s.shoot("05-opening-library");
    s.wait(1.2f);
    s.shoot("06-library");
    s.press({Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down,
             Key::down, Key::down});
    s.wait(0.8f);
    s.shoot("07-library-scrolled");
    // Nothing beside the list takes the focus: Left and Right change nothing.
    s.press({Key::left, Key::right});
    s.wait(0.3f);
    s.expect("library", "Left and Right in the Library");
    s.press({Key::triangle});
    s.wait(0.8f);
    s.shoot("09-game-settings", "game/Console mode");
    // The game's own Video: a renderer of its own, then the output's refresh rate.
    s.category("game/Video");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("49-game-video", "game/Video");
    s.press({Key::circle});
    s.choose("game/Video", "Renderer", 1);
    s.shoot("10-game-settings-changed", "game/Video");
    s.press({Key::circle});
    s.choose("game/Video", "Refresh rate", 2);
    s.shoot("40-game-refresh", "game/Video");
    s.press({Key::circle});
    // Its console mode: handheld, then docked again.
    s.choose("game/Console mode", "Console mode", 1);
    s.shoot("08-game-console-handheld", "game/Console mode");
    s.press({Key::circle});
    s.choose("game/Console mode", "Console mode", -1);
    s.press({Key::circle});
    // Its own Performance: Compile ahead switched on for this game only.
    s.choose("game/Performance", "Compile ahead", 2);
    s.shoot("50-game-performance", "game/Performance");
    s.press({Key::circle});
    // Its own Controls: a button mapping of its own, and A moved to another button.
    s.row("game/Controls", "Button mapping");
    s.wait(0.6f);
    s.shoot("51-game-controls", "game/Controls");
    s.press({Key::cross});
    s.wait(0.4f);
    s.press({Key::right});
    s.wait(0.6f);
    s.shoot("52-game-mapping", "mapping");
    {
        const pe::ui::GameSettings game = s.services.game_settings(0);
        if (game.renderer != 0 || game.refresh != 1 || game.performance[0] != 1 || !game.own_mapping ||
            game.mapping[0] != 2 || game.mapping[3] != 1)
        {
            std::fprintf(stderr, "error: the game's own settings did not reach the settings\n");
            s.ok = false;
        }
    }
    // Back in the game's settings: the kinds it changed say how many.
    s.press({Key::circle, Key::circle});
    s.wait(0.6f);
    s.shoot("53-game-settings-changed", "game/Controls");
    // Its RNG seed (Console memory, under Advanced options), typed on the keyboard. A text that is
    // no seed and a cancelled keyboard leave it as it was.
    {
        // The keyboard answers on a thread of its own: it is given a moment before the frames
        // that take its answer.
        const auto type = [&s](std::optional<std::int64_t> answer) {
            s.services.typed_seed = answer;
            s.press({Key::cross});
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            s.wait(0.4f);
        };
        const auto seed = [&s] { return s.services.game_settings(0).rng_seed; };
        s.row("game/Console memory", "Advanced options");
        s.press({Key::cross});
        s.wait(0.6f);
        s.step(Key::down);
        s.shoot("D0-game-system", "game/Console memory");
        const bool random = seed() == -1;
        type(1234);
        s.shoot("D1-game-system-seed", "game/Console memory");
        const bool typed = seed() == 1234;
        type(-1);
        s.shoot("D2-game-system-not-a-seed", "game/Console memory");
        type(std::nullopt);
        if (!random || !typed || seed() != 1234)
        {
            std::fprintf(stderr, "error: the game's RNG seed did not follow what was typed\n");
            s.ok = false;
        }
    }
    // The game's mods: the row, the list, one switched on, and a game that has none.
    s.category("game/Mods and cheats");
    s.wait(0.6f);
    s.shoot("35-game-mods-row", "game/Mods and cheats");
    s.press({Key::cross, Key::cross});
    s.wait(0.6f);
    s.shoot("36-mods", "mods");
    {
        // Left and Right do not switch a mod (Cross does).
        const auto enabled = [&s]
        {
            std::vector<bool> on;
            for (const pe::ui::Game &game : s.services.games())
                for (const pe::ui::Mod &mod : s.services.mods(game.title_id))
                    on.push_back(mod.enabled);
            return on;
        };
        const std::vector<bool> before = enabled();
        s.press({Key::down, Key::right, Key::left});
        if (enabled() != before)
        {
            std::fprintf(stderr, "error: Left or Right switched a mod\n");
            s.ok = false;
        }
    }
    s.press({Key::cross});
    s.wait(0.4f);
    s.shoot("37-mods-switched", "mods");
    // A mod that lists several cheats: each has its switch, and one frame rate takes the place
    // of the other.
    // The Cheats part: two tabs on.
    s.press({Key::r1, Key::r1});
    s.press({Key::down, Key::down, Key::cross});
    s.wait(0.6f);
    s.shoot("46-mods-cheats", "mods");
    // GameBanana's mods, one mod's page, and its download under way.
    s.press({Key::l1});
    s.wait(0.6f);
    s.shoot("70-mods-browse", "mods");
    s.press({Key::down, Key::cross});
    s.wait(0.8f);
    s.shoot("71-mod-page", "mods");
    s.press({Key::cross});
    s.wait(0.4f);
    s.shoot("72-mod-install", "mods");
    s.press({Key::cross, Key::circle});
    // All of this game's mods off at once, and on again.
    s.press({Key::circle});
    s.row("game/Mods and cheats", "Use mods");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("44-game-mods-off", "game/Mods and cheats");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("45-game-mods-on", "game/Mods and cheats");
    s.category("game/Mods and cheats");
    s.press({Key::cross, Key::cross});
    s.wait(0.6f);
    s.services.has_mods = false;
    s.press({Key::circle, Key::cross});
    s.wait(0.6f);
    s.shoot("38-mods-none", "mods");
    s.press({Key::square});
    s.wait(0.4f);
    s.shoot("39-mods-folder-made", "mods");
    s.services.has_mods = true;
    s.press({Key::circle});
    // Its save data: copied out, and one copied in asked first.
    s.category("game/Save data");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("32-game-save-data", "game/Save data");
    s.press({Key::down, Key::cross});
    s.wait(0.4f);
    s.shoot("33-game-save-asked", "game/Save data");
    s.press({Key::up, Key::cross});
    s.wait(0.4f);
    s.shoot("34-game-save-exported", "game/Save data");
    s.press({Key::circle, Key::circle});
    s.wait(0.6f);
    s.expect("library", "11-launching");
    s.press({Key::cross});
    s.wait(0.30f);
    s.shoot("11-launching");
    s.wait(0.32f);
    s.shoot("12-launching-late");

    // A newer release the app cannot install itself: the notification at the top right, for ten
    // seconds.
    s.restart();
    s.wait(1.0f);
    s.services.update_version = "v1.000.060";
    s.services.update_installable = false;
    s.wait(1.2f);
    s.shoot("58-update-notice");
    s.wait(9.5f);
    s.shoot("59-update-notice-gone");
    s.services.update_installable = true;

    // One it can: the offer when the app opens, then the install (a step per frame in the
    // preview: 40 preparing, 360 downloading, 120 unpacking).
    s.services.update_version = "v1.000.060";
    s.restart(true);
    s.wait(2.6f);
    s.shoot("70-update-offer");
    s.press({Key::right, Key::right});
    s.wait(0.4f);
    s.shoot("71-update-offer-skip");
    s.press({Key::left, Key::left, Key::cross});
    s.wait(0.3f);
    s.shoot("72-update-preparing");
    s.wait(3.2f);
    s.shoot("73-update-downloading");
    s.wait(3.5f);
    s.shoot("74-update-unpacking");
    s.wait(2.2f);
    s.shoot("75-update-ready");
    s.wait(0.9f);
    s.shoot("76-update-ready-late");
    // Cancelled while it downloads: the dialog closes, nothing changed.
    s.services.update_version = "v1.000.060";
    s.restart(true);
    s.wait(2.6f);
    s.press({Key::cross});
    s.wait(1.5f);
    s.press({Key::circle});
    s.wait(0.1f);
    s.shoot("77-update-cancelling");
    s.wait(1.0f);
    s.shoot("78-update-cancelled");
    // A failure: what went wrong, and Try again or Close.
    s.services.update_version = "v1.000.060";
    s.services.update_fails = true;
    s.restart(true);
    s.wait(2.6f);
    s.press({Key::cross});
    s.wait(7.4f);
    s.shoot("79-update-failed");
    s.services.update_fails = false;

    // The release notes: What's new on the offer opens them; they scroll a few lines at a time
    // (Up/Down) or a page (L1/R1), give a little at the end, and Circle goes back to the offer.
    s.services.update_version = "v1.000.060";
    s.restart(true);
    s.wait(2.6f);
    s.press({Key::right});
    s.wait(0.4f);
    s.shoot("80-update-offer-whats-new");
    s.press({Key::cross});
    s.wait(0.12f);
    s.shoot("81-update-notes-opening");
    s.wait(1.0f);
    s.shoot("82-update-notes");
    s.press({Key::down, Key::down}, 0.15f);
    s.wait(0.6f);
    s.shoot("83-update-notes-scrolled");
    s.press({Key::r1, Key::r1, Key::r1}, 0.15f);
    s.wait(0.7f);
    s.shoot("84-update-notes-end");
    s.press({Key::down});
    s.wait(0.05f);
    s.shoot("85-update-notes-end-give");
    s.press({Key::right});
    s.wait(0.4f);
    s.shoot("86-update-notes-back-button");
    s.press({Key::circle});
    s.wait(0.5f);
    s.shoot("87-update-offer-after-notes");
    // A release without notes: two buttons, as before.
    const std::string notes = s.services.update_notes;
    s.services.update_notes.clear();
    s.services.update_version = "v1.000.060";
    s.restart(true);
    s.wait(2.6f);
    s.shoot("88-update-offer-no-notes", "update");
    // Notes the catalog cut short end with where the rest is.
    s.services.update_notes = notes;
    s.services.update_notes_truncated = true;
    s.services.update_version = "v1.000.060";
    s.restart(true);
    s.wait(2.6f);
    s.press({Key::triangle});
    s.wait(1.2f);
    // (The preview draws only when it takes a picture; the notes are laid out when first drawn.)
    s.shoot("89-update-notes-truncated", "update");
    s.press({Key::r1, Key::r1, Key::r1, Key::r1}, 0.15f);
    s.wait(0.8f);
    s.shoot("89-update-notes-truncated-end");
    s.services.update_notes_truncated = false;

    // A game's file taken away while the menu shows it: within a moment it leaves the home screen
    // (another recent game takes its place) and the Library.
    s.restart();
    s.wait(1.0f);
    for (const pe::ui::Game &game : s.services.games())
        if (game.name == "Echoes of the Valley")
            s.services.removed.push_back(game.file);
    s.wait(2.5f);
    s.shoot("56-home-game-removed");
    s.press({Key::r1}); // the Library: the next page of the bar
    s.wait(1.2f);
    s.shoot("57-library-game-removed");
    s.services.removed.clear();

    // Settings and its dialogs.
    s.restart();
    s.wait(1.0f);
    s.page("settings");
    s.wait(1.0f);
    s.shoot("13-settings", "settings/Video");
    profile_steps(s);
    s.press({Key::circle});
    s.wait(0.4f);
    s.category("settings/Video");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("14-video", "settings/Video");
    s.press({Key::circle});
    s.choose("settings/Video", "Resolution", 1);
    s.shoot("15-video-saved", "settings/Video");
    s.press({Key::circle});
    s.choose("settings/Video", "Refresh rate", 1);
    s.shoot("41-video-refresh", "settings/Video");
    // Far down the list: it scrolls to the row.
    s.press({Key::circle});
    s.row("settings/Video", "FPS overlay");
    s.wait(0.6f);
    s.shoot("43-video-overlay", "settings/Video");
    s.press({Key::circle});
    // Performance: seven of its switches, five of them under Advanced options. Asynchronous shaders
    // and Reactive flushing start on, the others off, and a press on each one reaches the settings.
    s.category("settings/Performance");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("46-performance", "settings/Performance");
    s.press({Key::circle});
    {
        const auto states = [&s]
        {
            const pe::ui::Preferences p = s.services.preferences();
            return std::array<bool, 7>{p.block_list, p.async_shaders, p.fast_gpu, p.unsafe_cpu,
                                       p.unsafe_dma, p.reactive_flushing, p.skip_invalidation};
        };
        constexpr std::array<const char *, 7> names{"Compile ahead",        "Asynchronous shaders",
                                                    "Faster GPU emulation", "Faster CPU emulation",
                                                    "Faster DMA",           "Reactive flushing",
                                                    "Skip CPU invalidation"};
        const std::array<bool, 7> start = states();
        bool reached = start == std::array<bool, 7>{false, true, false, false, false, true, false};
        std::array<bool, 7> expected = start;
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            s.row("settings/Performance", names[i]);
            // Left and Right on a switch change nothing.
            if (i == 0)
            {
                s.press({Key::right});
                reached = reached && states() == start;
                s.row("settings/Performance", names[i]);
            }
            s.press({Key::cross});
            expected[i] = !start[i];
            reached = reached && states() == expected;
            if (i == 2)
            {
                s.wait(0.6f);
                s.shoot("47-performance-changed", "settings/Performance");
            }
        }
        // The last one: the list scrolled to it.
        s.wait(0.6f);
        s.shoot("48-performance-scrolled", "settings/Performance");
        if (!reached)
        {
            std::fprintf(stderr, "error: the Performance switches did not reach the settings\n");
            s.ok = false;
        }
    }
    s.press({Key::circle});
    s.category("settings/Audio");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("16-audio", "settings/Audio");
    {
        // Interface sounds: Cross opens the sets (cards side by side); Right only highlights Soft,
        // Cross puts it in use (its select is the preview) and closes them; the same for Retro after
        // it; Right past the last set is the end-of-list bump. Classic is put back for the pictures
        // after.
        s.press({Key::circle});
        s.row("settings/Audio", "Interface sounds");
        s.press({Key::cross});
        s.wait(0.8f);
        s.press({Key::right});
        s.wait(0.4f);
        s.shoot("16b-interface-sounds");
        s.press({Key::cross});
        s.wait(0.4f);
        const bool classic = s.services.preferences().interface_sounds == "classic";
        s.shoot("16c-interface-sounds-classic");
        s.press({Key::cross});
        s.wait(0.6f);
        s.press({Key::right, Key::cross});
        s.wait(0.4f);
        const bool retro = s.services.preferences().interface_sounds == "retro";
        s.shoot("16d-interface-sounds-retro");
        s.press({Key::cross});
        s.wait(0.6f);
        s.press({Key::right});
        const bool bumped = !s.heard.empty() && s.heard.back() == pe::audio::Cue::boundary;
        s.wait(0.4f);
        s.press({Key::left, Key::left, Key::cross});
        const bool soft = s.services.preferences().interface_sounds == "soft";
        if (!soft || !retro || !bumped || !classic)
        {
            std::fprintf(stderr, "error: Interface sounds: classic=%d retro=%d bump=%d back to soft=%d\n", classic, retro,
                         bumped, soft);
            s.ok = false;
        }
        s.wait(0.6f);
    }
    s.category("settings/Controls");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("17-controls", "settings/Controls");
    // Vibration strength: a step (25%) down in its cards, and back up.
    s.press({Key::circle});
    s.choose("settings/Controls", "Vibration strength", -1);
    s.shoot("56-controls-strength", "settings/Controls");
    const int weaker = s.services.preferences().vibration_strength;
    s.press({Key::circle});
    s.choose("settings/Controls", "Vibration strength", 1);
    if (weaker != 75 || s.services.preferences().vibration_strength != 100)
    {
        std::fprintf(stderr, "error: the vibration strength did not reach the settings\n");
        s.ok = false;
    }
    // The menu's own rumble: Strong, with the games' vibration off (it does not matter to it), then
    // both back. Each cue says what the rumble tells apart: a switch on or off, a page's way.
    s.press({Key::circle});
    s.choose("settings/Controls", "Menu vibration", 1);
    s.shoot("57-controls-menu-rumble", "settings/Controls");
    const int stronger = s.launcher->menu_rumble();
    s.press({Key::circle});
    s.row("settings/Controls", "Vibration");
    s.press({Key::cross});
    s.wait(0.2f);
    const pe::audio::CueEvent off = s.heard.back();
    const bool on_its_own = s.services.preferences().menu_rumble == 3 && !s.services.preferences().vibration;
    s.press({Key::cross});
    s.wait(0.2f);
    const pe::audio::CueEvent on = s.heard.back();
    s.press({Key::circle});
    s.choose("settings/Controls", "Menu vibration", -1);
    const auto felt = [](const pe::audio::CueEvent &event, pe::audio::Cue cue, int way) {
        return event.cue == cue && event.way == way && event.pressed;
    };
    if (stronger != 3 || !on_its_own || s.services.preferences().menu_rumble != 2 ||
        !felt(off, pe::audio::Cue::toggle, -1) || !felt(on, pe::audio::Cue::toggle, 1))
    {
        std::fprintf(stderr, "error: Menu vibration: strong=%d alone=%d off=%d/%d/%d on=%d/%d/%d\n", stronger, on_its_own,
                     static_cast<int>(off.cue), off.way, off.pressed, static_cast<int>(on.cue), on.way, on.pressed);
        s.ok = false;
    }
    // The button mapping: B moved to Circle takes A's place (A gets Cross), then all back.
    s.press({Key::circle});
    s.row("settings/Controls", "Button mapping");
    s.wait(0.4f);
    s.shoot("54-controls-mapping-row", "settings/Controls");
    s.press({Key::cross, Key::down, Key::right});
    s.wait(0.6f);
    s.shoot("55-mapping", "mapping");
    const pe::ui::ButtonMapping moved = s.services.preferences().mapping;
    s.press({Key::square});
    s.wait(0.4f);
    if (moved[0] != 0 || moved[1] != 1 || s.services.preferences().mapping != pe::ui::kDefaultMapping)
    {
        std::fprintf(stderr, "error: the button mapping did not reach the settings\n");
        s.ok = false;
    }
    s.press({Key::circle});
    s.wait(0.4f);
    s.category("settings/Appearance");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("30-accessibility", "settings/Appearance");
    // The second accent colour, then the theme's own again: a setting of high contrast (a theme has its own colour).
    s.press({Key::circle});
    s.row("settings/Appearance", "High contrast");
    s.press({Key::cross}, 0.4f);
    s.press({Key::circle});
    s.choose("settings/Appearance", "Accent color", 1);
    s.shoot("33-theme-accent", "settings/Appearance");
    s.press({Key::circle});
    s.choose("settings/Appearance", "Accent color", -1);
    if (!s.services.preferences().accent.empty())
    {
        std::fprintf(stderr, "error: the accent did not return to the theme's own\n");
        s.ok = false;
    }
    s.press({Key::circle});
    s.row("settings/Appearance", "High contrast");
    s.press({Key::cross}, 0.4f);
    s.press({Key::circle});
    s.row("settings/Appearance", "Reduce motion");
    s.wait(0.6f);
    s.shoot("31-accessibility-motion", "settings/Appearance");
    // The app's background: its cards with their pictures; another one, then the tree house again.
    s.press({Key::circle});
    s.row("settings/Appearance", "App background");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("31d-app-background-cards", "settings/Appearance");
    s.press({Key::right, Key::cross});
    s.wait(0.6f);
    const bool chosen = s.services.preferences().app_background == "village-in-the-air";
    s.shoot("31e-app-background-chosen", "settings/Appearance");
    s.press({Key::circle});
    s.choose("settings/Appearance", "App background", -1);
    if (!chosen || s.services.preferences().app_background != "tree-house")
    {
        std::fprintf(stderr, "error: App background did not reach the settings\n");
        s.ok = false;
    }
    // Art for Home (headless/background_art.h): switched on, then the SteamGridDB key's row.
    s.press({Key::circle});
    s.row("settings/Appearance", "Download game art");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("31b-background-art", "settings/Appearance");
    if (!s.services.preferences().background_art)
    {
        std::fprintf(stderr, "error: Download game art did not reach the settings\n");
        s.ok = false;
    }
    s.press({Key::down});
    s.wait(0.6f);
    s.shoot("31c-background-art-key", "settings/Appearance");
    s.wait(1.5f);
    s.shoot("31d-background-art-key-later", "settings/Appearance");
    s.press({Key::up, Key::cross});
    s.wait(0.4f);
    s.category("settings/Diagnostics");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("18-diagnostics", "settings/Diagnostics");
    s.press({Key::down});
    s.wait(0.6f);
    s.shoot("18b-diagnostics-logs-at-once", "settings/Diagnostics");
    s.row("settings/Diagnostics", "Make a report to share");
    s.wait(0.6f);
    s.shoot("18c-diagnostics-report", "settings/Diagnostics");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("18d-diagnostics-report-made", "settings/Diagnostics");
    s.row("settings/Game files", "Game files folder");
    s.press({Key::cross});
    s.wait(1.0f);
    s.shoot("19-game-files", "files");
    s.press({Key::down, Key::down, Key::triangle});
    s.wait(0.6f);
    s.shoot("20-game-files-saved", "files");
    s.press({Key::circle});
    s.wait(0.5f);
    s.row("settings/Multiplayer", "Rooms");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("B0-multiplayer-choice", "multiplayer");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("B1-public-rooms", "multiplayer");
    const auto check_room = [&](bool condition, const char* label) {
        if (!condition) { std::fprintf(stderr, "Room preview failed: %s\n", label); s.ok = false; }
    };
    s.press({Key::down, Key::down, Key::down, Key::cross});
    check_room(s.services.room.phase == Eden::Multiplayer::Phase::Idle, "incompatible join blocked");
    s.shoot("B2-public-incompatible", "multiplayer");
    s.press({Key::up, Key::cross}); // Password dialog cancelled by preview service.
    s.shoot("B3-public-password-cancelled", "multiplayer");
    s.wait(0.8f);
    check_room(s.services.last_room_connection.host.empty(), "cancelled password does not join");
    s.press({Key::up, Key::cross});
    s.wait(0.8f);
    check_room(s.services.last_room_connection.host == "192.0.2.1", "selected endpoint");
    check_room(s.services.last_room_connection.password.empty(), "private password isolated");
    check_room(s.services.saved_room.host == "127.0.0.1" && s.services.saved_room.port == 24872 &&
               s.services.saved_room.password == "private-secret", "public join keeps the saved private room");
    s.press({Key::square, Key::circle});
    s.press({Key::down, Key::cross});
    s.wait(0.8f);
    s.shoot("C0-multiplayer-offline");
    s.press({Key::down, Key::down, Key::down, Key::down, Key::cross});
    s.wait(0.8f);
    s.shoot("C1-multiplayer-connecting");
    if (s.services.room.phase != Eden::Multiplayer::Phase::Connecting) s.ok = false;
    s.services.room = {Eden::Multiplayer::Phase::Connected, "", "Friends' room",
        {"PlayerPS5 - Kart Carnival 8 Deluxe (3.0.3)", "Desktop player - Kart Carnival 8 Deluxe (3.0.3)"}};
    s.wait(0.8f);
    s.shoot("C2-multiplayer-connected");
    s.press({Key::circle, Key::down, Key::cross});
    s.shoot("C2a-private-while-connected");
    for (int i = 3; i <= 16; ++i) s.services.room.members.push_back("Player " + std::to_string(i));
    s.wait(0.2f);
    for (int i = 0; i < 20; ++i) s.press({Key::down});
    s.shoot("C2b-multiplayer-members-bottom");
    s.services.room.members.resize(2);
    s.wait(0.2f);
    s.shoot("C2c-multiplayer-members-shrink");
    s.press({Key::cross});
    if (s.services.room.phase != Eden::Multiplayer::Phase::Idle) s.ok = false;
    s.services.room = {Eden::Multiplayer::Phase::Failed, "Connection lost. Check your internet connection, then rejoin the room before restarting Local Wireless in the game.", {}, {}};
    s.wait(0.8f);
    s.shoot("C3-multiplayer-lost");
    s.services.room.error = "Room join timed out. The server connection opened, but room acceptance did not finish. Retry; if it repeats, ask the host to check the server log.";
    s.wait(7.0f); // Failure remains visible after transient notices expire.
    s.shoot("C3a-private-timeout");
    check_room(s.services.room.phase == Eden::Multiplayer::Phase::Failed, "failure persists");
    s.press({Key::circle});
    s.shoot("C3b-choice-timeout");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("C3c-public-timeout");
    s.services.room.error = "Incorrect password. Enter the room password again; it is case-sensitive.";
    s.wait(0.8f);
    s.shoot("C3d-public-password");
    s.press({Key::circle, Key::down, Key::cross});
    s.press({Key::square});
    s.wait(0.5f);
    if (s.services.room.phase != Eden::Multiplayer::Phase::Idle) s.ok = false;
    s.press({Key::circle, Key::circle});
    s.row("settings/Language", "Game language");
    s.press({Key::cross});
    s.wait(1.0f);
    s.shoot("21-language", "settings/Language");
    s.press({Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down,
             Key::down, Key::down, Key::cross});
    s.wait(0.8f);
    s.shoot("22-language-chosen", "settings/Language");

    s.services.room = {Eden::Multiplayer::Phase::Connected, "", "Friends' room", {"PlayerPS5"}};
    s.restart();
    s.wait(1.0f);
    s.shoot("C4-home-room-connected");
    s.services.room = {};
    s.wait(0.5f);
    s.shoot("C5-home-room-disconnected");
    s.page("settings");
    s.wait(0.8f);
    s.shoot("C6-settings-multiplayer-off");

    // Two profiles: the home screen names who is playing.
    s.services.add_profile();
    s.restart();
    s.wait(2.0f);
    s.shoot("64-home-two-profiles");
    s.services.people.resize(1);

    // About.
    s.restart();
    s.wait(1.0f);
    s.page("about");
    s.wait(1.0f);
    s.shoot("23-about", "about");

    // What the home screen says when something is wrong, and before any game was played.
    s.services.keys_ready = false;
    s.services.has_history = false;
    s.restart();
    s.wait(2.0f);
    s.shoot("24-home-setup-required");
    s.services.has_history = true;
    s.restart();
    s.wait(2.0f);
    s.shoot("24b-home-unencrypted-only");
    s.page("settings");
    s.wait(1.0f);
    s.category("settings/Diagnostics");
    s.wait(1.0f);
    s.shoot("24c-diagnostics-no-keys", "settings/Diagnostics");
    s.press({Key::cross});
    s.wait(1.0f);
    s.shoot("24d-diagnostics-no-keys-open", "settings/Diagnostics");
    // The same long line in a painted look, whose page is its own.
    {
        const pe::ui::Preferences plain = s.services.preferences();
        pe::ui::Preferences painted = plain;
        painted.surfaces = "vesper-plates";
        s.services.set_preferences(painted);
        s.restart();
        s.wait(2.0f);
        s.page("settings");
        s.wait(1.0f);
        s.category("settings/Diagnostics");
        s.wait(1.0f);
        s.shoot("24e-diagnostics-no-keys-painted", "settings/Diagnostics");
        s.press({Key::cross});
        s.wait(1.0f);
        s.shoot("24f-diagnostics-no-keys-painted-open", "settings/Diagnostics");
        // Appearance has the longest explanations.
        s.press({Key::circle}, 0.6f);
        s.category("settings/Appearance");
        s.wait(1.0f);
        s.shoot("24g-appearance-painted", "settings/Appearance");
        s.press({Key::cross});
        s.wait(1.0f);
        s.shoot("24h-appearance-painted-open", "settings/Appearance");
        s.services.set_preferences(plain);
    }
    s.services.keys_ready = true;
    s.services.launch_error = "The game's keys are missing from prod.keys.";
    s.restart();
    s.wait(2.0f);
    s.shoot("25-home-launch-failed");
    s.services.launch_error.clear();
    s.services.crash_report = "/data/Tengu/logs/crash-20261001-213000.txt";
    s.restart();
    s.wait(2.0f);
    s.shoot("25b-home-crash-report");
    s.services.crash_report.clear();
    s.services.has_history = false;
    s.restart();
    s.wait(2.0f);
    s.shoot("26-home-first-run");
    s.services.has_history = true;

    // Controllers: one, then a third one joining (caught mid-bounce), then all four.
    s.services.connected_controllers = 0b0001;
    s.restart();
    s.wait(2.0f);
    s.shoot("27-home-one-controller");
    s.services.connected_controllers = 0b0101;
    s.wait(0.2f);
    s.shoot("28-home-controller-joining");
    s.services.connected_controllers = 0b1111;
    s.wait(2.0f);
    s.shoot("29-home-four-controllers");
    s.services.connected_controllers = 0b0011;

    // Games on download sources: listed beside the console's own, on their sources until downloaded.
    s.services.has_server = true;
    s.restart();
    s.wait(1.0f);
    s.press({Key::r1}); // the Library: the next page of the bar
    s.wait(1.2f);
    s.press({Key::down, Key::down, Key::down, Key::down, Key::down}); // Lighthouse Keeper
    s.wait(0.6f);
    s.shoot("80-library-server-game");
    // Square: into the download queue; it starts at once.
    s.press({Key::square});
    s.wait(0.5f);
    s.shoot("81-library-queued");
    s.wait(2.0f);
    s.shoot("82-library-downloading");
    // Cross on another: played once it is downloaded, after the one downloading.
    s.press({Key::down, Key::down, Key::down}); // Orbit Postman
    s.wait(0.4f);
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("83-download-waiting");
    // Its turn: it goes on from where it was, what it had read first for the check of its contents.
    for (int frame = 0; frame < 1200; ++frame)
    {
        bool checking = false;
        for (const pe::ui::Download &download : s.services.downloads_now())
            checking = checking || download.state == pe::ui::DownloadState::verifying;
        if (checking)
            break;
        s.frame();
    }
    s.wait(0.3f);
    s.shoot("83b-download-checking");
    s.wait(4.0f);
    s.shoot("84-download-running");
    // Done: the dialog closes and the game starts.
    for (int frame = 0; frame < 900 && s.launcher->selected_game().empty(); ++frame)
        s.frame();
    s.wait(0.3f);
    s.shoot("85-download-done-starting");
    {
        bool joined = false;
        for (const pe::ui::Game &game : s.services.games())
            joined = joined || (game.name == "Orbit Postman" && !game.remote);
        if (!joined || s.launcher->selected_game().empty())
        {
            std::fprintf(stderr, "error: a downloaded game did not join the library and start\n");
            s.ok = false;
        }
    }
    // A downloaded game from the server is deleted from the console in its settings, asked first.
    s.restart();
    s.wait(1.0f);
    s.press({Key::r1}); // the Library: the next page of the bar
    s.wait(1.2f);
    s.press({Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down}); // Orbit Postman
    s.wait(0.6f);
    s.shoot("94-library-downloaded");
    s.press({Key::triangle});
    s.wait(0.6f);
    s.row("game/Delete", "Delete from this console");
    s.wait(0.6f);
    s.shoot("95-game-delete-row", "game/Delete");
    s.press({Key::cross});
    s.wait(0.4f);
    s.shoot("96-game-delete-asked", "game/Delete");
    s.press({Key::cross});
    s.wait(1.0f);
    s.shoot("97-library-deleted", "library");
    {
        bool remote = false;
        for (const pe::ui::Game &game : s.services.games())
            remote = remote || (game.name == "Orbit Postman" && game.remote);
        if (!remote)
        {
            std::fprintf(stderr, "error: a deleted game is not on the server only again\n");
            s.ok = false;
        }
    }
    // A download that stops part way: try again, cancel or close.
    s.services.download_fails = true;
    s.restart();
    s.wait(1.0f);
    s.press({Key::r1}); // the Library: the next page of the bar
    s.wait(1.2f);
    s.press({Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down,
             Key::down, Key::down, Key::down}); // Rune Gardens
    s.wait(0.4f);
    // Two sources have it: which one, first.
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("98-choose-source", "source");
    s.press({Key::cross});
    s.wait(5.0f);
    s.shoot("86-download-failed");
    s.press({Key::circle});
    s.wait(0.6f);
    s.shoot("87-library-download-failed");
    // Settings > Downloads: the sources and the queue.
    s.press({Key::circle});
    s.wait(0.8f);
    s.page("settings");
    s.wait(1.0f);
    s.row("settings/Downloads", "Sources and queue");
    s.wait(0.6f);
    s.shoot("88-settings-downloads", "settings/Downloads");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("89-downloads", "sources");
    s.press({Key::down});
    s.wait(0.6f);
    s.shoot("90-downloads-failed-row", "sources");
    s.press({Key::square});
    s.wait(0.6f);
    s.shoot("91-downloads-cancelled", "sources");
    s.services.download_fails = false;
    // The server cannot be reached, and no server at all.
    s.services.server_fails = true;
    s.press({Key::circle});
    s.wait(0.6f);
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("92-downloads-source-offline", "sources");
    s.services.server_fails = false;
    s.services.has_server = false;
    s.restart();
    s.wait(1.0f);
    s.page("settings");
    s.wait(1.0f);
    s.row("settings/Downloads", "Sources and queue");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("93-downloads-not-set-up", "sources");

    // Save sync: before a game starts its save data is put in step with the server's.
    s.services.save_sync_on = true;
    s.restart();
    s.wait(1.0f);
    s.press({Key::r1}); // the Library: the next page of the bar
    s.wait(1.2f);
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("A0-save-sync-working");
    // Both changed: the player chooses.
    s.services.save_sync_conflict = true;
    s.wait(2.0f);
    s.shoot("A1-save-sync-conflict", "save_sync");
    s.press({Key::down});
    s.wait(0.4f);
    s.shoot("A2-save-sync-conflict-server", "save_sync");
    s.press({Key::cross});
    for (int frame = 0; frame < 600 && s.launcher->selected_game().empty(); ++frame)
        s.frame();
    if (s.launcher->selected_game().empty())
    {
        std::fprintf(stderr, "error: the game did not start after its save data was synced\n");
        s.ok = false;
    }
    // The server cannot be reached: play anyway, try again, or not.
    s.services.save_sync_fails = true;
    s.restart();
    s.wait(1.0f);
    s.press({Key::r1}); // the Library: the next page of the bar
    s.wait(1.2f);
    s.press({Key::cross});
    s.wait(3.0f);
    s.shoot("A3-save-sync-failed", "save_sync");
    s.press({Key::down, Key::down, Key::cross});
    s.wait(0.8f);
    s.services.save_sync_fails = false;
    // After a game, once the menu is back: its save data goes up, with a notice.
    s.services.played("Starfall Odyssey");
    s.restart(false);
    s.wait(2.4f);
    s.shoot("A4-save-sync-backed-up");
    // A server too old for the save sync: before a game, play anyway or not; after one, confirmed.
    s.services.save_sync_too_old = true;
    s.restart();
    s.wait(1.0f);
    s.press({Key::r1}); // the Library: the next page of the bar
    s.wait(1.2f);
    s.press({Key::cross});
    s.wait(3.0f);
    s.shoot("A5-save-sync-too-old", "save_sync");
    s.press({Key::circle});
    s.wait(0.8f);
    s.services.played("Starfall Odyssey");
    s.restart(false);
    s.wait(3.0f);
    s.shoot("A6-save-sync-too-old-after", "save_sync");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("A7-save-sync-too-old-confirmed");
    s.services.save_sync_too_old = false;
    s.services.save_sync_on = false;

    // Settings > Save sync: the profiles and their servers; pairing one by a QR code.
    s.restart();
    s.wait(1.0f);
    s.page("settings");
    s.wait(1.0f);
    s.row("settings/Save sync", "Users and servers");
    s.wait(0.6f);
    s.shoot("B0-settings-save-sync", "settings/Save sync");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("B1-save-sync-profiles", "sync_setup");
    s.press({Key::cross});
    s.wait(0.6f);
    s.shoot("B2-save-sync-choose-server", "sync_setup");
    s.press({Key::cross});
    s.wait(1.5f);
    s.shoot("B3-pairing-code", "pairing");
    s.wait(10.0f);
    s.shoot("B4-pairing-done", "pairing");
    s.press({Key::cross});
    s.wait(0.8f);
    s.shoot("B5-save-sync-paired", "sync_setup");
    s.press({Key::down, Key::square});
    s.wait(0.4f);
    s.shoot("B6-save-sync-unlink-asked", "sync_setup");
}

// A walk through the launcher, one frame per call of frame().
void tour(Stage &s)
{
    s.services.connected_controllers = 0b0001;
    s.restart(true);
    s.wait(2.0f);
    // A second controller is switched on, then a third.
    s.services.connected_controllers = 0b0011;
    s.wait(1.2f);
    s.services.connected_controllers = 0b0111;
    s.wait(1.4f);
    // Home: along the hero's buttons, down to the recent games, along them, up to All games.
    s.press({Key::right, Key::left, Key::down, Key::right, Key::right, Key::up}, 0.32f);
    s.wait(0.5f);
    // R1: the Library. Through the list, into the right pane (console mode, then Handheld), down
    // to the Mods switch, back to the list.
    s.press({Key::r1});
    s.wait(1.0f);
    s.press({Key::down, Key::down, Key::down, Key::down, Key::down, Key::down, Key::down,
             Key::down, Key::up, Key::up},
            0.22f);
    s.press({Key::right}, 0.5f);
    s.press({Key::right}, 0.6f);
    s.press({Key::down}, 0.5f);
    s.press({Key::circle}, 0.6f);
    s.press({Key::triangle}, 0.8f);
    s.press({Key::down, Key::right, Key::down, Key::right}, 0.4f);
    s.press({Key::circle}, 0.6f);
    s.press({Key::circle}, 0.8f);
    // Settings; its Video dialog.
    s.page("settings");
    s.wait(0.9f);
    s.press({Key::down, Key::down, Key::up}, 0.3f);
    s.press({Key::cross}, 0.8f);
    s.press({Key::right, Key::down, Key::left}, 0.4f);
    s.press({Key::circle}, 0.6f);
    // R1: Credits; L1 three times: back to Home, page by page.
    s.press({Key::r1}, 0.9f);
    s.press({Key::l1}, 0.6f);
    s.press({Key::l1}, 0.6f);
    s.press({Key::l1}, 0.9f);
    s.press({Key::cross});
    s.wait(1.2f);
}

// PE_TOUR=<a character's look> (PE_CHARACTERS as above), 30 frames a second: Home, the Library, Achievements and back.
void character_look_tour(Stage &s, const char *id)
{
    int frame = 0;
    const auto film = [&](float seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
        {
            s.look();
            s.launcher->update(1.0f / 60.0f);
            for (const pe::audio::CueEvent &cue : s.launcher->take_cues())
                s.heard.push_back(cue);
            if (++frame % 2 == 0)
                s.emit();
        }
    };
    const auto press = [&](Key key, float seconds) {
        s.launcher->press(key);
        film(seconds);
    };
    pe::ui::Preferences p = s.services.preferences();
    p.surfaces = id;
    s.services.set_preferences(p);
    s.services.connected_controllers = 0b0011;
    s.restart(false);
    for (int i = 0; i < 400; ++i) // the figure and the covers
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        s.look();
        s.launcher->update(1.0f / 60.0f);
        (void)s.launcher->take_cues();
    }
    film(2.0f);
    press(Key::right, 1.0f);
    press(Key::right, 1.0f);
    press(Key::left, 1.0f);
    press(Key::down, 0.8f);
    press(Key::right, 0.8f);
    press(Key::r1, 1.4f);
    for (int i = 0; i < 3; ++i)
        press(Key::down, 0.8f);
    press(Key::up, 1.0f);
    press(Key::r1, 1.6f);
    for (int i = 0; i < 3; ++i)
        press(Key::down, 0.8f);
    press(Key::l1, 1.0f);
    press(Key::l1, 1.8f);
}

// PE_TOUR=looks: the Library in two looks: down four games, up one, to the next page and back.
void looks_tour(Stage &s)
{
    s.services.connected_controllers = 0b0011;
    for (const char *look : {"street-cut", "street-beat"})
    {
        pe::ui::Preferences p = s.services.preferences();
        p.surfaces = look;
        s.services.set_preferences(p);
        s.tour = false; // until the page and its covers are there
        s.restart();
        const auto settle = [&s](float seconds) {
            for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                s.frame();
                s.look();
            }
        };
        settle(1.6f);
        s.page("library");
        settle(1.6f);
        s.tour = true;
        s.wait(0.7f);
        s.press({Key::down, Key::down, Key::down, Key::down}, 0.55f);
        s.press({Key::up}, 0.8f);
        s.press({Key::r1}, 0.9f);
        s.press({Key::l1}, 1.2f);
    }
}

// PE_TOUR=update: the app opens with a newer release listed; the offer, Update now, the download
// and unpacking, and EglantinePS5 closing for the update.
void update_tour(Stage &s)
{
    s.services.connected_controllers = 0b0001;
    s.services.update_version = "v1.000.060";
    s.restart(true);
    s.wait(3.4f);
    // What's new: the notes open, scroll down a little at a time, a page, then back.
    s.press({Key::right}, 0.6f);
    s.press({Key::cross}, 1.6f);
    s.press({Key::down}, 0.7f);
    s.press({Key::down}, 0.7f);
    s.press({Key::down}, 0.9f);
    s.press({Key::r1}, 1.2f);
    s.press({Key::r1}, 1.4f);
    s.press({Key::circle}, 0.9f);
    s.press({Key::left}, 0.6f);
    s.press({Key::cross});
    s.wait(10.5f);
}

} // namespace

namespace
{

// Text that did not fit its place at full size, and how it was fitted (the smallest scale seen).
std::map<std::string, std::pair<float, bool>> fits;
std::map<std::string, std::string> cut_after; // the picture made before a text was cut

void note_fit(std::string_view text, float scale, bool cut)
{
    if (cut)
        cut_after.try_emplace(std::string{text}, last_shot);
    auto [entry, added] = fits.try_emplace(std::string{text}, scale, cut);
    if (!added)
    {
        entry->second.first = std::min(entry->second.first, scale);
        entry->second.second = entry->second.second || cut;
    }
}

// The catalog reader, the pattern filler and the choice of catalog, checked before anything is drawn.
bool strings_check()
{
    pe::Catalog catalog;
    const std::size_t count = catalog.load("\xef\xbb\xbf# comment\n"
                                           "msgid \"\"\nmsgstr \"Language: xx\\n\"\n\n"
                                           "#. note\n#: file.cpp\n"
                                           "msgid \"Back\"\r\nmsgstr \"Voltar\"\r\n\n"
                                           "msgid \"Say \\\"{0}\\\" twice\"\n"
                                           "msgstr \"\"\n\"Diga \\\"{0}\\\" \"\n\"duas vezes\"\n\n"
                                           "msgid \"Untranslated\"\nmsgstr \"\"\n\n"
                                           "msgid \"{app} closes now.\"\nmsgstr \"{app} fecha o {app}.\"\n");
    const auto same = [](const std::vector<std::string> &left, std::initializer_list<const char *> right)
    { return std::equal(left.begin(), left.end(), right.begin(), right.end(),
                        [](const std::string &a, const char *b) { return a == b; }); };
    const bool ok =
        count == 3 && catalog.find(EDEN_APP_NAME " closes now.") == EDEN_APP_NAME " fecha o " EDEN_APP_NAME "." &&
        catalog.find("Back") == "Voltar" &&
        catalog.find("Say \"{0}\" twice") == "Diga \"{0}\" duas vezes" &&
        catalog.find("Untranslated") == "Untranslated" && catalog.find("Missing") == "Missing" &&
        pe::fill("{0} OF {1}", {"3", "12"}) == "3 OF 12" && pe::fill("{1}{0}{2}", {"a", "b"}) == "ba" &&
        pe::fill("{x} {0", {"a"}) == "{x} {0" &&
        same(pe::catalog_candidates("fr-CA"), {"fr-CA", "fr-FR"}) &&
        same(pe::catalog_candidates("pt-PT"), {"pt-PT", "pt-BR"}) &&
        same(pe::catalog_candidates("es-419"), {"es-419", "es-ES"}) &&
        same(pe::catalog_candidates("de-DE"), {"de-DE"}) && pe::catalog_candidates("en-GB").empty() &&
        pe::catalog_candidates("en-US").empty() && pe::catalog_candidates("").empty();
    if (!ok)
        std::fprintf(stderr, "error: the launcher's text functions fail their check\n");
    return ok;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: %s <ui assets dir> <output dir> [--tour] [width height]\n",
                     argv[0]);
        return 2;
    }
    const std::string assets = argv[1];
    const std::string output = argv[2];
    int argument = 3;
    const bool make_tour = argc > argument && std::strcmp(argv[argument], "--tour") == 0;
    if (make_tour)
        ++argument;
    const int width = argc > argument + 1 ? std::atoi(argv[argument]) : 1920;
    const int height = argc > argument + 1 ? std::atoi(argv[argument + 1]) : 1080;

    if (!open_context())
    {
        std::fprintf(stderr, "no surfaceless EGL OpenGL 4.5 context\n");
        return 1;
    }
    std::fprintf(stderr, "GL %s / %s\n", reinterpret_cast<const char *>(glGetString(GL_VERSION)),
                 reinterpret_cast<const char *>(glGetString(GL_RENDERER)));
    pe::gfx::set_glsl_prefix("#version 450 core\n");
    pe::ui::offer_looks_of("street"); // (a profile without a character has Classic alone; the pictures want them all)

    if (!strings_check())
        return 1;
    // PE_LANG=<tag>: the launcher in that language, as on a console set to it.
    if (const char *language = std::getenv("PE_LANG"); language != nullptr && language[0] != 0)
    {
        std::string used;
        for (const std::string &candidate : pe::catalog_candidates(language))
        {
            std::string catalog;
            if (pe::read_file(assets + "/lang/" + candidate + ".po", &catalog) &&
                pe::catalog().load(catalog) > 0)
            {
                used = candidate;
                break;
            }
        }
        std::fprintf(stderr, "language %s: catalog %s, %zu texts\n", language,
                     used.empty() ? "none (English)" : used.c_str(), pe::catalog().size());
        pe::ui::set_fit_report(note_fit);
    }

    pe::gfx::Font font;
    std::string font_data;
    if (!pe::read_file(assets + "/fonts/montserrat-medium.pefont", &font_data) ||
        !font.load(font_data))
    {
        std::fprintf(stderr, "cannot load the font: %s\n", font.error().c_str());
        return 1;
    }
    // The console's fonts for the scripts the baked one lacks (PE_SYSTEM_FONTS: copies of them).
    {
        const char *language = std::getenv("PE_LANG");
        const std::string tag = language != nullptr && language[0] != 0 ? language : "en-US";
        for (const std::string &folder : pe::gfx::system_font_folders())
        {
            std::vector<std::string> files = pe::gfx::system_font_files(folder, tag);
            if (files.empty())
                continue;
            std::fprintf(stderr, "system fonts: %zu files in %s\n", files.size(), folder.c_str());
            font.use_system_fonts(std::move(files), tag);
            break;
        }
        if (!pe::catalog().every([&font](std::string_view text) { return font.can_draw(text); }))
        {
            std::fprintf(stderr, "error: the catalog has characters no font here has; on the console the "
                                 "launcher would stay English (PE_SYSTEM_FONTS names a folder with the "
                                 "console's fonts)\n");
            return 1;
        }
    }
    pe::gfx::GlBatch batch;
    if (!batch.init())
        return 1;

    GLuint framebuffer = 0;
    GLuint color = 0;
    glGenFramebuffers(1, &framebuffer);
    glGenRenderbuffers(1, &color);
    glBindRenderbuffer(GL_RENDERBUFFER, color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return 1;

    // PE_FIGURE_TRIAL=<note file>: only the self-test of what a 3D figure needs (figure_trial.hpp).
    if (const char *note = std::getenv("PE_FIGURE_TRIAL"); note != nullptr && note[0] != 0)
    {
        const char *again = std::getenv("PE_FIGURE_TRIAL_AGAIN");
        pe::gfx::FigureTrial trial{note, again != nullptr && again[0] == '1'};
        int frames = 1;
        while (!trial.step() && frames < 1000)
            ++frames;
        GLint bound = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
        const bool kept = bound == static_cast<GLint>(framebuffer) && !glIsEnabled(GL_DEPTH_TEST) &&
                          glGetError() == GL_NO_ERROR;
        std::fprintf(stderr, "figure trial: %d frames, %d ok, %d failed, state %s\n", frames, trial.passed(),
                     trial.failed(), kept ? "put back" : "CHANGED");
        return trial.failed() == 0 && kept ? 0 : 1;
    }

    pe::host::FakeServices services(output);
    // PE_LOOK=large,contrast,calm: the accessibility settings, in any combination.
    if (const char *wanted = std::getenv("PE_LOOK"); wanted != nullptr)
    {
        const std::string_view names{wanted};
        pe::ui::Preferences preferences = services.preferences();
        preferences.large_text = names.find("large") != std::string_view::npos;
        preferences.high_contrast = names.find("contrast") != std::string_view::npos;
        preferences.reduce_motion = names.find("calm") != std::string_view::npos;
        services.set_preferences(preferences);
    }
    pe::ui::Textures textures(batch, services);
    if (!textures.load_art(assets))
        std::fprintf(stderr, "warning: launcher art is incomplete\n");
    textures.set_output_scale(static_cast<float>(width) / 1920.0f);

    // PE_SPECIMEN=<file>: instead of the screens, one picture of the file's lines of text (a line
    // starting with "W " is wrapped to a column), to look at a script or a translation closely.
    if (const char *specimen = std::getenv("PE_SPECIMEN"); specimen != nullptr && specimen[0] != 0)
    {
        std::string lines;
        if (!pe::read_file(specimen, &lines))
        {
            std::fprintf(stderr, "cannot read %s\n", specimen);
            return 1;
        }
        const std::uint32_t texture = batch.create_font_texture(font);
        pe::gfx::DrawList list;
        list.rounded_rect({0.0f, 0.0f, 1920.0f, 1080.0f}, 0.0f, pe::ui::th().panel);
        float x = 40.0f;
        float y = 60.0f;
        const float size = 30.0f;
        const float pitch = 44.0f;
        const float column = 900.0f;
        const auto advance = [&]
        {
            y += pitch;
            if (y > 1060.0f)
            {
                y = 60.0f;
                x += column + 40.0f;
            }
        };
        for (std::size_t start = 0; start < lines.size();)
        {
            std::size_t end = lines.find('\n', start);
            if (end == std::string::npos)
                end = lines.size();
            std::string_view line{lines.data() + start, end - start};
            start = end + 1;
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            if (line.substr(0, 2) == "W ")
            {
                for (const std::string &part : font.wrap(line.substr(2), size, column))
                {
                    list.rounded_rect({x, y - size, column, pitch - 6.0f}, 4.0f, pe::ui::th().row);
                    list.text(font, texture, part, x, y, size, pe::ui::th().text);
                    advance();
                }
                continue;
            }
            if (line.substr(0, 2) == "F ")
            {
                // Cut to a narrow place, as a long title is.
                list.rounded_rect({x, y - size, 420.0f, pitch - 6.0f}, 4.0f, pe::ui::th().row);
                list.text(font, texture, font.fit(line.substr(2), size, 420.0f), x, y, size, pe::ui::th().text);
                advance();
                continue;
            }
            list.text(font, texture, line, x, y, size, pe::ui::th().text);
            list.text(font, texture, line, x + column, y, 20.0f, pe::ui::th().accent, pe::gfx::Align::right);
            advance();
        }
        batch.sync_font_texture(texture, font);
        std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        batch.draw(list, pe::gfx::fit_viewport(width, height), width, height);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        stbi_flip_vertically_on_write(1);
        const std::string path = output + "/specimen.png";
        const bool written = stbi_write_png(path.c_str(), width, height, 4, pixels.data(), width * 4) != 0;
        std::fprintf(stderr, "specimen: %zu instances, GL error 0x%x, system fonts read: %s\n", list.instances().size(),
                     glGetError(), font.system_fonts_read().c_str());
        return written ? 0 : 1;
    }

    Stage stage{services, textures, {&font, batch.create_font_texture(font)}, batch, width, height,
                output, assets, nullptr, {}, {}, make_tour, true, {}};
    stage.pixels.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    const char *dry = std::getenv("PE_DRY");
    stage.dry = dry != nullptr && dry[0] == '1';
    stbi_flip_vertically_on_write(1);
    const char *which_tour = std::getenv("PE_TOUR");
    if (make_tour && which_tour && std::any_of(pe::ui::look_styles().begin(), pe::ui::look_styles().end(), [&](const pe::ui::LookStyle &l) { return std::strcmp(l.id, which_tour) == 0; }))
        character_look_tour(stage, which_tour);
    else if (make_tour && which_tour && std::strcmp(which_tour, "update") == 0)
        update_tour(stage);
    else if (make_tour && which_tour && std::strcmp(which_tour, "looks") == 0)
        looks_tour(stage);
    else if (make_tour && which_tour && std::strcmp(which_tour, "alive") == 0)
        alive_tour(stage);
    else if (make_tour)
        tour(stage);
    else if (const char *shots = std::getenv("PE_SHOTS"); shots != nullptr && std::strcmp(shots, "focus") == 0)
        focus_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "space") == 0)
        space_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "focus_styles") == 0)
        focus_style_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "lift_nofill") == 0)
        lift_nofill_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "glow") == 0)
        glow_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "glint") == 0)
        glint_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "glint_settings") == 0)
        glint_settings_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "profiles") == 0)
        profile_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "users") == 0)
        user_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "art") == 0)
        art_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "glint_tile") == 0)
    {
        pe::host::PreviewTarget target{batch, stage.fonts, textures, services, width, height, output};
        stage.ok = pe::host::glint_tile_pictures(target);
    }
    else if (shots != nullptr && std::strcmp(shots, "updates") == 0)
        update_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "about") == 0)
        about_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "looks") == 0)
        looks_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "folders") == 0)
        folder_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "setup_next") == 0)
        setup_next_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "uimotion") == 0)
        ui_motion_pictures(stage);
    else if (shots != nullptr && (std::strcmp(shots, "parts") == 0 || std::strcmp(shots, "overlay") == 0))
        parts_pictures(stage, std::strcmp(shots, "overlay") == 0);
    else if (shots != nullptr && std::strcmp(shots, "more") == 0)
        more_line_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "mods") == 0)
        mods_browser_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "nexus") == 0)
        mods_browser_pictures(stage, true);
    else if (shots != nullptr && std::strcmp(shots, "achievements") == 0)
        achievements_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "packs") == 0)
        packs_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "reports") == 0)
        reports_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "achievement-saves") == 0)
        achievement_saves_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "trophies") == 0)
        trophies_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "versions") == 0)
        versions_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "p2") == 0)
        settings_p2_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "ui4") == 0)
        ui4_scroll_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "setup") == 0)
        setup_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "p2home") == 0)
        home_p2_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "arrive") == 0)
        home_arrival_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "figure_row") == 0)
        figure_row_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "figure_who") == 0)
        figure_who_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "figure") == 0)
        figure_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "homev3") == 0)
        home_v3_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "p3home") == 0)
        p3_home_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "p3") == 0)
        p3_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "presets") == 0)
        presets_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "bg") == 0)
        background_pictures(stage);
    else if (shots != nullptr && std::strcmp(shots, "music") == 0)
    {
        music_pictures(stage);
        list_dialog_pictures(stage);
    }
    else if (shots != nullptr && (std::strcmp(shots, "components") == 0 || std::strcmp(shots, "home_concepts") == 0 ||
                                  std::strcmp(shots, "motion") == 0))
    {
        pe::host::PreviewTarget target{batch, stage.fonts, textures, services, width, height, output};
        if (std::strcmp(shots, "components") == 0)
            stage.ok = pe::host::components_pictures(target);
        else if (std::strcmp(shots, "home_concepts") == 0)
            stage.ok = pe::host::home_concept_pictures(target);
        else
        {
            stage.ok = pe::host::motion_pictures(target);
            motion_strip_pictures(stage);
        }
    }
    else
        pictures(stage);
    std::fprintf(stderr, "cues heard: %zu\n", stage.heard.size());
    if (layout_tally.screens > 0)
        std::fprintf(stderr, "layout check: %d issues on %d of %d screens (layout-report.txt)\n",
                     layout_tally.issues, layout_tally.screens_with_issues, layout_tally.screens);
    if (layout_tally.report != nullptr)
        std::fclose(layout_tally.report);
    std::fprintf(stderr, "system fonts read: %s\n", font.system_fonts_read().c_str());
    for (const auto &[text, fit] : fits)
        std::fprintf(stderr, "%s %.2f: %s%s\n", fit.second ? "cut" : "shrunk", fit.first, text.c_str(),
                     fit.second ? (" (after " + cut_after[text] + ")").c_str() : "");
    return stage.ok ? 0 : 1;
}
