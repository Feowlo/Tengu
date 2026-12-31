// Tengu - Launcher: a long job (headless/long_job.h). One dialog from its question to its end; while the job runs it is
// all there is: no page behind it, no game can be started. Any job opens it by being asked for (Services::long_job).
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace pe::ui
{

using audio::Cue;

namespace
{

// "About 7 min", "About 1 h 20 min": what is said is rarely too little.
std::string duration(double seconds)
{
    const int minutes = std::max(1, static_cast<int>(std::ceil(seconds / 60.0)));
    if (minutes < 60)
        return fill(tr("about {0} min"), {std::to_string(minutes)});
    const int whole = (minutes + 4) / 5 * 5;
    return fill(tr("about {0} h {1} min"), {std::to_string(whole / 60), std::to_string(whole % 60)});
}

std::string time_left(double seconds)
{
    return seconds < 60.0 ? std::string{tr("less than a minute left")} : fill(tr("{0} left"), {duration(seconds)});
}

} // namespace

// Whether a long job runs now. (Asked of the job itself, not of what the last frame knew.)
bool Launcher::job_blocks()
{
    if (!services_.long_job_running())
        return false;
    say(tr("Wait until this is finished, or cancel it."), true);
    cue(Cue::error);
    return true;
}

void Launcher::poll_job()
{
    job_ = services_.long_job();
    if (job_.stage == JobStage::none)
    {
        if (modal_ == Modal::job)
        {
            modal_ = job_from_;
            if (modal_ != Modal::none)
                modal_shown_ = modal_;
            page_dirty_ = true;
        }
        job_shown_ = JobStage::none;
        return;
    }
    if (modal_ != Modal::job)
    {
        // It opens over the page it was asked for on. One that was interrupted waits until nothing is open.
        const bool asked = modal_ == Modal::none || modal_ == Modal::game || modal_ == Modal::space || modal_ == Modal::mods;
        const bool may = job_.stage == JobStage::running || (job_.stage == JobStage::interrupted ? modal_ == Modal::none && modal_shown_ == Modal::none && intro_ > 1.2f : asked);
        if (!may || held_back_ || transition_.running || !selected_game_.empty())
            return;
        job_from_ = modal_ == Modal::space ? space_from_ : modal_ == Modal::game || modal_ == Modal::mods ? modal_ : Modal::none;
        modal_ = modal_shown_ = Modal::job;
        message_.clear();
        job_shown_ = JobStage::none;
        cue(job_.stage == JobStage::interrupted ? Cue::notify : Cue::open);
    }
    if (job_.stage != job_shown_ || job_.number != job_number_)
    {
        if (job_.stage == JobStage::ended)
        {
            cue(job_.well ? Cue::saved : Cue::error);
            rescan_ = true; // (sizes in the Library)
        }
        job_shown_ = job_.stage;
        job_number_ = job_.number;
        job_cancel_asked_ = false;
        message_.clear();
        job_rows_changed();
    }
    // (Begun here and nowhere else: never while a game starts.)
    if (job_.stage == JobStage::asking && job_.automatic && job_.possible)
        services_.start_long_job();
}

std::vector<Launcher::JobRow> Launcher::job_rows() const
{
    switch (job_.stage)
    {
    case JobStage::asking:
        if (!job_.possible)
            break;
        return {{JobDo::start, tr("Start"), {}}, {JobDo::close, tr("Not now"), {}}};
    case JobStage::running:
        if (job_cancel_asked_)
            return {{JobDo::keep_going, tr("Continue"), {}}, {JobDo::cancel, tr("Cancel"), tr("What is finished stays. The rest is as it was.")}};
        return {{JobDo::none, {}, {}}, {JobDo::ask_cancel, tr("Cancel"), {}}};
    case JobStage::interrupted:
        return {{JobDo::go_on, tr("Continue"), {}},
                {JobDo::close, tr("Not now"), {}},
                {JobDo::forget, tr("Don't ask again"), {}}};
    default:
        break;
    }
    return {{JobDo::close, tr("Back"), {}}};
}

void Launcher::job_rows_changed()
{
    const int count = static_cast<int>(job_rows().size());
    job_view_.visible = 4;
    job_view_.pitch = 112.0f;
    job_view_.wrap = false;
    // (What does nothing is in focus where something would begin; the bar above Cancel is no choice.)
    job_view_.reset(count, job_.stage == JobStage::asking || (job_.stage == JobStage::running && !job_cancel_asked_) ? count - 1 : 0);
}

void Launcher::press_job(Key key)
{
    if (key == Key::up || key == Key::down)
    {
        if (!(job_.stage == JobStage::running && !job_cancel_asked_) && job_view_.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    }
    if (key != Key::cross && key != Key::circle)
        return;
    const std::vector<JobRow> rows = job_rows();
    JobDo what = JobDo::none;
    if (key == Key::cross && job_view_.selected >= 0 && job_view_.selected < static_cast<int>(rows.size()))
        what = rows[static_cast<std::size_t>(job_view_.selected)].what;
    else if (key == Key::circle)
        what = job_.stage != JobStage::running ? JobDo::close : job_cancel_asked_ ? JobDo::keep_going : JobDo::ask_cancel;
    switch (what)
    {
    case JobDo::none:
        return;
    case JobDo::start:
        services_.start_long_job();
        cue(Cue::select);
        break;
    case JobDo::close:
        services_.close_long_job();
        cue(Cue::back);
        break;
    case JobDo::ask_cancel:
    case JobDo::keep_going:
        if (job_.stopping)
            return;
        job_cancel_asked_ = what == JobDo::ask_cancel;
        job_rows_changed();
        cue(job_cancel_asked_ ? Cue::open : Cue::back);
        return;
    case JobDo::cancel:
        services_.cancel_long_job();
        job_cancel_asked_ = false;
        job_rows_changed();
        cue(Cue::select);
        return;
    case JobDo::go_on:
        services_.continue_long_job();
        cue(Cue::select);
        break;
    case JobDo::forget:
        services_.forget_long_job();
        cue(Cue::back);
        break;
    }
    poll_job(); // (shown at once)
}

// Settings > Game files: a job that did not reach its end.
PageRow Launcher::continue_row(int key)
{
    PageRow row;
    row.kind = PageRow::Kind::link;
    row.key = key;
    row.label = tr("Finish the stopped job");
    row.help = tr("A job on your games or mods was stopped early. Nothing is lost.");
    row.value = job_.name;
    row.open = [this] { services_.continue_long_job(); };
    return row;
}

void Launcher::draw_job(Canvas &c, float open)
{
    static constexpr Hint kChoose[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kCancel[] = {{Pad::cross, TR("Cancel")}};
    static constexpr Hint kBack[] = {{Pad::cross, TR("Back")}};
    const std::vector<JobRow> found = job_rows();
    std::vector<DialogRow> rows(found.size());
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        rows[i].title = found[i].title;
        rows[i].detail = found[i].detail;
    }
    DialogContent content;
    std::string text, warning, foot, percent, title = job_.title;
    content.subtitle = job_.name;
    content.hints = kChoose;
    const auto line = [&text](const std::string &more) { text += (text.empty() ? "" : "\n") + more; };
    switch (job_.stage)
    {
    case JobStage::none:
    case JobStage::planning:
        if (title.empty())
            title = tr("Reading…");
        text = tr("Looking at how much there is to do.");
        content.hints = kBack;
        break;
    case JobStage::asking:
        if (!job_.message.empty())
        {
            text = job_.message;
            content.hints = kBack;
            break;
        }
        if (!job_.possible)
        {
            text = job_.missing == 0 ? std::string{tr("There is nothing left to make smaller.")} :
                                       fill(tr("There is not enough free space. {0} more is needed. Nothing was changed."), {space_text(job_.missing)});
            content.hints = kBack;
            break;
        }
        line(fill(job_.grows ? tr("Takes {0} more.") : tr("About {0} less"), {space_text(job_.saving)}));
        line(fill(tr("Free space needed meanwhile: {0}"), {space_text(job_.needed)}));
        line(fill(tr("Time: {0}"), {duration(job_.left)}));
        if (job_.partly)
            line(tr("There is not room for all of it. Only what fits will be done."));
        if (!job_.note.empty())
            line(job_.note);
        content.text_most = 8;
        warning = std::string{tr("Do this when you have time.")} + " " + tr("Don't use the PS5 for anything else until it is finished.");
        break;
    case JobStage::running:
        content.text_most = 5;
        if (job_cancel_asked_)
        {
            text = tr("Cancel this?");
            break;
        }
        text = std::string{tr("Don't use the PS5 for anything else until it is finished.")} + " " +
               tr("No game can be started meanwhile. If it is interrupted, nothing is lost.");
        percent = fill(tr("{0}%"), {std::to_string(std::min(99, static_cast<int>(job_.part * 100.0)))});
        rows[0].title = job_.item.empty() ? std::string_view{job_.title} : std::string_view{job_.item};
        rows[0].state = percent;
        rows[0].progress = static_cast<float>(job_.part);
        foot = job_.stopping ? std::string{tr("Stopping…")} :
                               fill(tr("{0} MB/s"), {std::to_string(static_cast<int>(job_.speed / 1e6))}) + "  \xC2\xB7  " + time_left(job_.left);
        content.hints = kCancel;
        break;
    case JobStage::ended:
        text = job_.message.empty() ? std::string{tr("Some files could not be changed. They are as they were.")} : job_.message;
        content.text_warning = !job_.well;
        content.hints = kBack;
        break;
    case JobStage::interrupted:
        title = tr("Finish the stopped job");
        text = tr("A job on your games or mods was stopped early. Nothing is lost.");
        break;
    }
    content.title = title;
    content.text = text;
    content.warning = warning;
    content.footnote = foot;
    content.rows = rows;
    content.message = message_;
    content.message_warning = message_warning_;
    tall_.draw(c, content, job_view_.selected, open);
}

} // namespace pe::ui
