// EglantinePS5 - Launcher: a game's versions (headless/game_versions.h). A version is a way to
// start the game: its game file, update, DLC, mods and save data. A game with two or more asks
// which one when it starts (the picker, the last one used chosen first); Game settings > Versions
// lists them (add, edit, rename, remove, one version per mod) and the editor sets one.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/layout.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <string>

namespace pe::ui
{

using audio::Cue;

namespace
{

constexpr const char *kMainSave = "main";

const char *kSeparator = "  \xC2\xB7  ";

} // namespace

// ---------------------------------------------------------------- how a mod or DLC shows

ItemState item_state(const ItemCheck &check)
{
    ItemState state;
    state.on = check.used || check.blocking;
    if (check.blocking)
    {
        state.warning = true;
        state.reason = fill(tr("Keeps this version from starting: {0}"), {check.note});
    }
    else if (check.left_out)
    {
        // Made for other updates: not with this one. Nobody knows which (its version not set):
        // Cross can still say it works with this one.
        state.usable = check.fit == Fit::unknown;
        state.reason = check.fit == Fit::unknown ? check.note : fill(tr("Left out: {0}"), {check.note});
    }
    else if (check.fit == Fit::no && !check.used)
    {
        state.usable = false;
        state.reason = check.note;
    }
    else if (check.fit != Fit::yes)
        state.reason = check.note;
    return state;
}

// ---------------------------------------------------------------- what a version is

std::string Launcher::version_save_label(const GameVersion &version) const
{
    if (version.save == kMainSave)
        return tr("Usual save data");
    if (version.save.empty() || version.save == version.id)
        return tr("Own save data");
    // Another version's own folder, or one another version shares too.
    for (const GameVersion &other : versions_.list)
        if (other.id != version.id && (other.id == version.save || other.save == version.save))
            return fill(tr("Shared with {0}"), {other.name});
    return tr("Save data of a removed version");
}

std::string Launcher::version_summary(const GameVersion &version) const
{
    std::string line = version.update != 0 ? fill(tr("Update {0}"), {version.update_label}) : std::string{tr("No update")};
    if (!versions_.dlc.empty())
    {
        // The DLC it uses: those it does not leave out, minus any its update is too old for.
        const int on = version.dlc_used >= 0 ? version.dlc_used :
                       static_cast<int>(versions_.dlc.size()) -
                       static_cast<int>(std::count_if(versions_.dlc.begin(), versions_.dlc.end(), [&](const VersionDlc &dlc) {
                           return std::find(version.dlc_off.begin(), version.dlc_off.end(), dlc.title_id) != version.dlc_off.end();
                       }));
        line += kSeparator + (on == static_cast<int>(versions_.dlc.size()) ? std::string{tr("All DLC")} :
                              on == 0 ? std::string{tr("No DLC")} :
                                        fill(tr("{0} of {1} DLC"), {std::to_string(on), std::to_string(versions_.dlc.size())}));
    }
    if (!version.own_mods)
        line += kSeparator + (version.mods_used >= 0 ? fill(tr("Game's mods ({0})"), {std::to_string(version.mods_used)})
                                                     : std::string{tr("Game's mods")});
    else if (version.mods.empty())
        line += kSeparator + std::string{tr("No mods")};
    else
        line += kSeparator + fill(version.mods.size() == 1 ? tr("{0} mod") : tr("{0} mods"), {std::to_string(version.mods.size())});
    line += kSeparator + version_save_label(version);
    return line;
}

bool Launcher::save_versions(std::vector<GameVersion> list)
{
    const bool saved = services_.set_game_versions(versions_file_, list);
    versions_ = services_.game_versions(versions_file_);
    refresh_version_check();
    // The Library's count follows.
    for (Game &game : games_)
        if (game.file == versions_file_)
            game.versions = static_cast<int>(versions_.list.size());
    // (What its saves are called, and which of them count, follows too.)
    if (const auto known = ach_summaries_.find(versions_.title_id & ~0xFFFull); known != ach_summaries_.end())
        known->second.old = true;
    if (!saved)
    {
        say(tr("Could not save. Please try again."), true);
        cue(Cue::error);
    }
    return saved;
}

void Launcher::refresh_version_check()
{
    version_check_ = {};
    if (modal_ == Modal::version_edit || modal_shown_ == Modal::version_edit)
        if (version_editing_ >= 0 && version_editing_ < static_cast<int>(versions_.list.size()))
            version_check_ = services_.check_version(versions_file_, versions_.list[static_cast<std::size_t>(version_editing_)]);
}

bool Launcher::mark_works_with(const std::string &name, std::uint32_t update)
{
    for (const Mod &mod : services_.mods(versions_.title_id))
    {
        if (mod.name != name)
            continue;
        if (mod.detected || mod.works_with.any)
            return true;
        WorksWith works = mod.works_with;
        if (std::find(works.updates.begin(), works.updates.end(), update) == works.updates.end())
            works.updates.push_back(update);
        return services_.set_mod_works_with(versions_.title_id, name, works);
    }
    return false;
}

// ---------------------------------------------------------------- the picker

void Launcher::ask_version(const std::string &file)
{
    // A start for a game's PS5 tile: the setup guide waits for the next normal start.
    setup_waiting_ = false;
    std::string title, cover;
    title_and_cover(file, title, cover);
    (void)pick_version(file, title, cover);
}

void Launcher::title_and_cover(const std::string &file, std::string &title, std::string &cover)
{
    // Until the Library has read the game: its file's name without the extension.
    title = file.substr(0, file.find_last_of('.'));
    cover.clear();
    if (const Game *game = game_of(file); game != nullptr)
    {
        title = game->name;
        cover = game->cover;
    }
    else if (file == home_.last_file)
    {
        title = home_.last_title;
        cover = home_.last_cover;
    }
    else
    {
        for (const Recent &recent : home_.recents)
            if (recent.file == file)
            {
                title = recent.title;
                cover = recent.cover;
            }
    }
}

// ---------------------------------------------------------------- the versions dialog
// One dialog (a ListDialog) for a game's versions, whether it opens as a game starts (the
// picker) or from Game settings > Versions: the same rows and the same buttons. Cross starts the
// highlighted version, Square adds one (and opens it in the editor), Triangle edits it, Options
// offers Rename, Remove and One version per mod, Circle goes back.

bool Launcher::pick_version(const std::string &file, const std::string &title, const std::string &cover)
{
    GameVersions versions = services_.game_versions(file);
    if (versions.list.size() < 2)
        return false;
    open_versions_dialog(file, title, cover, Modal::none);
    return true;
}

void Launcher::open_versions(const std::string &file)
{
    std::string title = file, cover;
    if (const Game *game = game_of(file); game != nullptr)
        title = game->name, cover = game->cover;
    open_versions_dialog(file, title, cover, versions_back_);
}

void Launcher::open_versions_dialog(const std::string &file, const std::string &title, const std::string &cover,
                                    Modal back)
{
    versions_ = services_.game_versions(file);
    versions_file_ = file;
    versions_title_ = title;
    versions_cover_ = cover;
    versions_back_ = back;
    int last = 0;
    for (int i = 0; i < static_cast<int>(versions_.list.size()); ++i)
        if (versions_.list[static_cast<std::size_t>(i)].id == versions_.last)
            last = i;
    version_menu_kind_ = VersionMenu::none;
    remove_armed_ = -1;
    versions_dialog_.open(std::max(1, static_cast<int>(versions_.list.size())), last);
    modal_ = modal_shown_ = Modal::version_pick;
    message_.clear();
    cue(Cue::modal_open);
}

void Launcher::back_to_version_pick()
{
    // From the editor: the dialog again, read anew (the edit may have renamed, changed or removed
    // versions), on the version that was edited.
    const int edited = version_editing_;
    open_versions_dialog(versions_file_, versions_title_, versions_cover_, versions_back_);
    if (!cues_.empty() && cues_.back() == Cue::modal_open)
        cues_.back() = Cue::back;
    if (edited >= 0 && edited < static_cast<int>(versions_.list.size()))
        versions_dialog_.open(static_cast<int>(versions_.list.size()), edited);
}

std::vector<DialogRow> Launcher::version_rows(std::vector<std::string> &details) const
{
    std::vector<DialogRow> rows;
    details.clear();
    if (versions_.list.empty())
    {
        details.push_back(tr("As installed. Triangle changes it, Square adds another."));
        DialogRow row;
        row.title = tr("This game");
        row.detail = details.back();
        rows.push_back(row);
        return rows;
    }
    details.reserve(versions_.list.size());
    for (const GameVersion &version : versions_.list)
        details.push_back(version.problem.empty() ? version_summary(version) : version.problem);
    for (std::size_t i = 0; i < versions_.list.size(); ++i)
    {
        const GameVersion &version = versions_.list[i];
        DialogRow row;
        row.title = version.name;
        row.detail = details[i];
        row.tag = version.id == versions_.last ? tr("Last played") : "";
        row.enabled = version.problem.empty();
        row.reason = details[i];
        rows.push_back(row);
    }
    return rows;
}

// The way a game without versions starts, as a version: the newest update, the game's mods, the usual save data.
GameVersion Launcher::usual_version() const
{
    GameVersion usual;
    usual.update = versions_.updates.empty() ? 0 : versions_.updates.front().version;
    usual.update_label = versions_.updates.empty() ? std::string{} : versions_.updates.front().label;
    usual.save = kMainSave;
    return usual;
}

void Launcher::add_version()
{
    // New versions: a game that had none keeps the way it started until now as its first one
    // (the newest update, the game's mods, the usual save data).
    std::vector<GameVersion> list = versions_.list;
    if (list.empty())
    {
        list.push_back(usual_version());
    }
    GameVersion version;
    if (!versions_.updates.empty())
    {
        version.update = versions_.updates.front().version;
        version.update_label = versions_.updates.front().label;
    }
    version.own_mods = true;
    version.save.clear(); // its own
    list.push_back(version);
    if (save_versions(std::move(list)))
    {
        cue(Cue::saved);
        open_version_edit(static_cast<int>(versions_.list.size()) - 1);
    }
}

void Launcher::remove_version(int row)
{
    std::vector<GameVersion> list = versions_.list;
    if (row < 0 || row >= static_cast<int>(list.size()))
        return;
    list.erase(list.begin() + row);
    if (save_versions(std::move(list)))
    {
        say(tr("Removed. Its save data stays on the console."));
        cue(Cue::saved);
    }
}

void Launcher::versions_per_mod(int update_index)
{
    // Mods that cannot run together: a version for each, unless one with just that mod and that
    // update is already there. A mod made for (or set to) other updates gets none; one whose
    // version is not set is marked as working with this update (its Works with).
    std::vector<GameVersion> list = versions_.list;
    const int updates = static_cast<int>(versions_.updates.size());
    if (list.empty())
    {
        list.push_back(usual_version());
    }
    const auto fresh = [&] {
        GameVersion version;
        if (update_index >= 0 && update_index < updates)
        {
            version.update = versions_.updates[static_cast<std::size_t>(update_index)].version;
            version.update_label = versions_.updates[static_cast<std::size_t>(update_index)].label;
        }
        version.own_mods = true;
        version.save.clear();
        return version;
    };
    int added = 0, skipped = 0;
    const std::uint32_t update = fresh().update;
    GameVersion probe = fresh();
    probe.mods = versions_.mods;
    const VersionCheck fits = services_.check_version(versions_file_, probe);
    for (std::size_t i = 0; i < versions_.mods.size(); ++i)
    {
        const std::string &mod = versions_.mods[i];
        const ItemCheck *check = i < fits.mods.size() ? &fits.mods[i] : nullptr;
        if (check != nullptr && check->fit == Fit::no)
        {
            ++skipped;
            continue;
        }
        const bool there = std::any_of(list.begin(), list.end(), [&](const GameVersion &version) {
            return version.own_mods && version.mods.size() == 1 && version.mods.front() == mod && version.update == update;
        });
        if (there)
            continue;
        if (check != nullptr && check->fit == Fit::unknown && !check->detected)
            (void)mark_works_with(mod, update);
        GameVersion version = fresh();
        version.mods = {mod};
        list.push_back(std::move(version));
        ++added;
    }
    const std::string skipped_note =
        skipped == 0 ? std::string{} :
                       fill(skipped == 1 ? tr("{0} mod is made for another update, so no version was added for it.") :
                                           tr("{0} mods are made for other updates, so no versions were added for them."),
                            {std::to_string(skipped)});
    if (added == 0)
    {
        say(skipped_note.empty() ? std::string{tr("Each mod already has a version with this update.")} : skipped_note,
            !skipped_note.empty());
        cue(Cue::notify);
        return;
    }
    if (save_versions(std::move(list)))
    {
        say(fill(added == 1 ? tr("Added {0} version.") : tr("Added {0} versions."), {std::to_string(added)}) +
            (skipped_note.empty() ? std::string{} : " " + skipped_note));
        cue(Cue::saved);
    }
}

void Launcher::press_version_pick(Key key)
{
    if (name_edit_.valid())
        return; // the keyboard is open
    const int count = static_cast<int>(versions_.list.size());
    const int row = versions_dialog_.selected();
    // ---- Options' menu over the dialog: its actions, a removal to confirm, or the update for
    // one version per mod ----
    if (version_menu_kind_ != VersionMenu::none)
    {
        if (key == Key::circle)
        {
            play(version_menu_.close());
            version_menu_kind_ = VersionMenu::none;
            return;
        }
        if (key == Key::up || key == Key::down)
        {
            play(version_menu_.move(key == Key::down ? 1 : -1));
            return;
        }
        if (key != Key::cross)
            return;
        const int chosen = version_menu_.selected();
        const VersionMenu kind = version_menu_kind_;
        version_menu_.close();
        version_menu_kind_ = VersionMenu::none;
        if (kind == VersionMenu::actions)
        {
            const int action =
                chosen < static_cast<int>(version_actions_.size()) ? version_actions_[static_cast<std::size_t>(chosen)] : -1;
            if (action == 0)
                rename_version(row);
            else if (action == 1)
            {
                // Removing asks once more, in the same kind of list.
                version_menu_titles_ = {fill(tr("Remove {0}"), {versions_.list[static_cast<std::size_t>(row)].name}),
                                        tr("Keep it")};
                version_menu_details_ = {tr("Its save data stays on the console."), {}};
                version_menu_title_ = tr("Remove this version?");
                version_menu_kind_ = VersionMenu::remove;
                version_menu_.open(2, 1);
                cue(Cue::modal_open);
            }
            else if (action == 2)
            {
                version_menu_titles_.clear();
                version_menu_details_.clear();
                for (const VersionUpdate &update : versions_.updates)
                {
                    version_menu_titles_.push_back(fill(tr("With update {0}"), {update.label}));
                    version_menu_details_.emplace_back();
                }
                version_menu_titles_.push_back(tr("Without an update"));
                version_menu_details_.emplace_back();
                version_menu_title_ = tr("One version per mod");
                version_menu_kind_ = VersionMenu::per_mod;
                // The oldest update is where mods that need an older version usually go.
                version_menu_.open(static_cast<int>(version_menu_titles_.size()),
                                   std::max(0, static_cast<int>(versions_.updates.size()) - 1));
                cue(Cue::modal_open);
            }
            return;
        }
        if (kind == VersionMenu::remove)
        {
            if (chosen == 0)
                remove_version(row);
            else
                cue(Cue::modal_close);
            versions_dialog_.open(std::max(1, static_cast<int>(versions_.list.size())),
                                  std::min(row, std::max(0, static_cast<int>(versions_.list.size()) - 1)));
            return;
        }
        versions_per_mod(chosen);
        versions_dialog_.open(std::max(1, static_cast<int>(versions_.list.size())), row);
        return;
    }
    switch (key)
    {
    case Key::circle:
        versions_dialog_.close();
        message_.clear();
        modal_ = modal_shown_ = versions_back_;
        page_dirty_ = true;
        cue(versions_back_ == Modal::none ? Cue::modal_close : Cue::back);
        return;
    case Key::up:
    case Key::down:
        message_.clear();
        play(versions_dialog_.move(key == Key::down ? 1 : -1));
        return;
    case Key::square:
        add_version();
        return;
    case Key::triangle:
        // (a game's only one, as installed: from now on a version that can be set, with nothing added beside it)
        if (count == 0 && !save_versions({usual_version()}))
            return cue(Cue::error);
        open_version_edit(count == 0 ? 0 : row);
        return;
    case Key::options:
    {
        version_actions_.clear();
        version_menu_titles_.clear();
        version_menu_details_.clear();
        if (row < count)
        {
            version_actions_.push_back(0);
            version_menu_titles_.push_back(tr("Rename"));
            version_menu_details_.push_back(tr("Type it on the PS5's keyboard. Leave it empty to name it from its update and mods."));
            version_actions_.push_back(1);
            version_menu_titles_.push_back(tr("Remove"));
            version_menu_details_.push_back(tr("Its save data stays on the console."));
        }
        if (!versions_.mods.empty())
        {
            version_actions_.push_back(2);
            version_menu_titles_.push_back(tr("One version per mod"));
            version_menu_details_.push_back(tr("For mods that cannot run together."));
        }
        if (version_actions_.empty())
        {
            cue(Cue::error);
            return;
        }
        version_menu_title_ = row < count ? versions_.list[static_cast<std::size_t>(row)].name : versions_title_;
        version_menu_kind_ = VersionMenu::actions;
        version_menu_.open(static_cast<int>(version_actions_.size()), 0);
        cue(Cue::modal_open);
        return;
    }
    case Key::cross:
    {
        std::vector<std::string> details;
        const std::vector<DialogRow> rows = version_rows(details);
        const tok::Interaction what = versions_dialog_.choose(rows);
        if (what == tok::Interaction::refuse && row < count)
            say(versions_.list[static_cast<std::size_t>(row)].problem, true);
        if (what != tok::Interaction::select)
        {
            play(what);
            return;
        }
        if (row < count && !services_.choose_version(versions_file_, versions_.list[static_cast<std::size_t>(row)].id))
        {
            say(tr("Could not save. Please try again."), true);
            cue(Cue::error);
            return;
        }
        modal_ = modal_shown_ = Modal::none;
        message_.clear();
        version_chosen_ = true;
        launch(versions_file_, versions_title_, versions_cover_);
        version_chosen_ = false;
        return;
    }
    default:
        return;
    }
}

// What the game's files hold and cannot be opened (an update or DLC whose ticket is not in the
// file), said on the version page; empty when everything can.
std::string Launcher::locked_notice() const
{
    if (!versions_.locked_update && versions_.locked_dlc == 0)
        return {};
    std::string file = versions_.locked_file;
    constexpr std::size_t kName = 40;
    if (file.size() > kName)
    {
        std::size_t end = kName;
        while (end > 0 && (static_cast<unsigned char>(file[end]) & 0xC0) == 0x80)
            --end;
        file = file.substr(0, end) + "...";
    }
    const std::string count = std::to_string(versions_.locked_dlc);
    if (versions_.locked_ticket)
        return fill(tr("Part of {0} cannot be opened: its ticket does not work with your keys. "
                       "Dump the file again with its tickets."),
                    {file});
    if (versions_.locked_update && versions_.locked_dlc > 0)
        return fill(tr("The update and {1} DLC in {0} cannot be opened: their tickets are missing. "
                       "Dump the file again with its tickets."),
                    {file, count});
    if (versions_.locked_update)
        return fill(tr("The update in {0} cannot be opened: its ticket is missing. "
                       "Dump the file again with its tickets."),
                    {file});
    return fill(tr("{1} DLC in {0} cannot be opened: the tickets are missing. "
                   "Dump the file again with its tickets."),
                {file, count});
}

void Launcher::draw_version_pick(Canvas &c, float open)
{
    (void)open;
    if (const Game *game = game_of(versions_file_); game != nullptr)
        versions_title_ = game->name, versions_cover_ = game->cover;
    std::vector<std::string> details;
    const std::vector<DialogRow> rows = version_rows(details);
    static constexpr Hint kHints[] = {{Pad::cross, TR("Start")},
                                      {Pad::circle, TR("Back")},
                                      {Pad::square, TR("Add")},
                                      {Pad::triangle, TR("Edit")},
                                      {Pad::options, TR("More")}};
    versions_dialog_.draw(c, tr("Choose a version"), versions_title_, rows, kHints, locked_notice());
    if (!message_.empty())
        draw_hint_bar(c, {}, message_, message_warning_);
    if (version_menu_.shown())
    {
        std::vector<DialogRow> menu(version_menu_titles_.size());
        for (std::size_t i = 0; i < menu.size(); ++i)
        {
            menu[i].title = version_menu_titles_[i];
            if (i < version_menu_details_.size())
                menu[i].detail = version_menu_details_[i];
        }
        static constexpr Hint kMenu[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
        version_menu_.draw(c, version_menu_title_, versions_title_, menu, kMenu);
    }
}

// ---------------------------------------------------------------- renaming

void Launcher::rename_version(int version)
{
    if (version < 0 || version >= static_cast<int>(versions_.list.size()) || name_edit_.valid())
        return;
    const GameVersion &shown = versions_.list[static_cast<std::size_t>(version)];
    name_edit_stop_ = false;
    name_edit_version_ = version;
    try
    {
        name_edit_ = std::async(std::launch::async, [this, initial = shown.name] {
            return services_.ask_version_name(initial, name_edit_stop_);
        });
        cue(Cue::select);
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
        cue(Cue::error);
    }
}

void Launcher::update_version_name()
{
    if (!name_edit_.valid() || name_edit_.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
        return;
    std::optional<std::string> answer;
    try
    {
        answer = name_edit_.get();
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
        cue(Cue::error);
        return;
    }
    if (!answer || name_edit_stop_ || (modal_ != Modal::version_pick && modal_ != Modal::version_edit) ||
        name_edit_version_ < 0 || name_edit_version_ >= static_cast<int>(versions_.list.size()))
        return;
    std::vector<GameVersion> list = versions_.list;
    GameVersion &version = list[static_cast<std::size_t>(name_edit_version_)];
    // An empty name gives it back the one made from its update and mods.
    std::string name = *answer;
    while (!name.empty() && name.back() == ' ')
        name.pop_back();
    while (!name.empty() && name.front() == ' ')
        name.erase(name.begin());
    version.named = !name.empty();
    version.name = name;
    if (save_versions(std::move(list)))
    {
        say(tr("Saved for this game. Applies on next launch."));
        cue(Cue::saved);
    }
}

// ---------------------------------------------------------------- the editor
// One version as a settings page (settings_page.hpp): Version (its name, game file, update, save
// data, tile, removal), DLC and Mods. Choices open with Cross; moving never changes anything.

bool Launcher::edit_version(const std::function<bool(GameVersion &, std::vector<GameVersion> &)> &edit,
                            const std::string &said)
{
    if (version_editing_ < 0 || version_editing_ >= static_cast<int>(versions_.list.size()))
        return false;
    std::vector<GameVersion> list = versions_.list;
    GameVersion &version = list[static_cast<std::size_t>(version_editing_)];
    if (!edit(version, list))
        return false;
    if (!save_versions(std::move(list)))
        return false;
    say(said.empty() ? std::string{tr("Saved for this game. Applies on next launch.")} : said);
    return true;
}

namespace
{
std::string update_shown(std::uint32_t update, const std::string &label)
{
    return update != 0 ? "v" + label : std::string{tr("No update")};
}
} // namespace

PageModel Launcher::version_model()
{
    PageModel model;
    if (version_editing_ < 0 || version_editing_ >= static_cast<int>(versions_.list.size()))
        return model;
    const GameVersion &version = versions_.list[static_cast<std::size_t>(version_editing_)];
    const std::string folder = services_.files_folder();
    const auto where_updates = [this] {
        say(fill(tr("Copy update and DLC files (.nsp or .xci) to {0}/updates. They are found when the Library is read again."),
                 {services_.files_folder()}));
    };
    int key = 0;
    model.categories.resize(3);
    model.categories[0].label = tr("Version");
    model.categories[0].about = tr("What starts: its game file, update and save data.");
    model.categories[0].status = update_shown(version.update, version.update_label) + " / " + version_save_label(version);
    model.categories[1].label = tr("DLC");
    model.categories[1].about = tr("Each DLC on or off for this version.");
    model.categories[2].label = tr("Mods");
    model.categories[2].about = tr("The game's Mods settings, or a list of its own.");
    const int shown = version_page_.category();
    for (int id = 0; id < 3; ++id)
    {
        std::vector<PageRow> rows;
        if (id == 0)
        {
            PageRow name;
            name.kind = PageRow::Kind::link;
            name.key = ++key;
            name.label = tr("Name");
            name.help = tr("Type it on the PS5's keyboard. Leave it empty to name it from its update and mods.");
            name.value = version.name;
            name.open = [this] { rename_version(version_editing_); };
            rows.push_back(std::move(name));
            if (versions_.files.size() >= 2)
            {
                PageRow base;
                base.kind = PageRow::Kind::choice;
                base.key = ++key;
                base.label = tr("Game file");
                base.help = tr("Which of the game's files starts.");
                std::string current = version.base;
                if (current.empty())
                    for (const VersionUpdate &installed : versions_.updates)
                        if (installed.version == version.update && !installed.file.empty())
                            current = installed.file;
                base.chosen = 0;
                for (int i = 0; i < static_cast<int>(versions_.files.size()); ++i)
                {
                    base.choices.push_back(versions_.files[static_cast<std::size_t>(i)]);
                    if (versions_.files[static_cast<std::size_t>(i)] == current)
                        base.chosen = i;
                }
                base.value = base.choices[static_cast<std::size_t>(base.chosen)];
                base.choose = [this](int i) {
                    return edit_version([&](GameVersion &v, std::vector<GameVersion> &) {
                        v.base = i == 0 ? std::string{} : versions_.files[static_cast<std::size_t>(i)];
                        return true;
                    });
                };
                rows.push_back(std::move(base));
            }
            {
                // The installed updates, newest first, then none. Each says beforehand what it
                // would turn off; choosing it does that.
                PageRow update;
                update.kind = PageRow::Kind::choice;
                update.key = ++key;
                update.label = tr("Update");
                update.value = update_shown(version.update, version.update_label);
                if (versions_.updates.empty())
                {
                    update.kind = PageRow::Kind::action;
                    update.help = fill(tr("None installed. Copy update files to {0}/updates."), {folder});
                    update.open = where_updates;
                }
                else
                {
                    update.help = tr("Mods and DLC that do not fit an update are turned off with it.");
                    update.chosen = static_cast<int>(versions_.updates.size());
                    for (int i = 0; i <= static_cast<int>(versions_.updates.size()); ++i)
                    {
                        const bool none = i == static_cast<int>(versions_.updates.size());
                        GameVersion candidate = version;
                        candidate.update = none ? 0 : versions_.updates[static_cast<std::size_t>(i)].version;
                        candidate.update_label = none ? std::string{} : versions_.updates[static_cast<std::size_t>(i)].label;
                        update.choices.push_back(update_shown(candidate.update, candidate.update_label));
                        if (candidate.update == version.update)
                        {
                            update.chosen = i;
                            update.details.emplace_back();
                            continue;
                        }
                        const VersionCheck check = services_.check_version(versions_file_, candidate);
                        update.details.push_back(check.conflicts.empty() ? std::string{} :
                                                                           fill(tr("Turns off: {0}"), {check.conflicts}));
                    }
                    update.choose = [this](int i) {
                        const int updates = static_cast<int>(versions_.updates.size());
                        const std::uint32_t next = i < updates ? versions_.updates[static_cast<std::size_t>(i)].version : 0;
                        const std::string label = i < updates ? versions_.updates[static_cast<std::size_t>(i)].label : std::string{};
                        return edit_version([&](GameVersion &v, std::vector<GameVersion> &list) {
                            const std::uint32_t before = v.update;
                            GameVersion candidate = v;
                            candidate.update = next;
                            candidate.update_label = label;
                            const VersionCheck check = services_.check_version(versions_file_, candidate);
                            v.update = next;
                            v.update_label = label;
                            for (const std::string &mod : check.conflict_mods)
                                v.mods.erase(std::remove(v.mods.begin(), v.mods.end(), mod), v.mods.end());
                            for (const std::uint64_t dlc : check.conflict_dlc)
                                if (std::find(v.dlc_off.begin(), v.dlc_off.end(), dlc) == v.dlc_off.end())
                                    v.dlc_off.push_back(dlc);
                            // A save written by a newer update is not opened by an older one, nor
                            // shared with a version of another update: it gets its own then.
                            const std::string key_of = v.save.empty() ? v.id : v.save;
                            if (key_of != v.id &&
                                (v.update < before || std::any_of(list.begin(), list.end(), [&](const GameVersion &other) {
                                     return other.id != v.id && (other.save.empty() ? other.id : other.save) == key_of &&
                                            other.update != v.update;
                                 })))
                                v.save = v.id;
                            return true;
                        });
                    };
                }
                rows.push_back(std::move(update));
            }
            {
                // Its own, the game's usual one, or another version's: only save data that no
                // version with another update uses.
                PageRow save;
                save.kind = PageRow::Kind::choice;
                save.key = ++key;
                save.label = tr("Save data");
                save.help = tr("Only versions with the same update can share save data.");
                save.value = version_save_label(version);
                const std::vector<GameVersion> &list = versions_.list;
                std::vector<std::string> keys{version.id};
                const auto shareable = [&](const std::string &k) {
                    return std::none_of(list.begin(), list.end(), [&](const GameVersion &other) {
                        const std::string other_key = other.save.empty() ? other.id : other.save;
                        return other.id != version.id && other_key == k && other.update != version.update;
                    });
                };
                if (shareable(kMainSave))
                    keys.push_back(kMainSave);
                for (const GameVersion &other : list)
                    if (other.id != version.id)
                    {
                        const std::string key_of = other.save.empty() ? other.id : other.save;
                        if (std::find(keys.begin(), keys.end(), key_of) == keys.end() && shareable(key_of))
                            keys.push_back(key_of);
                    }
                const std::string current = version.save.empty() ? version.id : version.save;
                for (const std::string &k : keys)
                {
                    GameVersion probe = version;
                    probe.save = k;
                    save.choices.push_back(k == version.id ? std::string{tr("Own save data")} : version_save_label(probe));
                    if (k == current)
                        save.chosen = static_cast<int>(save.choices.size()) - 1;
                }
                save.cards = save.choices.size() <= 3;
                save.choose = [this, keys](int i) {
                    return edit_version([&](GameVersion &v, std::vector<GameVersion> &) {
                        v.save = keys[static_cast<std::size_t>(i)];
                        return true;
                    });
                };
                rows.push_back(std::move(save));
            }
            if (home_tiles_.available)
            {
                PageRow tile;
                tile.kind = PageRow::Kind::toggle;
                tile.key = ++key;
                tile.label = tr("Tile on the PS5 home screen");
                tile.help = tr("Starts this version from the PS5 home screen.");
                tile.on = version.tile;
                tile.toggle = [this](bool on) {
                    return edit_version(
                        [&](GameVersion &v, std::vector<GameVersion> &) {
                            v.tile = on;
                            return true;
                        },
                        on ? tr("Added. The version will appear on the PS5 home screen shortly.") :
                             tr("Removed. Close " EDEN_APP_NAME " to remove the version from the PS5 home screen."));
                };
                rows.push_back(std::move(tile));
            }
            PageRow remove;
            remove.kind = PageRow::Kind::action;
            remove.key = ++key;
            remove.label = tr("Remove this version");
            remove.help = tr("Its save data stays on the console.");
            remove.warning = true;
            remove.open = [this] {
                if (remove_armed_ != version_editing_)
                {
                    remove_armed_ = version_editing_;
                    say(fill(tr("Press again to remove {0}. Its save data stays on the console."),
                             {versions_.list[static_cast<std::size_t>(version_editing_)].name}),
                        true);
                    cue(Cue::notify);
                    return;
                }
                remove_armed_ = -1;
                const int removed = version_editing_;
                version_editing_ = -1;
                remove_version(removed);
                const std::string said = message_;
                open_versions_dialog(versions_file_, versions_title_, versions_cover_, versions_back_);
                say(said);
            };
            rows.push_back(std::move(remove));
        }
        else if (id == 1)
        {
            if (versions_.dlc.empty())
            {
                PageRow none;
                none.kind = PageRow::Kind::action;
                none.key = ++key;
                none.label = tr("No DLC installed");
                none.help = fill(tr("Copy DLC files to {0}/updates."), {folder});
                none.open = where_updates;
                rows.push_back(std::move(none));
            }
            int on = 0;
            for (int i = 0; i < static_cast<int>(versions_.dlc.size()); ++i)
            {
                const VersionDlc &dlc = versions_.dlc[static_cast<std::size_t>(i)];
                const ItemCheck *check =
                    i < static_cast<int>(version_check_.dlc.size()) ? &version_check_.dlc[static_cast<std::size_t>(i)] : nullptr;
                PageRow row;
                row.kind = PageRow::Kind::toggle;
                row.key = ++key;
                row.label = dlc.label;
                // As the start decides it (item_state): a DLC its update is too old for is faded
                // with why, whether the version has it on or not.
                const ItemState state = check != nullptr ? item_state(*check) : ItemState{};
                const bool chosen =
                    std::find(version.dlc_off.begin(), version.dlc_off.end(), dlc.title_id) == version.dlc_off.end();
                row.on = check != nullptr ? state.on : chosen;
                on += row.on ? 1 : 0;
                row.help = state.reason;
                row.enabled = state.usable;
                row.reason = state.reason;
                row.warning = state.warning;
                row.toggle = [this, title = dlc.title_id](bool use) {
                    return edit_version([&](GameVersion &v, std::vector<GameVersion> &) {
                        if (use)
                            v.dlc_off.erase(std::remove(v.dlc_off.begin(), v.dlc_off.end(), title), v.dlc_off.end());
                        else
                            v.dlc_off.push_back(title);
                        return true;
                    });
                };
                rows.push_back(std::move(row));
            }
            model.categories[1].status =
                versions_.dlc.empty() ? std::string{tr("None installed")} :
                                        fill(tr("{0} of {1} on"), {std::to_string(on), std::to_string(versions_.dlc.size())});
        }
        else
        {
            PageRow game_mods;
            game_mods.kind = PageRow::Kind::toggle;
            game_mods.key = ++key;
            game_mods.label = tr("Use the game's Mods settings");
            game_mods.help = tr("Off: this version has a list of its own.");
            game_mods.on = !version.own_mods;
            game_mods.toggle = [this](bool follow) {
                return edit_version([&](GameVersion &v, std::vector<GameVersion> &) {
                    v.own_mods = !follow;
                    // Its own list starts from what the game's Mods settings give it now.
                    if (v.own_mods && v.mods.empty())
                        for (std::size_t i = 0; i < versions_.mods.size() && i < version_check_.mods.size(); ++i)
                            if (version_check_.mods[i].used)
                                v.mods.push_back(versions_.mods[i]);
                    return true;
                });
            };
            rows.push_back(std::move(game_mods));
            if (versions_.mods.empty())
            {
                PageRow none;
                none.kind = PageRow::Kind::action;
                none.key = ++key;
                none.label = tr("No mods found");
                none.help = fill(tr("Copy each mod's folder to {0}/mods."), {folder});
                none.open = [this] {
                    say(fill(tr("Copy each mod's folder to {0}/mods (as mods/<title ID>/<mod>/ or as packed for Atmosphere). Mods without a game are added in Game settings, Mods and cheats."),
                             {services_.files_folder()}));
                };
                rows.push_back(std::move(none));
            }
            int on = 0;
            for (int i = 0; i < static_cast<int>(versions_.mods.size()); ++i)
            {
                const std::string &name = versions_.mods[static_cast<std::size_t>(i)];
                const ItemCheck *check =
                    i < static_cast<int>(version_check_.mods.size()) ? &version_check_.mods[static_cast<std::size_t>(i)] : nullptr;
                PageRow row;
                row.kind = PageRow::Kind::toggle;
                row.key = ++key;
                row.label = name;
                // As the start decides it (item_state, from content_compat.h's plan): a mod that
                // does not fit this update is faded with why, also when it comes from the game's
                // Mods settings and the start leaves it out.
                const ItemState state = check != nullptr ? item_state(*check) : ItemState{};
                row.on = check != nullptr ? state.on :
                         version.own_mods ? std::find(version.mods.begin(), version.mods.end(), name) != version.mods.end() :
                                            true;
                on += row.on ? 1 : 0;
                row.help = state.reason;
                row.enabled = state.usable;
                row.reason = state.reason;
                row.warning = state.warning;
                row.toggle = [this, name, i](bool use) {
                    const ItemCheck *c =
                        i < static_cast<int>(version_check_.mods.size()) ? &version_check_.mods[static_cast<std::size_t>(i)] : nullptr;
                    const GameVersion &now = versions_.list[static_cast<std::size_t>(version_editing_)];
                    const std::string update = update_shown(now.update, now.update_label);
                    std::string note;
                    // (One that does not fit is faded and refused before this: item_state.)
                    if (use && c != nullptr && c->fit != Fit::yes && !c->detected)
                    {
                        if (!mark_works_with(name, now.update))
                            return false;
                        note = fill(tr("Saved. {0} is now marked as working with {1}."), {name, update});
                    }
                    return edit_version(
                        [&](GameVersion &v, std::vector<GameVersion> &) {
                            if (!v.own_mods)
                            {
                                v.own_mods = true;
                                v.mods.clear();
                                for (std::size_t m = 0; m < versions_.mods.size() && m < version_check_.mods.size(); ++m)
                                    if (version_check_.mods[m].used)
                                        v.mods.push_back(versions_.mods[m]);
                            }
                            v.mods.erase(std::remove(v.mods.begin(), v.mods.end(), name), v.mods.end());
                            if (use)
                                v.mods.push_back(name);
                            return true;
                        },
                        note);
                };
                rows.push_back(std::move(row));
            }
            // Following the game's Mods settings: which of them this version uses, and leaves out.
            model.categories[2].status =
                !version.own_mods && version_check_.mods_left_out > 0 ?
                    fill(tr("Game's Mods settings: {0} used, {1} left out"),
                         {std::to_string(version_check_.mods_used), std::to_string(version_check_.mods_left_out)}) :
                !version.own_mods ? std::string{tr("Game's Mods settings")} :
                                    fill(tr("{0} of {1} on"), {std::to_string(on), std::to_string(versions_.mods.size())});
        }
        if (id == shown)
            model.rows = std::move(rows);
    }
    return model;
}

void Launcher::open_version_edit(int version)
{
    version_editing_ = version;
    remove_armed_ = -1;
    home_tiles_ = services_.home_tiles();
    version_page_.reset(3, 0);
    versions_dialog_.close();
    modal_ = modal_shown_ = Modal::version_edit;
    refresh_version_check();
    page_dirty_ = true;
    message_.clear();
    cue(Cue::open);
}

void Launcher::press_version_edit(Key key)
{
    if (name_edit_.valid())
        return; // the keyboard is open
    if (version_editing_ < 0 || version_editing_ >= static_cast<int>(versions_.list.size()))
    {
        back_to_version_pick();
        return;
    }
    if (key != Key::cross)
    {
        remove_armed_ = -1;
    }
    const std::size_t heard = cues_.size();
    version_cache_ = version_model();
    const PageResult result = version_page_.press(key, version_cache_);
    page_dirty_ = true;
    if (modal_ != Modal::version_edit)
        return; // removed: back in the dialog
    refresh_version_check();
    if (cues_.size() == heard)
        play(result.event == PageEvent::to_bar ? tok::Interaction::none : result.what, result.way);
    if (result.event == PageEvent::leave)
    {
        message_.clear();
        back_to_version_pick();
    }
}

void Launcher::draw_version_edit(Canvas &c, float open)
{
    if (version_editing_ < 0 || version_editing_ >= static_cast<int>(versions_.list.size()))
        return;
    if (page_dirty_ || page_age_ > 0.5f)
    {
        version_cache_ = version_model();
        page_dirty_ = false;
        page_age_ = 0.0f;
    }
    const GameVersion &version = versions_.list[static_cast<std::size_t>(version_editing_)];
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - open) * 24.0f * motion());
    if (painted())
    {
        page::corner_splash(c, 1.0f - version_page_.slide());
        page::header(c, fill(tr("A version of {0}"), {versions_title_}), version.name, &versions_cover_);
    }
    else
    {
    cover(c, versions_cover_, {layout::kMargin, 80.0f, 72.0f, 72.0f}, 12.0f);
    text_shrink(c, fill(tr("A version of {0}"), {versions_title_}), layout::kMargin + 96.0f,
                baseline(78.0f, 32.0f, th().size_small), th().size_small, th().caption, 1200.0f);
    text_shrink(c, version.name, layout::kMargin + 96.0f, baseline(108.0f, 48.0f, th().size_heading), th().size_heading,
                th().title, 1400.0f);
    }
    version_page_.draw(c, layout::kPageArea, version_cache_, modal_ == Modal::version_edit);
    draw_hint_bar(c, version_page_.hints(version_cache_), message_, message_warning_);
    list.pop_transform();
    list.pop_opacity();
}

} // namespace pe::ui
