// Tengu - Launcher: several pictures fit a game equally well. Home asks which one, as soon as there is something to ask;
// the one in use stands first, and Circle keeps it. Game settings > Art changes it later.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include "pe/core/strings.hpp"

#include <algorithm>
#include <string>

namespace pe::ui
{

using audio::Cue;

namespace
{
constexpr float kRest = 0.8f; // seconds on Home between two looks for something to ask
constexpr std::size_t kMost = 4;
} // namespace

void Launcher::art_question_offer(float dt)
{
    // The picture chosen is kept under the name the old one had: read again once it is there.
    art_arriving_looked_ += dt;
    if (art_arriving_ != 0 && art_arriving_looked_ >= 0.5f)
    {
        art_arriving_looked_ = 0.0f;
        if (const GameArt art = services_.game_art(art_arriving_); !art.busy)
        {
            art_arriving_ = 0;
            for (const ArtSide &side : art.sides)
                if (!side.path.empty())
                    textures_.forget(side.path);
        }
    }
    if (modal_ == Modal::art_question)
    {
        // Its pictures are gone (the game's art was chosen anew meanwhile): there is nothing left to ask.
        art_question_rest_ += dt;
        if (art_question_rest_ >= 0.5f)
        {
            art_question_rest_ = 0.0f;
            if (services_.art_question(art_question_title_).pictures.size() < art_question_.pictures.size())
                close_modal();
        }
        return;
    }
    const bool resting = home_row_new_.opened() && prefs_.art_questions && prefs_.background_art && screen_ == Screen::home && modal_ == Modal::none &&
                         modal_shown_ == Modal::none && !transition_.running && selected_game_.empty();
    if (!resting)
    {
        art_question_rest_ = 0.0f;
        return;
    }
    const float before = art_question_rest_;
    art_question_rest_ += dt;
    if (art_question_rest_ < kRest || static_cast<int>(before / kRest) == static_cast<int>(art_question_rest_ / kRest))
        return; // looked at every kRest seconds: the pictures may come while the game is shown
    const std::vector<HomeEntry> &entries = home_entries();
    // Any game's, wherever the player is on Home.
    const auto asked = std::find_if(entries.begin(), entries.end(), [&](const HomeEntry &one) {
        if (one.title_id == 0 || art_answered_.contains(one.title_id))
            return false;
        art_question_ = services_.art_question(one.title_id);
        return art_question_.pictures.size() >= 2;
    });
    if (asked == entries.end())
        return;
    const HomeEntry &entry = *asked;
    art_question_.pictures.resize(std::min(art_question_.pictures.size(), kMost));
    art_question_title_ = entry.title_id;
    art_question_name_ = entry.title;
    art_question_rows_.visible = static_cast<int>(kMost);
    art_question_rows_.pitch = 112.0f;
    art_question_rows_.wrap = false;
    art_question_rows_.reset(static_cast<int>(art_question_.pictures.size()), 0);
    open_modal(Modal::art_question);
    cue(Cue::notify);
}

void Launcher::press_art_question(Key key)
{
    switch (key)
    {
    case Key::left:
    case Key::right:
        if (art_question_rows_.move(key == Key::right ? 1 : -1))
            cue(Cue::focus);
        return;
    case Key::cross:
    case Key::circle:
    {
        const int picture = key == Key::cross ? art_question_rows_.selected : 0;
        // One question a visit: the game's other kind of picture is asked about the next time.
        if (services_.art_answer(art_question_title_, art_question_.kind, picture))
        {
            art_answered_.insert(art_question_title_);
            art_arriving_ = art_question_title_;
        }
        cue(key == Key::cross ? Cue::select : Cue::back);
        close_modal();
        return;
    }
    default:
        return;
    }
}

void Launcher::draw_art_question(Canvas &c, float open)
{
    // One large picture, turned over in place with Left and Right: that is how two of them are compared best.
    const int count = static_cast<int>(art_question_.pictures.size());
    if (count == 0)
        return;
    const int shown = std::clamp(art_question_rows_.selected, 0, count - 1);
    const std::string name = fill(tr("Picture {0}"), {std::to_string(shown + 1)});
    const std::string place = fill(tr("{0} of {1}"), {std::to_string(shown + 1), std::to_string(count)});
    DialogRow row;
    row.title = name;
    row.value = place;
    if (shown == 0)
        row.detail = tr("In use now");
    static constexpr Hint kHints[] = {{Pad::leftright, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Keep the one in use")}};
    DialogContent content;
    content.title = art_question_.kind == 0 ? tr("Which background do you like best?") : tr("Which picture do you like best?");
    content.subtitle = art_question_name_;
    content.has_picture = true;
    content.picture = art_question_.pictures[static_cast<std::size_t>(shown)];
    content.picture_height = 396.0f;
    content.rows = {&row, 1};
    content.footnote = tr("You can change it later in Game settings > Art.");
    content.hints = kHints;
    tall_.draw(c, content, 0, open);
}

} // namespace pe::ui
