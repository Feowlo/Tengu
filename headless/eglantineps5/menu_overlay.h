// EglantinePS5 - The overlay's line in the menu: as over a game (hud.h), in its corner and size.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// "F30 T47 FAN75 20W": the pictures the menu drew in the last second, and the console's heat (sensors.h). It rests when
// nothing moves (menu_power.h), so F is low then.
#pragma once

#include "../hud.h"
#include "../sensors.h"
#include "pe/gfx/draw_list.hpp"

#include <cmath>
#include <cstdint>
#include <string_view>

namespace Eden {

class MenuOverlay {
public:
    static constexpr std::uint32_t kFields = kHudFieldFps | kHudFieldHeat;

    // After each look at the page: `place` is its name, for the log; `heat`, whether a heat field is shown.
    void Count(bool drawn, double now, const char* place, bool heat) {
        pictures_ += drawn;
        if (since_ < 0) since_ = now;
        if (now - since_ < 1.0) return;
        fps_ = pictures_ / (now - since_);
        pictures_ = 0;
        since_ = now;
        machine_ = {};
        if (heat) Sensors::Now().To(machine_);
        Sensors::Place(place, fps_);
    }

    void Show(double fps, const HudMachine& machine) { fps_ = fps, machine_ = machine; }

    void Draw(pe::gfx::DrawList& list, const pe::gfx::Viewport& viewport, int width, int height, int fields, int size, int corner) const {
        HudClock clock;
        clock.fps = fps_;
        const auto text = FormatHudText(clock, 0.0, "", machine_, -1, static_cast<std::uint32_t>(fields) & kFields);
        const std::string_view line{text.data()};
        if (line.empty()) return;
        const HudSnapshot hud{HudText(line), static_cast<std::uint32_t>(line.size() * 16 + 24), static_cast<std::uint32_t>(corner),
                              static_cast<std::uint32_t>(size), 0};
        const HudPlacement place = PlaceHud(hud, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height));
        if (!place.shown) return;
        // Whole output pixels, as vulkan_hud.frag has them.
        const auto box = [&](float x, float y, float w, float h, const pe::gfx::Color& color) {
            list.rounded_rect({(x - viewport.offset_x) / viewport.scale, (y - viewport.offset_y) / viewport.scale, w / viewport.scale,
                               h / viewport.scale}, 0.0f, color);
        };
        box(static_cast<float>(place.box_x), static_cast<float>(place.box_y), static_cast<float>(place.box_w), static_cast<float>(place.box_h),
            {0.025f, 0.04f, 0.075f, 0.5f});
        const float cell = 4.0f * static_cast<float>(place.cell_rows) / 1080.0f;
        const auto at = [cell](std::size_t cells) { return std::ceil(static_cast<float>(cells) * cell); };
        for (std::size_t i = 0; i < line.size(); ++i)
            for (unsigned y = 0; y < 5; ++y) {
                const auto lit = [&](unsigned x) { return x < 3 && ((HudGlyph(line[i]) >> ((4 - y) * 3 + 2 - x)) & 1u) != 0; };
                for (unsigned x = 0; x < 3; ++x) {
                    if (!lit(x)) continue;
                    const unsigned first = x;
                    while (lit(x + 1)) ++x;
                    const float left = at(4 * i + first), right = at(4 * i + x + 1), top = at(y);
                    box(static_cast<float>(place.text_x) + left, static_cast<float>(place.text_y) + top, right - left, at(y + 1) - top,
                        {0.9f, 0.95f, 1.0f, 1.0f});
                }
            }
    }

private:
    double since_ = -1.0, fps_ = -1.0;
    int pictures_ = 0;
    HudMachine machine_;
};

} // namespace Eden
