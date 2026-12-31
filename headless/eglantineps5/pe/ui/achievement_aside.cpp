// EglantinePS5 - Achievements only noticed while the game runs: what the page says of them, and setting one aside.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/achievement_view.hpp"
#include "pe/ui/launcher.hpp"

#include <algorithm>
#include <vector>

namespace pe::ui
{

using audio::Cue;

// Cross on this one asks whether it can still be earned (or comes back).
bool Launcher::can_set_aside(int item) const
{
    if (item < 0 || still_hidden(item))
        return false;
    const Achievement &a = ach_list_.items[static_cast<std::size_t>(item)];
    return !a.earned && !a.id.empty() && (a.aside || (a.while_playing && a.unavailable.empty()));
}

std::string Launcher::playing_note(int item) const
{
    if (!can_set_aside(item))
        return {};
    return tr(ach_list_.items[static_cast<std::size_t>(item)].aside ?
                  TR("You moved this one here. If it is earned after all, it counts again.") :
                  TR("Only noticed while you play here. If you started this game elsewhere and brought the save along, it may never unlock."));
}

// Cross in the question. The row stays where the eye is: the next one takes its place.
void Launcher::answer_aside()
{
    Achievement &a = ach_list_.items[static_cast<std::size_t>(ach_asking_)];
    const int row = ach_view_.selected;
    const auto of = static_cast<std::size_t>(a.save);
    const std::string save = of < ach_list_.saves.size() ? ach_list_.saves[of].save : std::string{};
    if (ach_reveal_.selected() != 1 || !services_.set_achievement_aside(ach_title_, save, a.id, !a.aside))
        return cue(ach_reveal_.selected() == 1 ? Cue::error : Cue::back);
    a.aside = !a.aside;
    // (Of several saves the page may have one alone: all of them are read again then.)
    if (ach_save_ && ach_list_.saves.size() > 1)
        ach_summaries_[ach_title_].old = true;
    else
        ach_summaries_[ach_title_] = summary_of(ach_list_);
    count_achievement_page();
    const int count = static_cast<int>(ach_entries_.size());
    int next = std::clamp(row, 0, std::max(0, count - 1));
    if (count > 0 && ach_entries_[static_cast<std::size_t>(next)].item < 0)
        next = achievement_view::step_item(ach_entries_, next, next + 1 < count ? 1 : -1, false);
    ach_view_.reset(count, next);
    cue(Cue::select);
}

void Launcher::draw_aside_question(Canvas &c)
{
    const bool back = ach_asking_ >= 0 && ach_list_.items[static_cast<std::size_t>(ach_asking_)].aside;
    std::vector<DialogRow> rows(2);
    rows[0].title = back ? tr("Leave it here") : tr("Keep it in the list");
    rows[1].title = back ? tr("Move it back to the list") : tr("I can't earn it any more");
    static constexpr Hint kHints[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    ach_reveal_.draw(c, back ? tr("Can you still earn this one?") : tr("Can't you earn this one any more?"),
                     back ? tr("It counts again when you move it back to the list.") :
                            tr("It won't count any more. You can move it back at any time."),
                     rows, kHints);
}

} // namespace pe::ui
