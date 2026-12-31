// Tengu - Launcher: what the player says of how well a game runs (Game settings > How it runs), and the question whether crash
// reports may be sent. What is said goes to the site that lists it (headless/game_reports.h); while the site takes nothing in,
// none of this shows.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include "pe/core/strings.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#include "../../../game_reports_notice.h"

namespace pe::ui
{

using audio::Cue;
using Sheet = ReportPage::Sheet;
using Row = ReportPage::Row;

namespace
{

// As the site has them, in the order of kStatuses and kProblems.
constexpr const char *kStatusNames[] = {TR("Works well"), TR("Playable, with problems"), TR("Starts, not playable"), TR("Does not start")};
constexpr const char *kStatusMeans[] = {TR("It can be played, and nothing gets in the way."), TR("It can be played, but something is wrong."),
                                        TR("Something comes up, but it cannot be played."), TR("Nothing comes up, or it closes at once.")};
constexpr const char *kProblemNames[] = {TR("Picture"), TR("Sound"),    TR("Too slow"), TR("Short stops"),    TR("Freezes"),
                                         TR("Crashes"), TR("Controls"), TR("Vibration"), TR("Saving"),
                                         TR("Online rooms"), TR("Something else")};
// (In the order of kSettings; what comes after the colon is made by settings_name.)
constexpr const char *kSettingNames[] = {TR("Faster GPU emulation"), TR("Faster CPU emulation"), TR("Faster DMA"), TR("Reactive flushing"), TR("Skip CPU invalidation"),
                                         TR("Asynchronous shaders"), TR("Direct renderer"), TR("Renderer"), TR("Resolution"), TR("Refresh rate")};
constexpr const char *kAnonymousWords =
    TR("A report has no name. What you write in it yourself can still give you away: leave out names, nicknames and places.");
constexpr int kSteps = static_cast<int>(std::size(Eden::GameReports::kAfter));
constexpr int kTargets[] = {0, 60, 90, 120}; // what frame generation aimed for; 0: not said
constexpr int kStatusCount = static_cast<int>(std::size(kStatusNames));
static_assert(std::size(kStatusNames) == std::size(Eden::GameReports::kStatuses) && std::size(kStatusMeans) == std::size(kStatusNames) &&
              std::size(kProblemNames) == std::size(Eden::GameReports::kProblems) && std::size(kSettingNames) == std::size(Eden::GameReports::kSettings) && Eden::GameReports::kAnonymous == kAnonymousWords);

void add(std::string &list, std::string_view one)
{
    list += (list.empty() ? "" : ", ") + std::string{one};
}

std::string problems_of(const ReportPage &p)
{
    std::string list;
    for (std::size_t i = 0; i < p.problems.size(); ++i)
        if (p.problems[i])
            add(list, tr(kProblemNames[i]));
    return list.empty() ? std::string{tr("None")} : list;
}

std::string after_of(const ReportPage &p)
{
    if (p.after < 0)
        return tr("Optional");
    const Eden::GameReports::After &step = Eden::GameReports::kAfter[p.after];
    return step.unit == 0 ? std::string{tr("At once")} : fill(step.unit == 'm' ? tr("After {0} min") : tr("After {0} h"), {step.span});
}

std::string mods_of(const ReportPage &p)
{
    std::string list;
    for (const ReportPage::ModOn &mod : p.mods)
        if (mod.on)
            add(list, mod.name);
    return list.empty() ? std::string{tr("None")} : list;
}

// "Resolution: > 1x"
std::string setting_name(std::size_t i)
{
    const std::string_view key = Eden::GameReports::kSettings[i];
    const std::string value = key.ends_with("_off") ? std::string{tr("Off")} : key == "opengl" ? "OpenGL" : key == "resolution" ? "> 1x" : key == "hz120" ? fill(tr("{0} Hz"), {"120"}) : std::string{};
    return value.empty() ? std::string{tr(kSettingNames[i])} : std::string{tr(kSettingNames[i])} + ": " + value;
}

std::string settings_of(const ReportPage &p)
{
    if (!p.settings_said)
        return tr("Optional");
    std::string list;
    for (std::size_t i = 0; i < p.settings.size(); ++i)
        if (p.settings[i])
            add(list, setting_name(i));
    return list.empty() ? std::string{tr("None")} : list;
}

// Why a report did not go through, in the player's language; empty: it is kept and goes later.
std::string report_trouble(const ReportSent &sent)
{
    if (!sent.gone)
        return {};
    if (sent.why == "note")
        return tr("The words cannot have a link or a special sign in them. Please change them.");
    if (sent.why == "word")
        return tr("There is a word in it that is not allowed there. Please change it.");
    if (sent.why == "blocked" || sent.why == "hidden")
        return tr("Reports about this game are not taken in.");
    return tr("That didn't work. Try again.");
}

} // namespace

// ---------------------------------------------------------------- the way in

bool Launcher::reports_open() const
{
    ReportServices *const reports = services_.reports();
    return reports != nullptr && reports->open();
}

std::string Launcher::report_rows(std::vector<PageRow> &rows, int &key, const Game &game)
{
    PageRow row;
    row.kind = PageRow::Kind::link;
    row.key = ++key;
    row.label = tr("Report how it runs");
    row.open = [this, game] { open_report(game); };
    rows.push_back(std::move(row));
    return tr("Tell others");
}

// Settings > Diagnostics.
void Launcher::crash_report_row(std::vector<PageRow> &rows, int &key)
{
    if (!reports_open())
        return;
    PageRow row;
    row.kind = PageRow::Kind::toggle;
    row.key = ++key;
    row.label = tr("Send crash reports");
    row.help = tr(kCrashReportHelp);
    row.on = services_.reports()->crash_reports();
    row.toggle = [this](bool on) {
        const bool saved = services_.reports()->set_crash_reports(on);
        if (!saved)
            say(tr("Could not save settings. Please try again."), true);
        return saved;
    };
    rows.push_back(std::move(row));
}

void Launcher::open_report(const Game &game)
{
    if (!reports_open())
        return cue(Cue::error);
    ReportPage &p = report_;
    if (p.typed.valid()) // (the keyboard of the page before is still closing)
        return cue(Cue::error);
    const ReportStart last = services_.reports()->last_start(game.title_id);
    p.game = game.name;
    p.title_id = game.title_id;
    p.status = -1;
    p.problems.assign(std::size(kProblemNames), false);
    p.note.clear();
    p.after = -1;
    p.sending = false;
    p.seen = services_.reports()->sent().revision;
    p.versions.clear();
    p.version = 0;
    const auto version = [&p](const std::string &one) {
        if (!one.empty() && std::find(p.versions.begin(), p.versions.end(), one) == p.versions.end())
            p.versions.push_back(one);
    };
    version(last.version);
    version(game.version);
    for (const VersionUpdate &update : services_.game_versions(game.file).updates)
        version(update.label);
    // The mods that were on the last time it ran; never started since this is kept: those that would be on now.
    p.mods.clear();
    const bool all = services_.mods_enabled(game.title_id);
    for (const Mod &mod : services_.mods(game.title_id))
        p.mods.push_back({mod.name, last.known ? std::find(last.mods.begin(), last.mods.end(), mod.name) != last.mods.end() :
                                                 all && mod.enabled && !mod.left_out});
    // Frame generation as it was the last time; not kept then: as it is set now, for this game or for all.
    const int own = services_.game_settings(game.title_id).frame_gen;
    p.frames = last.known && last.frames >= 0 ? last.frames == 1 : own >= 0 ? own == 1 : prefs_.frame_gen;
    p.target = p.frames && last.known ? (last.target == 60 ? 1 : last.target == 90 ? 2 : last.target == 120 ? 3 : 0) : 0;
    p.settings.assign(std::size(kSettingNames), false);
    p.settings_said = last.known && last.settings.has_value();
    if (p.settings_said)
        for (const int one : *last.settings)
            p.settings[static_cast<std::size_t>(one)] = true;
    p.rows.wrap = false;
    show_report(Sheet::form, 0);
    modal_ = modal_shown_ = Modal::report;
    message_.clear();
    cue(Cue::open);
}

void Launcher::show_report(ReportPage::Sheet sheet, int row)
{
    ReportPage &p = report_;
    p.sheet = sheet;
    const std::size_t count = sheet == Sheet::form ? p.form().size() : sheet == Sheet::problems ? p.problems.size() : sheet == Sheet::mods ? p.mods.size() : sheet == Sheet::settings ? p.settings.size() : 1;
    p.rows.visible = static_cast<int>(count); // (the panel scrolls by itself)
    p.rows.reset(static_cast<int>(count), row);
    tall_.restart();
}

void Launcher::close_report()
{
    report_.typed_stop = true;
    modal_ = modal_shown_ = Modal::game;
    page_dirty_ = true;
    message_.clear();
    cue(Cue::back);
}

// ---------------------------------------------------------------- what comes back

void Launcher::update_report()
{
    ReportPage &p = report_;
    if (p.typed.valid() && p.typed.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
    {
        try
        {
            if (const std::optional<std::string> typed = p.typed.get(); typed && modal_ == Modal::report)
                p.note = *typed;
        }
        catch (const std::exception &)
        {
            if (modal_ == Modal::report)
                say(tr("The keyboard could not be opened."), true);
        }
    }
    if (!p.sending || modal_ != Modal::report)
        return;
    const ReportSent sent = services_.reports()->sent();
    if (sent.busy || sent.revision == p.seen)
        return;
    p.seen = sent.revision;
    p.sending = false;
    p.result = sent;
    if (const std::string trouble = report_trouble(sent); !trouble.empty())
    {
        // The form stays as it was filled in, on the words when it is about them.
        const std::vector<Row> form = p.form();
        if (sent.why == "note" || sent.why == "word")
            p.rows.reset(static_cast<int>(form.size()), static_cast<int>(std::find(form.begin(), form.end(), Row::note) - form.begin()));
        say(trouble, true);
        return cue(Cue::error);
    }
    show_report(Sheet::done, 0);
    message_.clear();
    cue(Cue::notify);
}

void Launcher::send_report()
{
    ReportPage &p = report_;
    ReportDraft draft;
    draft.title_id = p.title_id;
    draft.status = p.status;
    draft.note = p.note;
    draft.after = p.asks_when() ? p.after : -1;
    draft.frames = p.frames ? 1 : 0;
    draft.target = p.frames ? kTargets[p.target] : 0;
    if (p.settings_said)
    {
        draft.settings.emplace();
        for (std::size_t i = 0; i < p.settings.size(); ++i)
            if (p.settings[i])
                draft.settings->push_back(static_cast<int>(i));
    }
    if (!p.versions.empty())
        draft.version = p.versions[static_cast<std::size_t>(p.version)];
    for (const ReportPage::ModOn &mod : p.mods)
        if (mod.on)
            draft.mods.push_back(mod.name);
    for (std::size_t i = 0; i < p.problems.size(); ++i)
        if (p.problems[i])
            draft.problems.push_back(static_cast<int>(i));
    p.seen = services_.reports()->sent().revision;
    p.sending = true;
    message_.clear();
    services_.reports()->send(draft);
    // (Its first word is that it is on its way, which is no answer; one that could not be kept is.)
    if (const ReportSent sent = services_.reports()->sent(); sent.busy)
        p.seen = sent.revision;
}

// ---------------------------------------------------------------- its buttons

void Launcher::press_report(Key key)
{
    ReportPage &p = report_;
    if (p.typed.valid())
    {
        if (key == Key::circle)
            p.typed_stop = true;
        return;
    }
    if (key == Key::up || key == Key::down)
    {
        if (p.rows.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    }
    const int at = p.rows.selected;
    if (p.sheet == Sheet::done)
        return key == Key::cross || key == Key::circle ? close_report() : void();
    if (p.sheet != Sheet::form)
    {
        if (key == Key::circle)
        {
            show_report(Sheet::form, p.form_row);
            return cue(Cue::back);
        }
        if (key != Key::cross)
            return;
        if (p.sheet == Sheet::problems)
            p.problems[static_cast<std::size_t>(at)] = !p.problems[static_cast<std::size_t>(at)];
        else if (p.sheet == Sheet::settings)
        {
            p.settings[static_cast<std::size_t>(at)] = !p.settings[static_cast<std::size_t>(at)];
            p.settings_said = true;
        }
        else
            p.mods[static_cast<std::size_t>(at)].on = !p.mods[static_cast<std::size_t>(at)].on;
        return cue(Cue::toggle);
    }
    // (What was sent goes on without the page.)
    if (key == Key::circle)
        return close_report();
    if (p.sending || (key != Key::cross && key != Key::left && key != Key::right))
        return;
    const int step = key == Key::left ? -1 : 1;
    const Row row = p.form()[static_cast<std::size_t>(at)];
    message_.clear();
    if (row == Row::status)
    {
        p.status = p.status < 0 ? (step > 0 ? 0 : kStatusCount - 1) : (p.status + step + kStatusCount) % kStatusCount;
        p.rows.visible = static_cast<int>(p.form().size()); // (a row comes or goes below this one)
        p.rows.reset(p.rows.visible, at);
        return cue(Cue::toggle);
    }
    if (row == Row::after)
    {
        p.after = (p.after + 1 + step + kSteps + 1) % (kSteps + 1) - 1;
        return cue(Cue::toggle);
    }
    if (row == Row::frames)
    {
        p.frames = !p.frames;
        p.rows.visible = static_cast<int>(p.form().size()); // (the row of its target comes or goes)
        p.rows.reset(p.rows.visible, at);
        return cue(Cue::toggle);
    }
    if (row == Row::target)
    {
        const int count = static_cast<int>(std::size(kTargets));
        p.target = (p.target + step + count) % count;
        return cue(Cue::toggle);
    }
    if (row == Row::version)
    {
        const int count = static_cast<int>(p.versions.size());
        if (count < 2)
            return key == Key::cross ? cue(Cue::error) : void();
        p.version = (p.version + step + count) % count;
        return cue(Cue::toggle);
    }
    if (key != Key::cross)
        return;
    if (row == Row::problems || row == Row::mods || row == Row::settings)
    {
        p.form_row = at;
        show_report(row == Row::problems ? Sheet::problems : row == Row::mods ? Sheet::mods : Sheet::settings, 0);
        return cue(Cue::select);
    }
    if (row == Row::note)
    {
        p.typed_stop = false;
        try
        {
            p.typed = std::async(std::launch::async, [this, now = p.note] { return services_.reports()->ask_note(now, report_.typed_stop); });
        }
        catch (const std::exception &)
        {
            say(tr("The keyboard could not be opened."), true);
        }
        return cue(Cue::select);
    }
    if (p.status < 0)
        return cue(Cue::error);
    cue(Cue::select);
    send_report();
}

// ---------------------------------------------------------------- how it looks

void Launcher::draw_report(Canvas &c, float open)
{
    const ReportPage &p = report_;
    const std::string problems = problems_of(p), mods = mods_of(p), after = after_of(p), settings = settings_of(p), target = p.target ? fill(tr("{0} Hz"), {std::to_string(kTargets[p.target])}) : std::string{tr("Optional")}, site = services_.reports()->site();
    std::vector<DialogRow> rows;
    std::vector<std::string> names;
    DialogContent content;
    std::string text;
    content.subtitle = p.game;
    static constexpr Hint kForm[] = {{Pad::updown, TR("Select")}, {Pad::leftright, TR("Change")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kList[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Turn on or off")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kDone[] = {{Pad::cross, TR("OK")}};
    if (p.sheet == Sheet::form)
    {
        content.title = tr("Report how it runs");
        text = fill(tr("Your report goes to {0}, where everyone can read it."), {site});
        content.footnote = tr(kAnonymousWords);
        content.hints = kForm;
        for (const Row one : p.form())
        {
            DialogRow &row = rows.emplace_back();
            switch (one)
            {
            case Row::status:
                row.title = tr("How does it run?");
                row.value = p.status < 0 ? tr("Choose one") : tr(kStatusNames[p.status]);
                if (p.status >= 0)
                    row.detail = tr(kStatusMeans[p.status]);
                break;
            case Row::problems:
                row.title = tr("What is wrong?");
                row.detail = problems;
                break;
            case Row::after:
                row.title = tr("When did it first happen?");
                row.value = after;
                break;
            case Row::version:
                row.title = tr("Version of the game");
                row.value = p.versions.empty() ? std::string_view{tr("Not known")} : std::string_view{p.versions[static_cast<std::size_t>(p.version)]};
                break;
            case Row::mods:
                row.title = tr("Which mods were on?");
                row.detail = mods;
                break;
            case Row::frames:
                row.title = tr("Frame generation");
                row.value = p.frames ? tr("On") : tr("Off");
                break;
            case Row::target:
                row.title = tr("Target rate");
                row.value = target;
                break;
            case Row::settings:
                row.title = tr("Which risky settings were changed?");
                row.detail = settings;
                break;
            case Row::note:
                row.title = tr("A few words");
                row.detail = p.note.empty() ? std::string_view{tr("Optional")} : std::string_view{p.note};
                break;
            case Row::send:
                row.title = p.sending ? tr("Sending…") : tr("Send the report");
                row.enabled = p.status >= 0;
                row.reason = tr("First choose how it runs.");
                break;
            }
        }
    }
    else if (p.sheet == Sheet::done)
    {
        content.title = p.result.taken ? tr("Thank you!") : tr("Kept for later");
        text = p.result.taken         ? fill(tr("Your report shows at {0} in about ten minutes."), {site}) :
               p.result.why == "daily" ? std::string{tr("You sent many reports today. This one is sent by itself tomorrow.")} :
                                         std::string{tr("The site cannot take it now. Your report is sent by itself later.")};
        content.hints = kDone;
        rows.emplace_back().title = tr("Close");
    }
    else
    {
        const bool wrong = p.sheet == Sheet::problems, set = p.sheet == Sheet::settings;
        for (std::size_t i = 0; set && i < p.settings.size(); ++i)
            names.push_back(setting_name(i));
        content.title = wrong ? tr("What is wrong?") : set ? tr("Which risky settings were changed?") : tr("Which mods were on?");
        content.hints = kList;
        const std::size_t count = wrong ? p.problems.size() : set ? p.settings.size() : p.mods.size();
        for (std::size_t i = 0; i < count; ++i)
        {
            DialogRow &row = rows.emplace_back();
            row.title = wrong ? std::string_view{tr(kProblemNames[i])} : set ? std::string_view{names[i]} : std::string_view{p.mods[i].name};
            row.tick = (wrong ? static_cast<bool>(p.problems[i]) : set ? static_cast<bool>(p.settings[i]) : p.mods[i].on) ? 1 : 0;
        }
    }
    content.text = text;
    content.rows = rows;
    content.message = message_;
    content.message_warning = message_warning_;
    tall_.draw(c, content, p.rows.selected, open);
}

// ---------------------------------------------------------------- "Send crash reports?"

// After the first crash, once. (While the site is not open yet nothing is asked: the crash waits, four weeks at most.)
void Launcher::crash_question_offer()
{
    if (held_back_ || modal_ != Modal::none || modal_shown_ != Modal::none || transition_.running || !selected_game_.empty() || intro_ < 1.2f ||
        screen_ != Screen::home || job_.stage != JobStage::none || !reports_open() || !services_.reports()->ask_about_crashes())
        return;
    crash_question_rows_.visible = 2;
    crash_question_rows_.pitch = 112.0f;
    crash_question_rows_.wrap = false;
    crash_question_rows_.reset(2, 0);
    crash_question_at_ = time_;
    open_modal(Modal::crash_question);
    cue(Cue::notify);
}

void Launcher::press_crash_question(Key key)
{
    // (It opens by itself: a press meant for Home must not answer it.)
    if (time_ - crash_question_at_ < 0.7f)
        return;
    if (key == Key::up || key == Key::down)
    {
        if (crash_question_rows_.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    }
    if (key != Key::cross && key != Key::circle)
        return;
    const bool yes = key == Key::cross && crash_question_rows_.selected == 0;
    const bool saved = services_.reports()->set_crash_reports(yes);
    close_modal();
    if (!saved)
        say(tr("Could not save settings. Please try again."), true);
    cues_.clear();
    cue(saved ? (yes ? Cue::select : Cue::back) : Cue::error);
}

void Launcher::draw_crash_question(Canvas &c, float open)
{
    ReportServices *const reports = services_.reports();
    const std::string text = std::string{tr(kAnonymousAndFast)} + " " +
                             fill(tr("It says which game and version, how long you played, your mods and changed settings, and what went wrong. Anyone can read it at {0}."),
                                  {reports != nullptr ? reports->site() : std::string{}});
    DialogRow rows[2];
    rows[0].title = tr("Yes, send them");
    rows[0].detail = tr("By itself, now and after later crashes.");
    rows[1].title = tr("No");
    rows[1].detail = tr("Nothing is sent, and you are not asked again.");
    static constexpr Hint kHints[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("No")}};
    DialogContent content;
    content.title = tr("Send crash reports?");
    content.text = text;
    content.rows = rows;
    content.footnote = tr("You can change it in Settings > Diagnostics.");
    content.hints = kHints;
    tall_.draw(c, content, crash_question_rows_.selected, open);
}

} // namespace pe::ui
