// Tengu - Launcher: the check of games and mods (file_checker.h). Home tells of what it found, once nothing else is
// open: one fault with what can be done about it, or a list of them. Settings > Game files has the switch, the check on
// request, and every fault as long as it is there.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include "pe/core/strings.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace pe::ui
{

using audio::Cue;

// The faults the open question is about.
std::vector<FileFault> Launcher::check_faults() const
{
    std::vector<FileFault> faults;
    for (const std::string &key : check_keys_)
        for (const FileFault &fault : file_check_.faults)
            if (fault.key == key)
                faults.push_back(fault);
    return faults;
}

std::vector<Launcher::CheckRow> Launcher::check_rows() const
{
    const std::vector<FileFault> faults = check_faults();
    std::vector<CheckRow> rows;
    if (check_at_ < 0)
    {
        if (std::any_of(faults.begin(), faults.end(), [](const FileFault &fault) { return fault.fixable; }))
            rows.push_back({CheckDo::fix, tr("Fix what can be fixed"), tr("This cannot be undone.")});
        for (std::size_t i = 0; i < faults.size(); ++i)
            rows.push_back({CheckDo::choose, faults[i].name, faults[i].what, static_cast<int>(i)});
    }
    else if (check_at_ < static_cast<int>(faults.size()))
    {
        const FileFault &fault = faults[static_cast<std::size_t>(check_at_)];
        if (fault.fixable)
            rows.push_back({CheckDo::fix, tr("Fix it"), tr("This cannot be undone.")});
    }
    rows.push_back({CheckDo::later, check_asking_ ? tr("Later") : tr("Back"), {}});
    if (check_asking_)
        rows.push_back({CheckDo::never, tr("Do not tell me again"), {}});
    return rows;
}

void Launcher::open_check(std::vector<std::string> keys, bool asking)
{
    check_from_ = modal_;
    check_keys_ = std::move(keys);
    check_asking_ = asking;
    check_at_ = check_keys_.size() > 1 ? -1 : 0;
    check_view_.visible = 4;
    check_view_.pitch = 112.0f;
    check_view_.wrap = false;
    check_view_.reset(static_cast<int>(check_rows().size()), 0);
    open_modal(Modal::check);
}

void Launcher::poll_check()
{
    const bool there = modal_ == Modal::check;
    if (const unsigned revision = services_.file_check_revision(); revision != check_revision_)
    {
        const unsigned answered = file_check_.answered;
        file_check_ = services_.file_check();
        const bool first = check_revision_ == 0;
        check_revision_ = revision;
        page_dirty_ = true;
        if (!first && file_check_.answered != answered)
        {
            say(file_check_.message, !file_check_.well);
            if (selected_game_.empty())
                cue(file_check_.well ? Cue::saved : Cue::error);
        }
        // What it is about is no longer there (a mod was deleted meanwhile).
        if (there && check_faults().size() != check_keys_.size())
            check_back();
    }
    if (held_back_ || modal_ != Modal::none || modal_shown_ != Modal::none || transition_.running || !selected_game_.empty() || intro_ < 1.2f ||
        screen_ != Screen::home || job_.stage != JobStage::none)
        return;
    std::vector<std::string> keys;
    for (const FileFault &fault : file_check_.faults)
        if (fault.tell)
            keys.push_back(fault.key);
    if (keys.empty())
        return;
    open_check(std::move(keys), true);
    cue(Cue::notify);
}

void Launcher::check_back()
{
    if (check_asking_)
        services_.told_files(check_keys_, false);
    modal_ = check_from_;
    if (modal_ != Modal::none)
        modal_shown_ = modal_;
    page_dirty_ = true;
    message_.clear();
    cue(Cue::back);
}

void Launcher::press_check(Key key)
{
    if (key == Key::up || key == Key::down)
    {
        if (check_view_.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    }
    const auto turn = [this](int to, int row) {
        check_at_ = to;
        check_view_.reset(static_cast<int>(check_rows().size()), row);
    };
    // (One of several: back to the list.)
    if (key == Key::circle && check_at_ >= 0 && check_keys_.size() > 1)
    {
        turn(-1, 0);
        return cue(Cue::back);
    }
    if (key == Key::circle)
        return check_back();
    const std::vector<CheckRow> rows = check_rows();
    if (key != Key::cross || check_view_.selected < 0 || check_view_.selected >= static_cast<int>(rows.size()))
        return;
    const CheckRow &row = rows[static_cast<std::size_t>(check_view_.selected)];
    const std::vector<FileFault> faults = check_faults();
    std::vector<std::string> chosen;
    for (std::size_t i = 0; i < faults.size(); ++i)
        if (check_at_ < 0 || check_at_ == static_cast<int>(i))
            chosen.push_back(faults[i].key);
    switch (row.what)
    {
    case CheckDo::choose:
        turn(row.fault, 0);
        return cue(Cue::select);
    case CheckDo::later:
        return check_back();
    case CheckDo::never:
        services_.told_files(chosen, true);
        break;
    case CheckDo::fix:
        services_.fix_files(chosen);
        break;
    }
    // The others of a list are still to be answered.
    if (check_at_ >= 0 && check_keys_.size() > 1)
    {
        std::erase(check_keys_, chosen.empty() ? std::string{} : chosen.front());
        turn(check_keys_.size() > 1 ? -1 : 0, 0);
        return cue(Cue::select);
    }
    check_back();
    cues_.clear();
    cue(Cue::select);
}

void Launcher::draw_check(Canvas &c, float open)
{
    const std::vector<FileFault> faults = check_faults();
    const std::vector<CheckRow> found = check_rows();
    std::vector<DialogRow> rows(found.size());
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        rows[i].title = found[i].title;
        rows[i].detail = found[i].detail;
    }
    static constexpr Hint kHints[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    DialogContent content;
    std::string title, subtitle, text;
    if (check_at_ < 0)
        title = fill(tr("Problems found: {0}"), {std::to_string(faults.size())});
    else if (check_at_ < static_cast<int>(faults.size()))
    {
        const FileFault &fault = faults[static_cast<std::size_t>(check_at_)];
        title = fault.name;
        subtitle = fault.game;
        text = fault.what + "\n" + fault.effect;
        content.text_warning = true;
    }
    content.title = title;
    content.subtitle = subtitle;
    content.text = text;
    content.text_most = 8;
    content.rows = rows;
    content.hints = kHints;
    content.message = message_;
    content.message_warning = message_warning_;
    tall_.draw(c, content, check_view_.selected, open);
}

// Settings > Game files.
void Launcher::check_settings(std::vector<PageRow> &rows, int &key)
{
    if (!file_check_.offered)
        return;
    PageRow automatic;
    automatic.kind = PageRow::Kind::toggle;
    automatic.key = ++key;
    automatic.label = tr("Check files automatically");
    automatic.help = tr("Looks for damaged games and mods while this menu is open.");
    automatic.on = file_check_.automatic;
    automatic.changed = !automatic.on;
    automatic.toggle = [this](bool on) { return services_.set_check_files(on); };
    automatic.reset = [this] { return services_.set_check_files(true); };
    rows.push_back(std::move(automatic));

    const std::size_t open = file_check_.faults.size();
    PageRow now;
    now.kind = PageRow::Kind::action;
    now.key = ++key;
    now.label = tr("Check now");
    now.value = file_check_.running  ? fill(tr("{0}%"), {std::to_string(file_check_.percent)}) :
                !file_check_.checked ? std::string{} :
                open == 0            ? std::string{tr("No problems found")} :
                                       fill(tr("Problems found: {0}"), {std::to_string(open)});
    now.open = [this] {
        services_.check_files();
        cue(Cue::select);
    };
    rows.push_back(std::move(now));

    for (const FileFault &fault : file_check_.faults)
    {
        PageRow row;
        row.kind = PageRow::Kind::link;
        row.key = ++key;
        row.label = fault.name;
        row.help = fault.what;
        row.warning = true;
        row.open = [this, name = fault.key] { open_check({name}, false); };
        rows.push_back(std::move(row));
    }
}

} // namespace pe::ui
