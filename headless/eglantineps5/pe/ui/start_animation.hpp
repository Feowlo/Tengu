// EglantinePS5 - The start animation: its table, its timing and its pictures on the page.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The table and the atlas are asset files (ui/art/logo, tools/launcher/bake-start-animation.py).
// No GL here: headless/start_animation_check.cpp builds it alone.

#pragma once

#include "pe/gfx/draw_list.hpp"

#include <cstdint>
#include <string_view>
#include <vector>

namespace pe::ui
{

// Where a picture or a group is at a moment: moved, scaled and turned (degrees, clockwise).
struct StartPose
{
    float x = 0.0f, y = 0.0f, sx = 1.0f, sy = 1.0f, turn = 0.0f;
};
struct StartKey
{
    float time = 0.0f;
    StartPose pose;
};
// Between two keys t*t*(3-2t); before the first and after the last its value holds; none: at rest.
StartPose start_pose(const std::vector<StartKey> &keys, float time);

struct StartGroup
{
    float pivot_x = 0.0f, pivot_y = 0.0f, show = 0.0f, hide = 1000.0f;
    float fade_from = 0.0f, fade_until = 0.0f; // it comes in from nothing between these; the same: at once
    std::vector<StartKey> keys;
};
struct StartLayer
{
    int group = 0;
    int atlas_x = 0, atlas_y = 0, atlas_w = 0, atlas_h = 0;
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f; // the canvas box the atlas picture covers
    float pivot_x = 0.0f, pivot_y = 0.0f;
    std::vector<float> times; // pairs from, until; none: always
    std::vector<StartKey> keys, wait;
};
// One picture of a moment, on the 1920x1080 page: `at` turned about its middle by `turn` radians.
struct StartQuad
{
    const StartLayer *layer = nullptr;
    gfx::Rect at;
    float turn = 0.0f;
    float opacity = 1.0f;
};

struct StartAnimation
{
    float page = 0.0f; // page pixels for a canvas unit
    float centre_x = 0.0f, centre_y = 0.0f; // the canvas point in the page's middle
    float background[3] = {0.0f, 0.0f, 0.0f};
    float length = 0.0f, wait_length = 0.0f;
    std::vector<StartGroup> groups;
    std::vector<StartLayer> layers;

    // False, and empty, for anything that is not a whole table within its limits.
    bool parse(std::string_view text);
    // Every layer's piece lies within an atlas of this size.
    bool fits(int width, int height) const;
    // The pictures `time` seconds in, back to front; past `length` the wait keys repeat.
    void quads(float time, std::vector<StartQuad> *out) const;
};

// The animation's run: it plays `length` once (still: the finished logo, held briefly), waits on
// while the first page is not ready, then fades into it. A press skips to the fade.
struct StartRun
{
    static constexpr float kFade = 0.25f;
    static constexpr float kStill = 0.6f;    // the still logo's shortest time
    static constexpr float kLongest = 12.0f; // never longer, whatever the page says
    float length = 0.0f;
    bool still = false;
    float time = 0.0f;
    float fade = 0.0f;
    bool leaving = false;

    void skip()
    {
        leaving = true;
    }
    void step(float dt, bool ready);
    float shown_time() const // the moment to draw
    {
        return still ? length : time;
    }
    float opacity() const
    {
        return fade >= 1.0f ? 0.0f : 1.0f - fade;
    }
    bool done() const
    {
        return fade >= 1.0f;
    }
    // Still in front: what is under it keeps its dialogs, sounds and buttons to itself.
    bool covering() const
    {
        return !leaving;
    }
};

// EDEN_START_ANIMATION: 0 never; 1 also while a test's script files are in the app's folder
// (compat-input.txt, ui-capture.txt); else not while they are.
inline bool start_allowed(const char *value, bool script_files)
{
    if (value != nullptr && value[0] == '0')
        return false;
    return (value != nullptr && value[0] == '1') || !script_files;
}

// For a page that reads held buttons: nothing while the animation is in front, and after it
// nothing until they have all been let go, so that the press that ended it does nothing else.
struct StartGate
{
    bool eating = false;
    std::uint32_t pass(bool covering, std::uint32_t down)
    {
        eating = covering || (eating && down != 0);
        return eating ? 0u : down;
    }
};

// Over the whole page: the plain background and the moment's pictures, at `opacity`.
inline void draw_start(gfx::DrawList &list, const StartAnimation &animation, std::uint32_t atlas, int atlas_width,
                       int atlas_height, float time, float opacity, std::vector<StartQuad> *scratch)
{
    list.push_opacity(opacity);
    list.rounded_rect({0.0f, 0.0f, 1920.0f, 1080.0f}, 0.0f,
                      {animation.background[0], animation.background[1], animation.background[2], 1.0f});
    animation.quads(time, scratch);
    const float u = 1.0f / static_cast<float>(atlas_width), v = 1.0f / static_cast<float>(atlas_height);
    for (const StartQuad &quad : *scratch)
    {
        const StartLayer &l = *quad.layer;
        list.framed_image(atlas,
                          quad.at,
                          {static_cast<float>(l.atlas_x) * u, static_cast<float>(l.atlas_y) * v,
                           static_cast<float>(l.atlas_w) * u, static_cast<float>(l.atlas_h) * v},
                          0.0f, quad.turn, 0.0f, {0.0f, 0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f, quad.opacity});
    }
    list.pop_opacity();
}

} // namespace pe::ui
