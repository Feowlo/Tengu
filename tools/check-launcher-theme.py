#!/usr/bin/env python3
# EglantinePS5 - The launcher's screens take every colour from the theme in use.
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
# Adapted from ProsperoEden's tools/check-launcher-theme.py (GPL-3.0-or-later).
"""check-launcher-theme.py

A theme fills colour roles (pe/ui/theme.hpp, docs/THEMES.md); a screen that writes a colour of its
own would keep that colour in every theme. This fails when

  - a file of the launcher's screens (headless/eglantineps5/pe/ui, host) other than theme.cpp
    and look_style.cpp
    writes a colour as a number (Color::rgb(0x...)) on a line not marked "theme: fixed", or names
    one of the constants the themes replaced (theme::k...),
  - the Slate theme is not the first (the default), or theme.hpp's sizes of type and motion are not
    the launcher's,
  - the default theme of the settings file (settings_store.h, services.hpp) is not Slate,
  - the console build does not compile theme.cpp, or the launcher depends on the ps5-homebrew-ui
    kit or ProsperoEden's data folder,
  - theme.cpp, built and run on this machine, leaves a role of a theme unset, or picks themes and
    accent presets other than as theme.hpp says,
  - a word, mark or bar of a character's look cannot be told from what it lies on, in the look as it is or in its
    dark version (Settings > Appearance > Darker colors).
"""

import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LAUNCHER = ROOT / "headless/eglantineps5"
SCREENS = [LAUNCHER / "pe/ui", LAUNCHER / "host"]
THEME_HPP = LAUNCHER / "pe/ui/theme.hpp"
THEME_CPP = LAUNCHER / "pe/ui/theme.cpp"
LOOKS_CPP = LAUNCHER / "pe/ui/look_style.cpp"  # (the colours of the characters' looks: data, as the themes)
THEME_NEEDS = [LAUNCHER / "pe/gfx/paint.cpp", LAUNCHER / "pe/gfx/image.cpp", LOOKS_CPP, LAUNCHER / "pe/ui/look_dark.cpp"]

# The launcher's own sizes of type and motion.
SIZES = {"size_display": 48.0, "size_lead": 40.0, "size_brand": 36.0, "size_heading": 32.0,
              "size_clock": 28.0, "size_text": 24.0, "size_small": 22.0}
# One motion for every highlight (theme.hpp): what glides and what scrolls under it keep step.
MOTION = {"focus_spring": 30.0, "cursor_spring": 20.0, "scroll_spring": 20.0,
               "screen_seconds": 0.20, "launch_seconds": 0.95}


# Where the setup guide offers to take saves and games over from another emulator (services.hpp OtherEmulator): the
# folder is named there, once each, and nowhere else.
OTHER_EMULATORS = {"eden_services.cpp": 1, "fake_services.hpp": 1, "services.hpp": 1}


def theme_fields(header):
    body = header[header.index("struct Theme"):header.index("};", header.index("struct Theme"))]
    colours = re.findall(r"^\s*Color (\w+);", body, re.M)
    numbers = dict((name, float(value)) for name, value in
                   re.findall(r"^\s*float (\w+) = ([0-9.]+)f;", body, re.M))
    return colours, numbers


def static_checks(problems):
    for folder in SCREENS:
        for source in sorted(folder.glob("*.[ch]pp")):
            if source in (THEME_CPP, LOOKS_CPP):
                continue
            for number, line in enumerate(source.read_text(encoding="utf-8").splitlines(), 1):
                where = f"{source.relative_to(ROOT)}:{number}"
                if re.search(r"Color::rgb\(\s*0x", line) and "theme: fixed" not in line:
                    problems.append(f"{where}: a colour written as a number; name its role (th().accent, ...)")
                if re.search(r"\btheme::k[A-Z]", line):
                    problems.append(f"{where}: a constant the themes replaced; use th()")
                if "hui::" in line or "ps5-homebrew-ui" in line:
                    problems.append(f"{where}: the launcher does not use the ps5-homebrew-ui kit")

    header = THEME_HPP.read_text(encoding="utf-8")
    colours, numbers = theme_fields(header)
    for name, value in {**SIZES, **MOTION}.items():
        if abs(numbers.get(name, -1.0) - value) > 1e-6:
            problems.append(f"theme.hpp: {name} is not {value} by default")

    source = THEME_CPP.read_text(encoding="utf-8")
    order = re.search(r"std::array<Theme, \d+> all\{(\w+)\(\)", source)
    if not order or order.group(1) != "slate":
        problems.append("theme.cpp: Slate is not the first theme (the default)")

    store = (ROOT / "headless/settings_store.h").read_text(encoding="utf-8")
    if 'kDefaultLauncherTheme = "slate"' not in store:
        problems.append("settings_store.h: the default launcher theme is not slate")
    if '"/launcher/theme"' not in store or '"/launcher/accent"' not in store:
        problems.append("settings_store.h: /launcher/theme and /launcher/accent are not read")
    services = (LAUNCHER / "pe/ui/services.hpp").read_text(encoding="utf-8")
    if 'std::string theme = "slate";' not in services:
        problems.append("services.hpp: Preferences::theme does not default to slate")
    if "pe/ui/theme.cpp" not in (ROOT / "headless/CMakeLists.txt").read_text(encoding="utf-8"):
        problems.append("headless/CMakeLists.txt does not compile pe/ui/theme.cpp")
    for path in [*LAUNCHER.rglob("*.[ch]pp"), ROOT / "headless/settings_store.h"]:
        named = path.read_text(encoding="utf-8", errors="replace").count("/data/prosperoeden")
        if named > OTHER_EMULATORS.get(path.name, 0):
            problems.append(f"{path.relative_to(ROOT)}: names ProsperoEden's data folder")
    return colours


HARNESS = r'''
#include "pe/gfx/paint.hpp"
#include "pe/ui/look_dark.hpp"
#include "pe/ui/look_style.hpp"
#include "pe/ui/theme.hpp"
#include <cstdio>
#include <set>
#include <string>
using namespace pe::ui;
static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)
static bool same(const Color &a, const Color &b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}
static bool unset(const Color &c)
{
    return c.r == 0.0f && c.g == 0.0f && c.b == 0.0f && c.a == 1.0f;
}
static void every_role(const Theme &t)
{
@ROLES@
}
// A character's look: every word can be read on what it lies on, and what is chosen stands out.
static void every_word(const LookStyle &l, const char *which)
{
    const Color beside = l.cloth[1];
    const auto reads = [&](const char *what, const Color &words, const Color &on, float least) {
        const float is = pe::gfx::paint::contrast(words, on);
        if (is < least)
            std::printf("FAIL %s%s: %s %.2f:1\n", l.id, which, what, static_cast<double>(is)), ++failures;
    };
    for (const Color &on : {l.panel_fill, l.raised})
    {
        reads("words on panels", l.on_panel.words, on, 4.5f);
        reads("quiet words on panels", l.on_panel.quiet, on, 4.5f);
        reads("warning on panels", l.warning, on, 4.5f);
    }
    reads("words on the ground", l.on_ground.words, l.cloth[0], 4.5f);
    reads("quiet words on the ground", l.on_ground.quiet, l.cloth[0], 4.5f);
    reads("warning on the ground", l.ground_warning, l.cloth[0], 4.5f);
    reads("words beside a list", l.on_side.words, beside, 4.5f);
    reads("quiet words beside a list", l.on_side.quiet, beside, 4.5f);
    reads("words on what is chosen", l.mark_ink, l.mark, 4.5f);
    reads("white on the accent", {1.0f, 1.0f, 1.0f, 1.0f}, l.accent, 4.5f);
    reads("what is chosen on panels", l.mark, l.panel_fill, 3.0f);
    reads("a bar on panels", l.bar.full, l.panel_fill, 3.0f);
    reads("a bar on what is chosen", l.bar_on_mark.full, l.mark, 3.0f);
    if (*which == 0)
        return;
    // The dark version: deep cloths that keep their hue, panels apart from them, edges and bars that show on them.
    for (const Color &on : l.cloth)
    {
        CHECK(pe::gfx::paint::light_of(on) < 0.10f && pe::gfx::paint::light_of(on) > 0.012f);
        CHECK(pe::gfx::paint::chroma_of(on) > 0.02f);
        reads("panels on the cloths", l.panel_fill, on, 1.2f);
        reads("what is chosen on the cloths", l.mark, on, 3.0f);
    }
    reads("the edge of a chosen picture", l.mark_edge, l.cloth[0], 3.0f);
    reads("a bar beside a list", l.bar_on_side.full, beside, 3.0f);
}
int main()
{
    CHECK(std::string{th().id} == "slate");
    CHECK(theme_index() == 0 && accent_index() == 0);
    std::set<std::string> ids;
    for (const Theme &t : themes())
    {
        every_role(t);
        CHECK(ids.insert(t.id).second);
        CHECK(*t.name != 0 && *t.summary != 0);
    }
    CHECK(themes().size() >= 1);
    for (const Theme &t : themes())
    {
        CHECK(use_theme(t.id));
        CHECK(accent_index() == 0);
        const auto presets = accent_presets();
        CHECK(presets.size() >= 2);
        // The first preset is the theme's own colours.
        CHECK(same(presets[0].accent, t.accent) && same(presets[0].accent_pale, t.accent_pale));
        std::set<std::string> accents;
        for (const AccentPreset &p : presets)
            CHECK(accents.insert(p.id).second);
        use_accent(presets[1].id);
        CHECK(accent_index() == 1 && same(th().accent, presets[1].accent));
        CHECK(same(th().panel, t.panel)); // an accent changes the accent roles only
        use_accent(presets[0].id);
        CHECK(accent_index() == 0 && same(th().accent, t.accent) && same(th().toggle_end, t.toggle_end));
        use_accent(presets[1].id);
        use_accent("");
        CHECK(accent_index() == 0 && same(th().scroll_thumb, t.scroll_thumb));
        use_accent("no-such-colour");
        CHECK(accent_index() == 0 && same(th().accent, t.accent));
    }
    CHECK(use_theme("slate"));
    use_accent("ice");
    CHECK(!use_theme("no-such-theme"));
    CHECK(std::string{th().id} == "slate" && accent_index() == 1);
    // A theme that is gone is not used (the launcher then shows the first); its accent stays a colour.
    CHECK(!use_theme("eglantine") && !use_theme("canopy"));
    for (const char *kept : {"clay", "plum", "steel", "sage", "gold", "ember", "teal", "sakura", "ocean", "violet"})
    {
        use_accent(kept);
        CHECK(accent_index() > 0);
    }
    use_accent("plum");
    CHECK(std::string{accent_presets()[static_cast<std::size_t>(accent_index())].id} == "lilac");
    use_accent("graphite");
    CHECK(accent_index() == 0);
    std::set<std::string> looks_ids;
    int light = 0;
    for (const LookStyle &l : look_styles())
    {
        CHECK(looks_ids.insert(l.id).second && *l.name != 0 && *l.summary != 0 && *l.character != 0);
        every_word(l, "");
        if (!light_ground(l))
            continue;
        ++light;
        const LookStyle dark = darker_look(l);
        every_word(dark, " darker");
        CHECK(!light_ground(dark));
        // Put in use: off is the look itself, on its dark version; high contrast has none.
        const auto shows = [](const LookStyle &one) { return look_style() != nullptr && same(look_style()->cloth[0], one.cloth[0]) && same(look_style()->cloth[1], one.cloth[1]); };
        use_surfaces(l.id);
        CHECK(shows(l) && look_is_light());
        const Theme before = th();
        use_surfaces(l.id, true);
        ease_marks(0.05f);
        CHECK(!shows(l) && !shows(dark));
        ease_marks(1.0f);
        CHECK(shows(dark) && look_is_light());
        look().high_contrast = true;
        use_surfaces(l.id, true);
        CHECK(look_style() == nullptr);
        look().high_contrast = false;
        use_surfaces(l.id);
        ease_marks(1.0f);
        CHECK(shows(l) && look_style() != nullptr && same(before.panel, th().panel) && same(before.text, th().text));
        use_surfaces("");
    }
    // None of today's is light. The dark version is still worked out for one that is: made here, a pale cloth with dark words.
    LookStyle pale = look_styles().front();
    pale.cloth = {Color::rgb(0xe6ddd4), Color::rgb(0xa3b7c0)};
    pale.on_ground = pale.on_side = {Color::rgb(0x1b1e24), Color::rgb(0x23404a)};
    pale.ground_warning = Color::rgb(0x6b2a10);
    CHECK(light_ground(pale));
    const LookStyle dark = darker_look(pale);
    CHECK(!light_ground(dark));
    every_word(dark, " (pale) darker");
    // One theme for each character; six are offered to everyone, the seventh to a profile that has her.
    std::set<std::string> whose;
    for (const LookStyle &l : look_styles())
        CHECK(whose.insert(l.character).second);
    CHECK(look_styles().size() == 7 && looks().size() == 6);
    offer_looks_of("street");
    CHECK(looks().size() == 7);
    offer_looks_of("emo");
    CHECK(looks().size() == 6);
    // What an earlier version kept becomes its character's; nothing chosen, or one that is gone, is the profile's own.
    const std::pair<const char *, const char *> kept_looks[] = {
        {"street-cut", "street"}, {"street-beat", "street"}, {"jacket-puffer", "jacket"}, {"jacket-air", "jacket"},
        {"hoodie-patches", "hoodie"}, {"hoodie-splash", "hoodie"}, {"punk-teeth", "punk"}, {"punk-polish", "punk"},
        {"emo-studs", "emo"}, {"emo-shadow", "emo"}, {"coat-clouds", "coat"}, {"coat-fan", "coat"},
        {"vesper-plates", "vesper"}, {"vesper-blades", "vesper"}};
    for (const auto &[was, now] : kept_looks)
    {
        CHECK(look_for(was, "punk") == now && look_for(now, "punk") == now);
        use_surfaces(was);
        CHECK(look_style() != nullptr && std::string{look_style()->id} == now && std::string{looks()[static_cast<std::size_t>(look_index())].id} == now);
    }
    for (const char *gone : {"", "classic", "ink", "one-stroke", "bold-strokes"})
        CHECK(look_for(gone, "coat") == "coat" && look_for(gone, "") == look_styles().front().id && look_for(gone, "nobody") == look_styles().front().id);
    if (failures == 0)
        std::printf("theme.cpp: %zu themes, every role set; %zu looks of characters, every word readable; %d with a dark version\n", themes().size(), look_styles().size(), light);
    return failures == 0 ? 0 : 1;
}
'''


def run_harness(colours, problems):
    compiler = next((c for c in ("clang++-18", "clang++", "g++", "c++") if shutil.which(c)), None)
    if compiler is None:
        print("check-launcher-theme: no C++ compiler; theme.cpp not run", file=sys.stderr)
        return
    roles = "\n".join(f"    CHECK(!unset(t.{name}));" for name in colours)
    with tempfile.TemporaryDirectory(prefix="launcher-theme-") as scratch:
        harness = Path(scratch) / "theme_check.cpp"
        harness.write_text(HARNESS.replace("@ROLES@", roles), encoding="utf-8")
        binary = Path(scratch) / "theme_check"
        built = subprocess.run([compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", f"-I{LAUNCHER}",
                                str(harness), str(THEME_CPP), *map(str, THEME_NEEDS), "-o", str(binary)],
                               capture_output=True, text=True)
        if built.returncode != 0:
            problems.append("theme.cpp does not build on this machine:\n" + built.stderr)
            return
        ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        sys.stdout.write(ran.stdout)
        if ran.returncode != 0:
            problems.append("theme.cpp's themes do not behave as theme.hpp says")


def main():
    problems = []
    colours = static_checks(problems)
    run_harness(colours, problems)
    for problem in problems:
        print(f"check-launcher-theme: {problem}", file=sys.stderr)
    if problems:
        return 1
    print("check-launcher-theme: the screens name roles, and Slate is the default theme")
    return 0


if __name__ == "__main__":
    sys.exit(main())
