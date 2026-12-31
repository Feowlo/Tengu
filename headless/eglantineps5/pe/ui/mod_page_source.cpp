// SPDX-License-Identifier: GPL-3.0-or-later
// A mod's page, in its pictures' place: another source of the mod with its code for a phone, and
// the phone's page while a file is sent from there.
#include "launcher.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "components.hpp"
#include "qr_code.hpp"
#include "widgets.hpp"
#include "pe/core/strings.hpp"

namespace pe::ui
{
namespace
{
void draw_panel(Canvas &c, const Rect &area)
{
    Plate plate = row_plate();
    plate.radius = tok::kRadiusCard;
    plate.on_panel = false;
    plate_rest(c, plate, area);
}
} // namespace

void Launcher::draw_source(Canvas &c, const Rect &area, const BrowseSource &source)
{
    if (source_qr_url_ != source.url)
    {
        source_qr_url_ = source.url;
        source_qr_ = make_qr_code(source.url);
    }
    draw_panel(c, area);
    const float x = area.x + 40.0f, wide = area.w - 80.0f;
    qr_box(c.list, {x, area.y + 40.0f, 320.0f, 320.0f}, source_qr_);
    const float tx = x + 360.0f, tw = wide - 360.0f;
    text_shrink(c, source.host, tx, baseline(area.y + 40.0f, 40.0f, th().size_text), th().size_text,
                th().title, tw);
    // The whole address, on as many lines as it takes (a very long one is cut).
    constexpr std::size_t kAcross = 46;
    for (std::size_t i = 0; i < 6 && i * kAcross < source.url.size(); ++i)
        text_shrink(c, source.url.substr(i * kAcross, kAcross), tx,
                    baseline(area.y + 96.0f + 34.0f * static_cast<float>(i), 34.0f, th().size_small),
                    th().size_small, th().body, tw);
    const std::vector<std::string> help = c.fonts.font->wrap(
        tr("You can also scan the code with a phone, download the file there, and copy the mod into this "
           "game's mods folder."),
        text_size(th().size_small), wide);
    for (std::size_t i = 0; i < help.size() && i < 3; ++i)
        text(c, help[i], x, baseline(area.y + 396.0f + 34.0f * static_cast<float>(i), 34.0f, th().size_small),
             th().size_small, th().caption);
}

std::string_view Launcher::source_button(const BrowseSource &source) const
{
    return source.kind <= 2 ? tr("Download here") : tr("Open in the PS5's browser");
}

// A file that the player's phone downloads and sends: the code of the page it does that on (phone_file.h).
void Launcher::draw_phone_page(Canvas &c, const Rect &area)
{
    if (source_qr_url_ != install_.phone)
    {
        source_qr_url_ = install_.phone;
        source_qr_ = make_qr_code(install_.phone);
    }
    draw_panel(c, area);
    const float x = area.x + 44.0f, wide = area.w - 88.0f;
    // The white square is as large as the code needs, no larger.
    const float modules = static_cast<float>(source_qr_.size + 4);
    const float side = std::floor(320.0f / modules) * modules + 8.0f;
    const float top = area.y + 40.0f;
    qr_box(c.list, {x, top, side, side}, source_qr_);
    float left = x + side + 40.0f, width = wide - side - 40.0f, y = top;
    const auto words = [&](const std::string &value, float size, const Color &ink, float after)
    {
        const float line = size * 1.42f;
        for (const std::string &each : c.fonts.font->wrap(value, text_size(size), width))
        {
            text(c, each, left, baseline(y, line, size), size, ink);
            y += line;
        }
        y += after;
    };
    words(tr("Download it with your phone"), th().size_heading, th().title, 18.0f);
    const std::string steps[] = {tr("Scan the code."), tr("On your phone, open the mod's page with the button. Sign in if it "
                                                          "asks, and download the file."),
                                 tr("Go back to the first page and send the file to the PS5.")};
    for (int i = 0; i < 3; ++i)
    {
        text(c, std::to_string(i + 1) + ".", left, baseline(y, th().size_text * 1.42f, th().size_text), th().size_text, th().title);
        left += 40.0f;
        width -= 40.0f;
        words(steps[i], th().size_text, th().body, 10.0f);
        left -= 40.0f;
        width += 40.0f;
    }
    left = x;
    width = wide;
    y = std::max(y, top + side) + 18.0f;
    words(tr("Your phone has to be on the same network as the PS5. The file is encrypted on the way."), th().size_small, th().caption, 0.0f);
}

} // namespace pe::ui
