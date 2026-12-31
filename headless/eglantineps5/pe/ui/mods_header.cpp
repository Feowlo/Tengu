// SPDX-License-Identifier: GPL-3.0-or-later
// "Mods and cheats": the header of its pages (mods_browser.cpp, library.cpp).
#include "launcher.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "components.hpp"
#include "layout.hpp"
#include "paint_page.hpp"
#include "widgets.hpp"
#include "pe/core/strings.hpp"

namespace pe::ui
{

// The header in the page bar's place, as a game's settings have it: its cover, what this is over
// its name; on a tab, the Installed / Mods / Cheats TabBar at the right.
void Launcher::draw_mods_header(Canvas &c, std::string_view over, std::string_view title, bool tabs)
{
    const Game *game = games_.empty() ? nullptr : &games_[static_cast<std::size_t>(library_.selected)];
    if (look_style() != nullptr)
    {
        const std::string art = game != nullptr ? game->cover : std::string{};
        page::header(c, over, title, &art);
        if (!tabs)
            return;
        const std::vector<int> shown = mods_tabs();
        std::vector<std::string_view> names;
        for (const int tab : shown)
            names.push_back(tab == tab_installed ? tr("Installed") : tab == tab_mods ? tr("Mods") : tr("Cheats"));
        const int here = static_cast<int>(std::find(shown.begin(), shown.end(), mods_tab_) - shown.begin());
        mods_bar_.draw(c, names, page::bar_end() - mods_bar_.layout(c.fonts, names, 0.0f), 72.0f, {.shown = here, .marked = here});
        return;
    }
    if (painted())
    {
        page::top_bar(c);
        page::picture(c, game != nullptr ? game->cover : std::string{}, layout::kMargin + 36.0f, 88.0f, 80.0f, 0.12f, -0.052f, 4.0f, 0.45f);
        c.list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, -22.0f);
    }
    else
        cover(c, game != nullptr ? game->cover : std::string{}, {layout::kMargin, 72.0f, 72.0f, 72.0f}, 12.0f);
    float right = 1920.0f - layout::kMargin - (painted() ? 40.0f : 0.0f);
    if (tabs)
    {
        const std::vector<int> shown = mods_tabs();
        std::vector<std::string_view> names;
        for (const int tab : shown)
            names.push_back(tab == tab_installed ? tr("Installed") : tab == tab_mods ? tr("Mods") : tr("Cheats"));
        const int here = static_cast<int>(std::find(shown.begin(), shown.end(), mods_tab_) - shown.begin());
        right -= mods_bar_.layout(c.fonts, names, 0.0f);
        mods_bar_.draw(c, names, right, 108.0f, {.shown = here, .marked = here});
        right -= tok::kSpace6;
    }
    const float left = layout::kMargin + 96.0f;
    text_shrink(c, over, left, baseline(70.0f, 32.0f, th().size_small), th().size_small, th().caption, right - left);
    text_shrink(c, title, left, baseline(100.0f, 48.0f, th().size_heading), th().size_heading, th().title,
                right - left);
    if (painted())
        c.list.pop_transform();
}

} // namespace pe::ui
