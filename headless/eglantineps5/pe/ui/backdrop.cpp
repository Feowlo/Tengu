// EglantinePS5 - Launcher building blocks: what lies behind the pages, and behind a dialog.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/widgets.hpp"

#include "pe/ui/shaped.hpp"

#include <algorithm>

namespace pe::ui
{

namespace
{
const Color kWhite{1.0f, 1.0f, 1.0f, 1.0f};
} // namespace

void Backdrop::update(float dt)
{
    // With reduced motion the art stands still.
    time_ += dt * motion();
}

void Backdrop::draw(gfx::DrawList &list, const Textures &textures, float dim, float scene) const
{
    const Rect screen{0.0f, 0.0f, 1920.0f, 1080.0f};
    const Rect whole{0.0f, 0.0f, 1.0f, 1.0f};
    if (look_style() != nullptr)
    {
        shaped::ground(list);
        if (dim > 0.5f) // (a page whose words lie straight on it: the users')
            list.rounded_rect(screen, 0.0f, look_style()->panel_fill.with_alpha(0.92f));
        return;
    }
    if (!painted() || textures.scene() + textures.scene_small() == 0)
        scene = 0.0f;
    list.rounded_rect(screen, 0.0f, th().base);
    const float fade = textures.backdrop_fade();
    if (scene < 1.0f)
    {
        if (textures.backdrop_before() != 0 && fade < 1.0f)
            list.image(textures.backdrop_before(), screen, whole, kWhite);
        if (textures.backdrop() != 0)
            list.image(textures.backdrop(), screen, whole, Color{1.0f, 1.0f, 1.0f, fade});
        // The page bar and the hint bar stand on the picture with quiet, grey words: darker there. (In
        // the looks they have paint under them, and the picture may stay as it is.)
        list.gradient_rect({0.0f, 0.0f, 1920.0f, 220.0f}, 0.0f, th().scrim.with_alpha(crafted() ? 0.10f : 0.62f),
                           th().scrim.with_alpha(0.0f));
        list.gradient_rect({0.0f, 860.0f, 1920.0f, 220.0f}, 0.0f, th().scrim.with_alpha(0.0f),
                           th().scrim.with_alpha(crafted() ? 0.22f : 0.70f));
    }
    if (scene > 0.0f)
    {
        // The painting itself, a breath darker than the paint's light; under ink a little more.
        const float light = surfaces() == Surfaces::ink ? 0.86f : 0.96f;
        const auto layer = [&](std::uint32_t texture, float alpha) {
            if (texture != 0 && alpha > 0.004f)
                list.image(texture, screen, whole, Color{light, light, light, alpha});
        };
        const float sharp = textures.scene_sharp();
        if (textures.scene_before() != 0 && fade < 1.0f)
            layer(textures.scene_before(), scene);
        const float in = textures.scene_before() != 0 ? fade : 1.0f;
        if (textures.scene() == 0 || sharp < 1.0f)
            layer(textures.scene_small(), scene * in);
        layer(textures.scene(), scene * in * sharp);
        dim *= 1.0f - scene;
    }

    // High contrast: the picture steps back behind everything.
    if (look().high_contrast)
        dim = std::max(dim, 0.62f);
    if (dim > 0.0f)
        list.rounded_rect(screen, 0.0f, th().scrim.with_alpha(dim));
}

void dialog_backdrop(Canvas &c, float in, bool closing)
{
    c.group = {};
    c.art_shown = 0.0f;
    // (A dialog comes and goes with its paint whole, as a page does.)
    (void)closing;
    c.still = false;
    c.sweep = 1.0f;
    c.drying = 0.0f;
    c.laid = 0;
    c.list.push_opacity(in);
    // (On paint every word has paint under it: the painting lies there as it is, as behind the pages.)
    c.backdrop.draw(c.list, c.textures, crafted() ? 0.45f : kDialogDim, painted() ? 1.0f : 0.0f);
    c.list.pop_opacity();
}

} // namespace pe::ui
