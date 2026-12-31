// EglantinePS5 - The menus' themes: one for each character, every one a line here (look_style.hpp).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/look_style.hpp"

#include "pe/core/strings.hpp"
#include "pe/gfx/paint.hpp"

namespace pe::ui
{

namespace
{

constexpr gfx::Color kWhite{1.0f, 1.0f, 1.0f, 1.0f}, kBlack{0.0f, 0.0f, 0.0f, 1.0f};

gfx::Color rgb(std::uint32_t hex)
{
    return gfx::Color::rgb(hex);
}

// The accent under white words: this colour, darker until they can be read on it.
gfx::Color under_white(gfx::Color colour)
{
    for (int i = 0; i < 20 && gfx::paint::contrast(kWhite, colour) < 4.8f; ++i)
        colour = gfx::mix(colour, kBlack, 0.06f);
    return colour;
}

// A theme is four colours: the ground, the shapes on it, the panels, and what is chosen. The rest follows from them.
LookStyle theme(const char *character, const char *name, const char *summary, std::uint32_t ground, std::uint32_t second, std::uint32_t panel,
                std::uint32_t chosen, bool everyone = true)
{
    LookStyle s{};
    s.id = s.character = character, s.name = name, s.summary = summary, s.everyone = everyone;
    s.cloth = {rgb(ground), rgb(second)};
    s.panel_fill = rgb(panel);
    s.raised = gfx::mix(s.panel_fill, kWhite, 0.10f);
    s.sunk = gfx::mix(s.panel_fill, kWhite, 0.20f);
    s.mark = s.mark_edge = s.here = rgb(chosen);
    s.mark_ink = rgb(0x120d14);
    s.accent = under_white(s.mark);
    s.on_panel = s.on_ground = s.on_side = {rgb(0xfffaf0), gfx::mix(gfx::mix(s.mark, kWhite, 0.72f), s.panel_fill, 0.18f)};
    // (The quiet ones as light as the ground needs, which has a lighter shape on it.)
    s.on_ground.quiet = s.on_side.quiet = gfx::paint::against(gfx::paint::against(s.on_panel.quiet, s.cloth[0], 4.6f), s.cloth[1], 4.6f);
    s.warning = s.ground_warning = rgb(0xffcf7a);
    s.bar = s.bar_on_side = {s.mark, s.sunk};
    s.bar_on_mark = {s.mark_ink, gfx::mix(s.mark, s.mark_ink, 0.3f)};
    return s;
}

} // namespace

std::span<const LookStyle> look_styles()
{
    // (The names are the characters', characters.hpp.)
    static const std::array<LookStyle, 7> all{
        theme("jacket", TR("Jacket"), TR("Orange"), 0x7a3f1b, 0x8d4c23, 0x26170e, 0xffa04d),
        theme("hoodie", TR("Hoodie"), TR("Mint green"), 0x23614f, 0x2d735f, 0x11231d, 0x84d9ba),
        theme("punk", TR("Punk"), TR("Yellow and teal"), 0x0f4a56, 0x175b69, 0x0c1e23, 0xf7cf4d),
        theme("emo", TR("Emo"), TR("Violet"), 0x46307a, 0x553c90, 0x1a122b, 0xc3a1ff),
        theme("coat", TR("White coat"), TR("Ice blue"), 0x3a5f7a, 0x476f8d, 0x12202b, 0xa6e6f7),
        theme("vesper", TR("Blades"), TR("Magenta"), 0x32192c, 0x43223b, 0x180d15, 0xff5cf0),
        theme("street", TR("Streetwear"), TR("Pink"), 0x74384c, 0x86445a, 0x24141b, 0xff7d9c, false),
    };
    return all;
}

} // namespace pe::ui
