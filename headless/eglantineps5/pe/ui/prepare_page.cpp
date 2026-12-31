// SPDX-License-Identifier: GPL-3.0-or-later
#include "pe/ui/prepare_page.hpp"

#include "pe/core/strings.hpp"
#include "pe/ui/card_paint.hpp"
#include "pe/ui/theme.hpp"

#include <algorithm>
#include <string>

namespace pe::ui
{
CardImage draw_prepare_picture(const gfx::Font &font, int thousandths, int seconds)
{
    constexpr float kMiddle = 960.0f, kRoom = 1500.0f, kBar = 900.0f;
    CardPaint p(1920, 1080, 1.0f);
    const auto say = [&](const char *english) {
        const std::string_view translated = tr(english);
        return std::string{font.can_draw(translated) ? translated : std::string_view{english}};
    };
    const auto centred = [&](const std::string &text, float baseline, float size, gfx::Color color) {
        size = text_size(size);
        if (const float wide = font.measure(text, size); wide > kRoom)
            size = std::max(size * 0.7f, size * kRoom / wide);
        const std::string shown = font.fit(text, size, kRoom);
        p.text(font, shown, kMiddle - font.measure(shown, size) * 0.5f, baseline, size, color);
    };
    p.rounded_rect({0.0f, 0.0f, 1920.0f, 1080.0f}, 0.0f, th().panel.with_alpha(1.0f));
    centred(say(TR("Getting this game ready so it runs smoothly")), 430.0f, th().size_display, th().title);
    centred(say(TR("Only the first time takes long. After that, the game starts at once.")), 500.0f, th().size_small, th().copy);
    const float part = static_cast<float>(std::clamp(thousandths, 0, 1000)) / 1000.0f;
    const gfx::Rect bar{kMiddle - kBar * 0.5f, 580.0f, kBar, 12.0f};
    p.rounded_rect(bar, 6.0f, th().title.with_alpha(0.16f));
    if (part > 0.0f)
        p.rounded_rect({bar.x, bar.y, std::max(12.0f, kBar * part), bar.h}, 6.0f, th().accent);
    const std::string left = seconds >= 60 ? fill(say(TR("About {0} min left")), {std::to_string((seconds + 59) / 60)})
                                           : fill(say(TR("About {0} s left")), {std::to_string(std::max(seconds, 1))});
    centred(std::to_string(thousandths / 10) + " %   \u00b7   " + left, 650.0f, th().size_small, th().copy);
    // The circle, and what it does.
    const std::string skip = say(TR("Skip"));
    const float size = text_size(th().size_small), wide = 38.0f + font.measure(skip, size), x = kMiddle - wide * 0.5f;
    p.ring(x + 14.0f, 1000.0f, 14.0f, 1.6f, th().title.with_alpha(0.40f));
    p.ring(x + 14.0f, 1000.0f, 7.0f, 2.4f, th().title);
    p.text(font, skip, x + 38.0f, 1000.0f + size * 0.35f, size, th().copy);
    return p.image();
}
} // namespace pe::ui
