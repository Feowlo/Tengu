// Tengu - Launcher: games and mods made to take less room (space_saver.h). The rows are Game settings > Storage and
// Mods, and Settings > Game files; the questions before anything is done, and the list of a game's mods, are here.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

namespace pe::ui
{

using audio::Cue;

namespace
{

constexpr std::uint64_t kWorth = 1ull << 20; // less is not worth a word

} // namespace

// What a mod's compressing did or could do, as its row says it.
std::string Launcher::mod_space_text(const ModSpace &mod) const
{
    if (mod.possible >= kWorth)
        return fill(tr("About {0} less"), {space_text(mod.possible)});
    if (mod.saved >= kWorth)
        return fill(tr("{0} saved"), {space_text(mod.saved)});
    return tr("As small as it gets");
}

std::string Launcher::space_working() const
{
    return fill(tr("Working: {0}"), {fill(tr("{0}%"), {std::to_string(space_job_.percent)})});
}

// Whether something is under way that has the files.
bool Launcher::space_taken() const
{
    return space_job_.busy || (job_.stage != JobStage::none && job_.stage != JobStage::interrupted);
}

// (The job's own question comes next: job.cpp.)
void Launcher::space_begun(bool begun)
{
    if (!begun)
        say(tr("Wait until the other job is finished."), true);
    cue(begun ? Cue::select : Cue::error);
    page_dirty_ = true;
}

// The row that makes a game smaller, in its own settings and in Settings > Game files.
PageRow Launcher::shrink_row(const Game &game, bool in_settings, int key)
{
    const GameSpace space = services_.game_space(game.file);
    PageRow row;
    row.kind = PageRow::Kind::link;
    row.key = key;
    row.label = in_settings ? game.name : std::string{tr("Make this game smaller")};
    row.help = tr("Old files that updates replaced are still inside. They can go.");
    row.value = space.offered ? fill(tr("{0} less"), {space_text(space.saving)}) : std::string{};
    row.enabled = space.offered && !space_taken();
    row.reason = space_taken() ? tr("Wait until the other job is finished.") : tr("There is nothing left to make smaller.");
    row.open = [this, file = game.file, name = game.name] { space_begun(services_.shrink_games({file}, name)); };
    return row;
}

// Game settings > Storage. A game's one file with its updates: its old files can go, then its updates, one by one. Any
// other game: measure_row.
void Launcher::game_space_rows(std::vector<PageRow> &rows, int &key, const Game &game)
{
    const GameSpace space = services_.game_space(game.file);
    if (space.updates.empty())
    {
        rows.push_back(measure_row(game, ++key));
        return rows.push_back(move_row(game, ++key));
    }
    const OldFiles old = services_.old_files(game.file);
    PageRow row;
    row.kind = PageRow::Kind::link;
    row.key = ++key;
    row.enabled = !space_taken() && (old.any() || space.updates.size() > 1);
    row.reason = space_taken() ? tr("Wait until the other job is finished.") : tr("The last update stays.");
    row.label = old.any() ? tr("Delete the old files") : tr("Remove an update");
    row.help = old.any() ? tr("The game is one file now. The files it was made of are still there.") : tr("It is gone for good then. Save data stays.");
    row.value = old.any() ? fill(tr("{0} less"), {space_text(old.bytes)}) : std::string{};
    row.open = [this, any = old.any(), file = game.file, name = game.name] { ask_space(any ? SpaceAsk::old_files : SpaceAsk::updates, name, file); };
    rows.push_back(std::move(row));
    rows.push_back(move_row(game, ++key));
}

// A game, its updates and mods to a USB drive or back.
PageRow Launcher::move_row(const Game &game, int key)
{
    const bool places = !services_.move_places(game.file).empty(), old = services_.old_files(game.file).any();
    PageRow row;
    row.kind = PageRow::Kind::link;
    row.key = key;
    row.label = tr("Move the game");
    row.help = tr("To a USB drive or back, with its updates and mods.");
    row.value = game.format.starts_with("USB ") ? tr("USB drive") : tr("Console");
    row.enabled = places && !old && !space_taken();
    row.reason = space_taken() ? tr("Wait until the other job is finished.") :
                 old           ? tr("Delete the old files of this game first.") :
                                 tr("Plug in a USB drive that is formatted as exFAT.");
    row.open = [this, file = game.file, name = game.name] { ask_space(SpaceAsk::move_to, name, file); };
    return row;
}

std::string Launcher::move_place_name(int place) const
{
    if (place < 0)
        return tr("Console");
    const auto drives = std::count_if(move_places_.begin(), move_places_.end(), [](const MovePlace &one) { return one.id >= 0; });
    return drives > 1 ? fill(tr("USB drive {0}"), {std::to_string(place + 1)}) : std::string{tr("USB drive")};
}

void Launcher::move_next()
{
    while (move_at_ < move_items_.size() && !move_items_[move_at_].taken)
        ++move_at_;
    if (move_at_ < move_items_.size())
    {
        space_ask_ = SpaceAsk::move_same;
        const int rows = static_cast<int>(space_rows().size());
        space_rows_.reset(rows, rows - 1); // (Back: nothing is replaced by a press too many)
        cue(Cue::select);
        return;
    }
    if (move_items_.empty())
        return space_back();
    if (!services_.move_game(space_file_, space_name_, move_place_, move_items_))
    {
        say(tr("Wait until the other job is finished."), true);
        return cue(Cue::error);
    }
    modal_ = space_from_; // (the job's question comes over it)
    if (modal_ != Modal::none)
        modal_shown_ = modal_;
    page_dirty_ = true;
    message_.clear();
    cue(Cue::select);
}

// "3.0.3", as the game's versions call it.
std::string Launcher::update_name(std::uint32_t version) const
{
    const auto found = std::find_if(space_updates_.begin(), space_updates_.end(), [&](const VersionUpdate &update) { return update.version == version; });
    return found == space_updates_.end() ? std::to_string(version) : found->label;
}

// A game with its updates in files of their own is measured as one file with them, then made one; any other is made
// smaller.
PageRow Launcher::measure_row(const Game &game, int key)
{
    if ((game.format != "NSP" && game.format != "XCI") || services_.game_versions(game.file).updates.empty())
        return shrink_row(game, false, key);
    const GameSpace space = services_.game_space(game.file);
    const bool working = space_job_.busy && space_job_.file == game.file;
    PageRow row;
    row.kind = PageRow::Kind::link;
    row.key = key;
    row.label = tr("As one file with its updates");
    const bool worth = space.joined != 0 && space.joined + kWorth <= space.apart;
    row.help = worth ? tr("Makes one file of them. Every update in it can still be chosen.") : tr("Measures how much room that would save. Nothing is changed.");
    row.value = working             ? space_working() :
                space.joined == 0   ? std::string{tr("Measure")} :
                worth               ? fill(tr("About {0} less"), {space_text(space.apart - space.joined)}) :
                                      std::string{tr("As small as it gets")};
    row.enabled = working || (!space_taken() && !space.outside);
    row.reason = space.outside ? tr("This works only with games in the app's own games folder.") : tr("Wait until the other job is finished.");
    row.open = [this, file = game.file, name = game.name, title = game.title_id, working, worth] {
        if (working)
            return ask_space(SpaceAsk::stop, name);
        space_begun(worth ? services_.join_game(file, name, title) : services_.measure_game(file, name, title));
    };
    return row;
}

// Settings > Game files: a job that did not reach its end; all the mods; all the games that can be made smaller, and each.
void Launcher::shrink_rows(std::vector<PageRow> &rows, int &key)
{
    if (job_.can_continue)
        rows.push_back(continue_row(++key));
    if (std::any_of(games_.begin(), games_.end(), [](const Game &game) { return game.mods > 0; }))
    {
        PageRow row;
        row.kind = PageRow::Kind::link;
        row.key = ++key;
        row.label = tr("Compress all mods");
        row.help = tr("They take less room and work as before. Each can still be removed alone.");
        row.enabled = !space_taken();
        row.reason = tr("Wait until the other job is finished.");
        row.open = [this] { space_begun(services_.pack_mods(0, {}, false, tr("All mods"))); };
        rows.push_back(std::move(row));
    }
    std::vector<PageRow> games;
    std::uint64_t saving = 0;
    int inside = 0;
    const int all = ++key;
    for (const Game &game : games_)
        if (const GameSpace space = game.remote ? GameSpace{} : services_.game_space(game.file); space.offered)
        {
            if (!space.drive) // (a drive has room of its own: each alone)
                saving += space.saving, ++inside;
            games.push_back(shrink_row(game, true, ++key));
        }
    if (inside > 1)
    {
        PageRow row;
        row.kind = PageRow::Kind::link;
        row.key = all;
        row.label = tr("Make all of these games smaller");
        row.help = tr("Old files that updates replaced are still inside. They can go.");
        row.value = fill(tr("{0} less"), {space_text(saving)});
        row.enabled = !space_taken();
        row.reason = tr("Wait until the other job is finished.");
        row.open = [this, count = games.size()] {
            space_begun(services_.shrink_games({}, fill(tr("{0} games"), {std::to_string(count)})));
        };
        rows.push_back(std::move(row));
    }
    std::move(games.begin(), games.end(), std::back_inserter(rows));
}

std::string Launcher::mods_rows(std::vector<PageRow> &rows, int &key, const Game &game)
{
    const std::string state = game.mods == 0 ? std::string{tr("None")} : fill(tr("{0} on"), {std::to_string(game.mods_on)});
    PageRow all;
    all.kind = PageRow::Kind::link;
    all.key = ++key;
    all.label = tr(mods_name());
    all.help = tr("What is installed, and mods to download.");
    all.value = state;
    all.open = [this] { open_mods(false); };
    rows.push_back(std::move(all));
    if (game.mods > 0)
    {
        PageRow use;
        use.kind = PageRow::Kind::toggle;
        use.key = ++key;
        use.label = tr("Use mods");
        use.help = tr("Turns all of this game's mods on or off. Each one's own switch stays as it is.");
        use.on = game.mods_enabled;
        use.toggle = [this](bool) {
            toggle_library_mods();
            cues_.clear();
            return true;
        };
        rows.push_back(std::move(use));
        rows.push_back(pack_row(game, ++key));
    }
    return state;
}

// "Compress mods" in a game's settings.
PageRow Launcher::pack_row(const Game &game, int key)
{
    const ModsSpace space = services_.mods_space(game.title_id);
    PageRow row;
    row.kind = PageRow::Kind::link;
    row.key = key;
    row.label = tr("Compress mods");
    row.help = tr("They take less room and work as before. Each can still be removed alone.");
    row.value = !space.known ? std::string{space_taken() ? "" : tr("Reading…")} : mod_space_text(space.all);
    row.enabled = space.known && !space.mods.empty() && !space_taken();
    row.reason = space_taken() ? tr("Wait until the other job is finished.") :
                 space.known     ? tr("No mod of this game replaces game files.") :
                                   tr("Reading…");
    row.open = [this, name = game.name] { ask_space(SpaceAsk::mods, name); };
    return row;
}

void Launcher::ask_space(SpaceAsk what, const std::string &name, const std::string &file)
{
    space_from_ = modal_;
    space_ask_ = what;
    space_name_ = name;
    space_mod_ = -1;
    if (what == SpaceAsk::mods && !games_.empty())
    {
        space_title_ = games_[static_cast<std::size_t>(library_.selected)].title_id;
        space_mods_ = services_.mods_space(space_title_);
    }
    space_file_ = file;
    if (what == SpaceAsk::old_files)
        space_old_ = services_.old_files(file);
    if (what == SpaceAsk::updates)
    {
        const GameSpace space = services_.game_space(file);
        space_updates_ = services_.game_versions(file).updates;
        std::erase_if(space_updates_, [&](const VersionUpdate &update) {
            return std::none_of(space.updates.begin(), space.updates.end(), [&](const GameSpace::Update &one) { return one.version == update.version; });
        });
    }
    if (what == SpaceAsk::move_to)
        move_places_ = services_.move_places(file);
    space_rows_.visible = 4;
    space_rows_.pitch = 112.0f;
    space_rows_.wrap = false;
    // (Back is in focus where something is to be done at once.)
    space_rows_.reset(static_cast<int>(space_rows().size()), what == SpaceAsk::mods || what == SpaceAsk::updates || what == SpaceAsk::move_to ? 0 : static_cast<int>(space_rows().size()) - 1);
    modal_ = modal_shown_ = Modal::space;
    message_.clear();
    cue(Cue::open);
}

// What the open question offers, from the top.
std::vector<Launcher::SpaceRow> Launcher::space_rows() const
{
    std::vector<SpaceRow> rows;
    switch (space_ask_)
    {
    case SpaceAsk::stop:
        rows.push_back({SpaceDo::stop, tr("Stop"), tr("Nothing is changed.")});
        break;
    case SpaceAsk::old_files:
        rows.push_back({SpaceDo::delete_old, tr("Delete the old files"), fill(tr("{0} less"), {space_text(space_old_.bytes)})});
        rows.push_back({SpaceDo::delete_one, tr("Delete the one file instead"), fill(tr("{0} less"), {space_text(space_old_.one)})});
        break;
    case SpaceAsk::updates:
    {
        const GameSpace space = services_.game_space(space_file_);
        for (const GameSpace::Update &update : space.updates)
            rows.push_back({SpaceDo::choose_update, update_name(update.version), fill(tr("{0} less"), {space_text(update.frees)}), static_cast<int>(rows.size())});
        return rows;
    }
    case SpaceAsk::move_to:
        for (const MovePlace &place : move_places_)
            rows.push_back({SpaceDo::move_to, move_place_name(place.id), place.free == 0 ? std::string{} : fill(tr("{0} free"), {space_text(place.free)}), place.id});
        return rows;
    case SpaceAsk::move_what:
    {
        const auto count = [&](MoveItem::Kind kind) {
            return std::count_if(move_items_.begin(), move_items_.end(), [&](const MoveItem &item) { return item.kind == kind; });
        };
        const auto game = count(MoveItem::Kind::game), updates = count(MoveItem::Kind::update), mods = count(MoveItem::Kind::mod);
        if ((game != 0) + (updates != 0) + (mods != 0) > 1)
            rows.push_back({SpaceDo::move_what, tr("Everything of this game"), {}, -1});
        if (game != 0)
            rows.push_back({SpaceDo::move_what, tr("Only the game"), {}, static_cast<int>(MoveItem::Kind::game)});
        if (updates != 0)
            rows.push_back({SpaceDo::move_what, tr("Only updates and DLC"), std::to_string(updates), static_cast<int>(MoveItem::Kind::update)});
        if (mods != 0)
            rows.push_back({SpaceDo::move_what, tr("Only mods"), std::to_string(mods), static_cast<int>(MoveItem::Kind::mod)});
        return rows;
    }
    case SpaceAsk::move_same:
        rows.push_back({SpaceDo::move_replace, tr("Replace the one there"), tr("It is deleted.")});
        rows.push_back({SpaceDo::move_both, tr("Keep both"), move_at_ < move_items_.size() ? fill(tr("This one becomes {0}"), {move_items_[move_at_].other}) : std::string{}});
        rows.push_back({SpaceDo::move_skip, tr("Don't move this one"), {}});
        break;
    case SpaceAsk::update:
        rows.push_back({SpaceDo::take_out, tr("Remove an update"), {}});
        break;
    case SpaceAsk::mods:
        if (space_mods_.mods.size() > 1)
            rows.push_back({SpaceDo::choose, tr("All mods"), mod_space_text(space_mods_.all), -1});
        for (std::size_t i = 0; i < space_mods_.mods.size(); ++i)
            rows.push_back({SpaceDo::choose, space_mods_.mods[i].name, mod_space_text(space_mods_.mods[i]), static_cast<int>(i)});
        return rows;
    case SpaceAsk::mod:
    {
        const ModSpace &mod = chosen_mod_space();
        if (mod.possible >= kWorth)
            rows.push_back({SpaceDo::pack, tr("Compress"), fill(tr("About {0} less"), {space_text(mod.possible)})});
        if (mod.packed)
            rows.push_back({SpaceDo::unpack, tr("Unpack again"), fill(tr("Takes {0} more."), {space_text(mod.saved)})});
        break;
    }
    }
    rows.push_back({SpaceDo::back, tr("Back"), {}});
    return rows;
}

const ModSpace &Launcher::chosen_mod_space() const
{
    return space_mod_ >= 0 && space_mod_ < static_cast<int>(space_mods_.mods.size()) ?
               space_mods_.mods[static_cast<std::size_t>(space_mod_)] : space_mods_.all;
}

void Launcher::space_back()
{
    if (space_ask_ == SpaceAsk::mod)
    {
        const int at = space_mod_ + (space_mods_.mods.size() > 1 ? 1 : 0);
        space_ask_ = SpaceAsk::mods;
        space_rows_.reset(static_cast<int>(space_rows().size()), std::max(at, 0));
        cue(Cue::back);
        return;
    }
    if (space_ask_ == SpaceAsk::update)
    {
        space_ask_ = SpaceAsk::updates;
        space_rows_.reset(static_cast<int>(space_rows().size()), 0);
        cue(Cue::back);
        return;
    }
    if (space_ask_ == SpaceAsk::move_what || space_ask_ == SpaceAsk::move_same)
    {
        space_ask_ = SpaceAsk::move_to;
        space_rows_.reset(static_cast<int>(space_rows().size()), 0);
        cue(Cue::back);
        return;
    }
    // To the page it was opened from: the game's settings, or Settings.
    modal_ = space_from_;
    if (modal_ != Modal::none)
        modal_shown_ = modal_;
    page_dirty_ = true;
    message_.clear();
    cue(Cue::back);
}

void Launcher::press_space(Key key)
{
    if (key == Key::up || key == Key::down)
    {
        if (space_rows_.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    }
    if (key == Key::circle)
        return space_back();
    const std::vector<SpaceRow> rows = space_rows();
    if (key != Key::cross || space_rows_.selected < 0 || space_rows_.selected >= static_cast<int>(rows.size()))
        return;
    const SpaceRow &row = rows[static_cast<std::size_t>(space_rows_.selected)];
    bool begun = false;
    switch (row.what)
    {
    case SpaceDo::back:
        return space_back();
    case SpaceDo::choose:
        space_mod_ = row.mod;
        space_ask_ = SpaceAsk::mod;
        space_rows_.reset(static_cast<int>(space_rows().size()), 0);
        cue(Cue::select);
        return;
    case SpaceDo::choose_update:
        if (const GameSpace space = services_.game_space(space_file_); row.mod >= 0 && row.mod < static_cast<int>(space.updates.size()))
            space_update_ = space.updates[static_cast<std::size_t>(row.mod)].version;
        else
            return;
        space_uses_ = services_.update_uses(space_file_, space_update_);
        space_ask_ = SpaceAsk::update;
        space_rows_.reset(static_cast<int>(space_rows().size()), 1);
        cue(Cue::select);
        return;
    case SpaceDo::move_to:
        move_place_ = row.mod;
        move_items_ = services_.move_items(space_file_, move_place_);
        if (move_items_.empty())
        {
            say(tr("Everything of this game is there already."), true);
            return cue(Cue::error);
        }
        space_ask_ = SpaceAsk::move_what;
        space_rows_.reset(static_cast<int>(space_rows().size()), 0);
        cue(Cue::select);
        return;
    case SpaceDo::move_what:
        if (row.mod >= 0)
            std::erase_if(move_items_, [&](const MoveItem &item) { return static_cast<int>(item.kind) != row.mod; });
        move_at_ = 0;
        return move_next();
    case SpaceDo::move_replace:
    case SpaceDo::move_both:
    case SpaceDo::move_skip:
        if (move_at_ >= move_items_.size())
            return space_back();
        if (row.what == SpaceDo::move_skip)
            move_items_.erase(move_items_.begin() + static_cast<std::ptrdiff_t>(move_at_));
        else
            move_items_[move_at_++].same = row.what == SpaceDo::move_replace ? MoveItem::Same::replace : MoveItem::Same::both;
        return move_next();
    case SpaceDo::take_out:
        begun = services_.take_out_update(space_file_, space_name_ + "  \xC2\xB7  " + update_name(space_update_), space_update_);
        break;
    case SpaceDo::delete_old:
    case SpaceDo::delete_one:
    {
        std::string message;
        const bool well = services_.delete_old_files(space_file_, row.what == SpaceDo::delete_one, &message);
        space_back();
        cues_.clear();
        cue(well ? Cue::saved : Cue::error);
        say(message.empty() ? std::string{tr("Wait until the other job is finished.")} : message, !well);
        rescan_ = true;
        return;
    }
    case SpaceDo::stop:
        services_.stop_space_job();
        begun = true;
        break;
    case SpaceDo::pack:
    case SpaceDo::unpack:
        begun = services_.pack_mods(space_title_, space_mod_ < 0 ? std::vector<std::string>{} : std::vector<std::string>{chosen_mod_space().name},
                                    row.what == SpaceDo::unpack,
                                    space_mod_ < 0 ? space_name_ : space_name_ + "  \xC2\xB7  " + chosen_mod_space().name);
        break;
    }
    if (begun)
    {
        const unsigned finished = space_job_.finished; // (one that has ended already is still to be told: poll_space)
        space_job_ = services_.space_job();
        space_job_.finished = finished;
        modal_ = space_from_;
        if (modal_ != Modal::none)
            modal_shown_ = modal_;
        page_dirty_ = true;
        message_.clear();
        cue(Cue::select);
    }
    else
    {
        say(tr("Wait until the other job is finished."), true);
        cue(Cue::error);
    }
}

void Launcher::poll_space()
{
    // One file was just made of a game: its old files are asked about, once the Library has it and nothing else is open.
    if (std::string made = services_.joined_game(); !made.empty())
        joined_file_ = std::move(made);
    if (!joined_file_.empty() && !space_taken() && (modal_ == Modal::none || modal_ == Modal::game) && selected_game_.empty() && !transition_.running)
        if (const auto game = std::find_if(games_.begin(), games_.end(), [&](const Game &one) { return !one.remote && one.file == joined_file_; }); game != games_.end())
        {
            const std::string file = std::exchange(joined_file_, {});
            if (services_.old_files(file).any())
                ask_space(SpaceAsk::old_files, game->name, file);
        }
    const unsigned before = space_job_.finished;
    space_job_ = services_.space_job();
    if (space_job_.finished == before)
        return;
    page_dirty_ = true;
    say(space_job_.message, !space_job_.well);
    if (selected_game_.empty())
        cue(space_job_.well ? Cue::saved : Cue::error);
}

void Launcher::draw_space(Canvas &c, float open)
{
    const std::vector<SpaceRow> found = space_rows();
    std::vector<DialogRow> rows(found.size());
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        rows[i].title = found[i].title;
        rows[i].detail = found[i].detail;
    }
    static constexpr Hint kHints[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    DialogContent content;
    std::string text, warning;
    content.subtitle = space_name_;
    switch (space_ask_)
    {
    case SpaceAsk::stop:
        content.title = tr("Stop this?");
        text = space_job_.busy ? space_working() : space_job_.message;
        break;
    case SpaceAsk::old_files:
    {
        content.title = tr("Delete the old files");
        std::string names;
        for (const std::string &name : space_old_.names)
            names += (names.empty() ? "" : ", ") + name;
        text = fill(tr("These are no longer needed: {0}"), {names}) + "\n" + std::string{tr("Only {app} can play the one file. For another emulator, keep the old files.")};
        content.text_most = 8;
        // (Said here because nothing can be done about it afterwards.)
        warning = tr("An update that comes out later cannot be added to the one file yet.");
        if (!space_old_.started)
            warning = std::string{tr("The game has not been started from the one file yet.")} + " " + warning;
        break;
    }
    case SpaceAsk::updates:
        content.title = tr("Remove an update");
        break;
    case SpaceAsk::move_to:
        content.title = tr("Move the game");
        content.subtitle = space_name_;
        break;
    case SpaceAsk::move_what:
        content.title = tr("Move the game");
        content.subtitle = space_name_;
        break;
    case SpaceAsk::move_same:
        content.title = tr("Move the game");
        content.subtitle = space_name_;
        if (move_at_ < move_items_.size())
            text = fill(tr("There is already one with this name: {0}"), {move_items_[move_at_].name});
        break;
    case SpaceAsk::update:
        content.title = tr("Remove an update");
        text = update_name(space_update_) + "\n" + tr("It is gone for good then. Save data stays.");
        if (!space_uses_.versions.empty())
            text += "\n" + fill(tr("Game versions that use it: {0}"), {space_uses_.versions});
        if (!space_uses_.mods.empty())
            text += "\n" + fill(tr("Mods that need it: {0}"), {space_uses_.mods});
        content.text_most = 8;
        break;
    case SpaceAsk::mods:
        content.title = tr("Compress mods");
        break;
    case SpaceAsk::mod:
        content.title = tr("Compress mods");
        content.subtitle = space_mod_ < 0 ? std::string_view{tr("All mods")} : std::string_view{chosen_mod_space().name};
        break;
    }
    content.text = text;
    content.warning = warning;
    content.rows = rows;
    content.hints = kHints;
    content.message = message_;
    content.message_warning = message_warning_;
    tall_.draw(c, content, space_rows_.selected, open);
}

} // namespace pe::ui
