// EglantinePS5 - The setup guide: the options most players want but would have to know to look
// for, one step at a time. On a new install it is "Set up EglantinePS5"; after an update that adds
// steps, "New options" with those steps alone; Settings > Setup guide shows every step again.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Each step is one card-style page: a plain title, a line or two about the option, and its control
// right there (cards, a switch, a row that opens the keyboard or a list). It keeps the launcher's
// rules: the D-pad only moves the highlight, Cross chooses, one highlight at a time. At the panel's
// foot are Back and Next ("Done" on the last step): Down from the
// control's last row (or Right from any row) goes to Next, Up back to where the focus was. R1 does
// what Next does, Circle goes back a step (on the first it closes), Options closes. The steps shown and their choices are remembered by id
// (Preferences::introduced and shown_choices, setup_choices.hpp), so a later version can add a
// step, or a choice to one, and show that alone (the how-to is above kSetupSteps).
// The guide waits for the menu to be free and never opens over a game's version picker or after a
// game that failed to start; a start for a game from its PS5 tile has no menu at all, so the guide
// shows the next time the launcher opens.

#include "../../../achievements/sharing_queue.h"
#include "pe/ui/launcher.hpp"
#include "pe/ui/layout.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace pe::ui
{

using audio::Cue;
using tok::Interaction;

struct Launcher::SetupStep
{
    std::string id;
    std::string title;
    std::string body; // what the option is, in a line or two
    std::string note; // a smaller line under it (where something comes from); may be empty
    enum class Control : std::uint8_t
    {
        none,  // nothing to set: an information plate
        cards, // CardChooser: Left/Right highlight, Cross chooses
        rows,  // setting rows: Up/Down highlight, Cross acts
        ticks, // a list with check badges (rows' one choice row): Cross switches the highlighted one
    } control = Control::none;
    // cards
    std::vector<std::string> labels;
    std::vector<std::string> details;
    std::vector<std::string> tags;
    std::vector<Icon> icons;
    std::vector<std::string> pictures; // cards: app background ids, for their thumbnails
    std::vector<bool> fresh;           // by choice: added since the player saw the step
    int chosen = -1;
    bool details_below = false; // narrow cards: the highlighted card's detail is a line under them
    std::function<bool(int)> choose;
    // What the highlighted choice looks like (preview.hpp), drawn in the panel; preview_choices: the
    // preview's choice for each card, when their order differs.
    PreviewKind preview = PreviewKind::none;
    std::vector<int> preview_choices;
    // rows
    std::vector<PageRow> rows;
    // none: the plate's value and line
    std::string info_value;
    std::string info_detail;
};

namespace
{

// The panel every step is drawn in, centred over the hint bar's rule.
constexpr float kPanelWidth = 1360.0f;
constexpr float kPanelHeight = 780.0f;
constexpr Rect kPanel{(1920.0f - kPanelWidth) * 0.5f, 140.0f, kPanelWidth, kPanelHeight};
constexpr float kPad = 56.0f;             // inside the panel
constexpr float kCaptionHeight = 40.0f;   // "Set up" and the app's name, and "2 of 8"
constexpr float kTitleHeight = 72.0f;
constexpr float kDot = 10.0f;             // a progress dot
constexpr float kDotWide = 36.0f;         // the step shown: a pill
constexpr float kDotGap = 12.0f;
constexpr float kButtonHeight = 64.0f;    // Back and Next, on the dots' line at the panel's sides
constexpr float kButtonWidth = 240.0f;    // at least
constexpr float kDotsY = kPanel.y + kPanel.h - kPad + kDot * 0.5f - 8.0f;
constexpr float kPreviewHeight = 288.0f;  // a step's preview, where there is room
constexpr float kSlideDistance = 56.0f;   // how far a step slides as another replaces it

// The choices of the steps with no table elsewhere.
struct Choice
{
    const char *id;
    const char *label;  // TR() marked
    const char *detail; // TR() marked
};
constexpr Choice kGlints[] = {{"ring-light", TR("Ring and light"), TR("Turning ring, passing light.")},
                              {"ring", TR("Ring"), TR("Turning ring only.")},
                              {"off", TR("Off"), TR("The plain white ring.")}};
constexpr const char *kPictures[] = {"square", "wide"}; // (home_pictures_row's choices)
constexpr const char *kNameSides[] = {"character", "letters"}; // (home_name_row's)

std::string pick(const std::vector<std::string> &values, int index)
{
    return index >= 0 && index < static_cast<int>(values.size()) ? values[static_cast<std::size_t>(index)] :
                                                                   std::string{"-"};
}

SettingRow as_setting_row(const PageRow &row, float switch_position)
{
    SettingRow out;
    out.label = row.label;
    out.help = row.help;
    out.value = row.value;
    out.kind = row.kind == PageRow::Kind::toggle ? RowKind::toggle :
               row.kind == PageRow::Kind::choice ? RowKind::value :
               row.kind == PageRow::Kind::action ? RowKind::action :
                                                   RowKind::link;
    out.switch_position = switch_position;
    out.changed = false; // a guide step says what is set, not what differs from the default
    out.enabled = row.enabled;
    out.reason = row.reason;
    return out;
}

// How many lines `value` wraps to at `size` in `width` (at most `most`).
int line_count(Canvas &c, std::string_view value, float size, float width, int most)
{
    if (value.empty() || c.fonts.font == nullptr)
        return 0;
    return std::min(most, std::max(1, static_cast<int>(c.fonts.font->wrap(value, text_size(size), width).size())));
}

} // namespace

// ---------------------------------------------------------------- which steps

std::vector<std::string> Launcher::setup_steps(bool unseen) const
{
    std::vector<std::string> out;
    for (const char *id : kSetupSteps)
    {
        const std::string_view step{id};
        // The game language is asked on a new install only (a player who has used the launcher
        // has chosen it, or is happy with it); Settings > Setup guide always has it.
        if (step == "language" && unseen && !prefs_.new_install)
            continue;
        if (step == "video-preset" && services_.video_presets().empty())
            continue;
        // (Asked until it is answered, seen before or not.)
        if (step == "data-folder")
        {
            if (data_folders_.size() == 2)
                out.emplace_back(step);
            continue;
        }
        if (step == "game-files" && (game_places_.size() < 2 || (unseen && !prefs_.new_install)))
            continue;
        if (step == "other-emulator" && (others_.empty() || (unseen && !prefs_.new_install)))
            continue;
        if (step == "home-tiles" && !home_tiles_.available)
            continue;
        // (These come with the drawn menus: who has used the launcher finds them in Settings, the guide does not open for them.)
        if ((step == "look" || step == "home-pictures" || step == "home-name") && unseen && !prefs_.new_install)
            continue;
        if (step == "home-name" && look_style() == nullptr) // (plain letters)
            continue;
        if (step == "home-character" && !character_to_ask())
            continue;
        if (step == "interface-sounds" && tok::kSoundSets.size() < 2)
            continue;
        if (step == "focus-motion" && motion_spec::styles().size() < 2)
            continue;
        if (unseen && !setup_step_unseen(std::string{step}, setup_choice_ids(std::string{step}), prefs_.introduced,
                                         prefs_.shown_choices))
            continue;
        out.emplace_back(step);
    }
    return out;
}

std::vector<std::string> Launcher::setup_choice_ids(const std::string &step) const
{
    std::vector<std::string> ids;
    const auto of = [&](const auto &table) {
        for (const auto &choice : table)
            ids.emplace_back(choice.id);
    };
    if (step == "look")
        ids.emplace_back("classic"); // (what its first version offered: the themes are no news)
    else if (step == "app-background")
        of(tok::kBackgrounds);
    else if (step == "home-music")
        of(tok::kHomeMusic);
    else if (step == "menu-music")
        of(tok::kMenuMusic);
    else if (step == "interface-sounds")
        of(tok::kSoundSets);
    else if (step == "focus-motion")
        of(motion_spec::styles());
    else if (step == "focus-glint")
        of(kGlints);
    else if (step == "home-pictures")
        ids.assign(std::begin(kPictures), std::end(kPictures));
    else if (step == "home-name")
        ids.assign(std::begin(kNameSides), std::end(kNameSides));
    else if (step == "video-preset")
        for (const VideoPreset &preset : services_.video_presets())
        {
            std::string name = preset.name; // ("Low": the English name, in small letters)
            for (char &letter : name)
                letter = letter >= 'A' && letter <= 'Z' ? static_cast<char>(letter - 'A' + 'a') : letter == ' ' ? '-' : letter;
            ids.push_back(std::move(name));
        }
    return ids;
}

Launcher::SetupStep Launcher::setup_step(const std::string &id) const
{
    // The step's functions change the preferences through the launcher (edit_prefs saves them);
    // they are only called from press_setup, never while drawing.
    Launcher *self = const_cast<Launcher *>(this);
    SetupStep step;
    step.id = id;
    const auto toggle_row = [&](const char *label, const char *help, bool on, std::function<bool(bool)> set) {
        PageRow row;
        row.kind = PageRow::Kind::toggle;
        row.label = tr(label);
        row.help = help != nullptr ? tr(help) : "";
        row.on = on;
        row.toggle = std::move(set);
        step.rows.push_back(std::move(row));
    };
    if (folder_step(id, &step))
        return step; // (no choices that could be new)
    if (id == "language")
    {
        step.title = tr("Game language");
        step.body = tr("The language games use when they offer it. A game can have its own in its settings.");
        step.control = SetupStep::Control::rows;
        PageRow row;
        row.kind = PageRow::Kind::choice;
        row.label = tr("Game language");
        row.choices = services_.language_labels();
        row.chosen = std::clamp(prefs_.language, 0, std::max(0, static_cast<int>(row.choices.size()) - 1));
        row.value = pick(row.choices, row.chosen);
        row.help = fill(tr("Region: {0}"), {services_.language_region(prefs_.language)});
        row.choose = [self](int i) { return self->edit_prefs([&](Preferences &p) { p.language = i; }, true); };
        step.rows.push_back(std::move(row));
    }
    else if (id == "look")
    {
        step.title = tr("Theme");
        step.body = tr("The colors of the menus. Each character has a theme.");
        step.note = tr("Settings > Appearance changes it at any time.");
        step.control = SetupStep::Control::cards;
        step.preview = PreviewKind::look;
        for (const LookChoice &each : looks())
        {
            step.labels.emplace_back(tr(each.name));
            step.details.emplace_back(tr(each.summary));
            step.tags.emplace_back(look_for({}, playing_character_) == each.id ? tr("Default") : "");
            step.icons.push_back(Icon::none);
        }
        step.details_below = true;
        step.chosen = look_index();
        step.choose = self->look_row().choose;
    }
    else if (id == "app-background")
    {
        const PageRow row = self->background_row();
        step.title = row.label;
        step.body = tr("The picture behind the menus. It is also set for the PS5 home screen, which may show it later.");
        step.note = tr("Paintings by David Revoy. Settings > Appearance changes it at any time.");
        step.control = SetupStep::Control::cards;
        step.labels = row.choices;
        step.pictures = row.pictures;
        step.chosen = row.chosen;
        step.choose = row.choose;
    }
    else if (id == "home-music" || id == "menu-music")
    {
        PageRow row = self->music_row(id == "home-music" ? MusicRow::home : MusicRow::menu);
        step.title = row.label;
        step.body = tr("Pick any of the app's pieces to play in turn, or one of the others alone. Each plays when you stop on it.");
        step.control = SetupStep::Control::ticks;
        step.rows.push_back(std::move(row));
    }
    else if (id == "background-art")
    {
        step.title = tr("Game art");
        step.body = EDEN_HAS_ART_SERVER ?
                    tr("Wide art of your games behind Home. It is downloaded by itself, once, for the games in your "
                       "library only, and kept on this console.") :
                    tr("Wide art of your games behind Home. Off until you turn it on and add your own SteamGridDB "
                       "API key: then art is downloaded once, for the games in your library only, and kept on this "
                       "console.");
        step.note = EDEN_HAS_ART_SERVER ?
                    tr("This app's server looks your games up; the pictures load from iiDB / SteamGridDB, which sees this "
                       "console's internet address. Your covers folder comes first.") :
                    tr("Source: SteamGridDB, with your own API key; no other site is used. Pictures you put in the covers folder always come first.");
        step.control = SetupStep::Control::rows;
        step.preview = PreviewKind::background_art;
        toggle_row(TR("Download game art"), EDEN_HAS_ART_SERVER ? TR("On by default.") : TR("Off by default."), prefs_.background_art, [self](bool on) {
            return self->edit_prefs([&](Preferences &p) { p.background_art = on; }, true);
        });
        PageRow key;
        key.kind = PageRow::Kind::link;
        key.label = tr("SteamGridDB API key");
        key.help = tr("Needed for downloads. Paste it from your phone: no typing.");
        key.value = prefs_.art_key.empty() ? tr("Not set") : tr("Set"); // the key itself is never shown
        key.open = [self] { self->open_art_key(); };
        if (!EDEN_HAS_ART_SERVER) step.rows.push_back(std::move(key)); // (with it a key goes in Settings, for those who want)
    }
    else if (id == "video-preset")
    {
        step.title = tr("Video preset");
        step.body = tr("How sharp games are drawn, for every game. Low draws them as the game's own console does and suits every "
                       "game; the others are sharper and ask more of the console.");
        step.note = tr("A game can have its own in Game settings > Video, where a preset is recommended for it.");
        step.control = SetupStep::Control::cards;
        step.preview = PreviewKind::video_preset;
        const auto &presets = services_.video_presets();
        const Preferences defaults{};
        const int recommended = video_preset_of(defaults.resolution, defaults.filter, defaults.anti_aliasing,
                                                defaults.anisotropy);
        for (int i = 0; i < static_cast<int>(presets.size()) && i < 4; ++i)
        {
            step.labels.emplace_back(tr(presets[static_cast<std::size_t>(i)].name));
            step.details.push_back(video_preset_detail(i));
            step.icons.push_back(video_preset_icon(i));
            step.tags.emplace_back(i == recommended ? tr("Recommended") : "");
        }
        step.chosen = video_preset_of(prefs_.resolution, prefs_.filter, prefs_.anti_aliasing, prefs_.anisotropy);
        step.choose = [self](int i) {
            const VideoPreset preset = self->services_.video_presets()[static_cast<std::size_t>(i)];
            return self->edit_prefs([&](Preferences &p) {
                p.resolution = preset.resolution;
                p.filter = preset.filter;
                p.anti_aliasing = preset.anti_aliasing;
                p.anisotropy = preset.anisotropy;
            });
        };
    }
    else if (id == "frame-generation") frames_step(&step);
    else if (id == "home-tiles")
    {
        step.title = tr("PS5 home screen tiles");
        step.body = tr("A tile on the PS5 home screen for each of your games, to start it straight from there. "
                       "New games get one too.");
        step.note = tr("For one game alone: R2 on it in Home or the Library.");
        step.control = SetupStep::Control::rows;
        toggle_row(TR("A tile for every game"), TR("Turning it off takes away the tiles it made."), home_tiles_.all,
                   [self](bool) {
                       self->toggle_home_tiles();
                       return true;
                   });
    }
    else if (id == "interface-sounds")
    {
        step.title = tr("Interface sounds");
        step.body = tr("The sounds this menu makes as you move and choose. Each set plays as you choose it.");
        step.note = tr("Their volume is in Settings > Audio > Menu sounds.");
        step.control = SetupStep::Control::cards;
        for (std::size_t i = 0; i < tok::kSoundSets.size(); ++i)
        {
            step.labels.emplace_back(tr(tok::kSoundSets[i].name));
            step.details.emplace_back(tr(tok::kSoundSets[i].summary));
            step.tags.emplace_back(i == 0 ? tr("Default") : "");
            step.icons.push_back(Icon::none);
        }
        step.chosen = static_cast<int>(tok::sound_set_index(prefs_.interface_sounds));
        step.choose = [self](int i) {
            return self->edit_prefs([&](Preferences &p) {
                p.interface_sounds = tok::kSoundSets[static_cast<std::size_t>(i)].id; // chosen: it stays
            }, true);
        };
    }
    else if (id == "focus-motion")
    {
        step.title = tr("Focus motion");
        step.body = tr("How the highlight moves from item to item. The row below shows the one you are on.");
        step.control = SetupStep::Control::cards;
        step.details_below = true;
        step.preview = PreviewKind::focus_motion;
        const auto styles = motion_spec::styles();
        for (std::size_t i = 0; i < styles.size(); ++i)
        {
            step.labels.emplace_back(tr(styles[i].name));
            step.details.emplace_back(tr(styles[i].summary));
            step.tags.emplace_back(i == static_cast<std::size_t>(motion_spec::default_style()) ? tr("Default") : "");
            step.icons.push_back(Icon::none);
        }
        step.chosen = static_cast<int>(motion_spec::style_index());
        step.choose = [self](int i) {
            return self->edit_prefs([&](Preferences &p) {
                p.focus_motion = motion_spec::styles()[static_cast<std::size_t>(i)].id;
            }, true);
        };
    }
    else if (id == "focus-glint")
    {
        step.title = tr("Focus glint");
        step.body = tr("The frame round the selected game. It shows with the Lift focus motion.");
        step.control = SetupStep::Control::cards;
        step.preview = PreviewKind::focus_glint;
        for (const Choice &choice : kGlints)
        {
            step.labels.emplace_back(tr(choice.label));
            step.details.emplace_back(tr(choice.detail));
            step.tags.emplace_back(step.tags.empty() ? tr("Default") : "");
            step.icons.push_back(Icon::none);
        }
        step.chosen = std::clamp(prefs_.focus_glint, 0, 2);
        step.choose = [self](int i) { return self->edit_prefs([&](Preferences &p) { p.focus_glint = i; }, true); };
    }
    else if (id == "home-pictures")
    {
        // (Asked with nothing chosen beforehand: no tag, no check until the player chooses.)
        const PageRow row = self->home_pictures_row();
        step.title = row.label;
        step.body = tr("Do you want square pictures or a wide banner for the game you are on?");
        step.note = tr("Settings > Appearance changes it at any time.");
        step.control = SetupStep::Control::cards;
        step.preview = row.preview;
        step.labels = row.choices;
        step.details = row.details;
        step.tags.resize(row.choices.size());
        step.icons.resize(row.choices.size(), Icon::none);
        step.chosen = prefs_.home_pictures;
        step.choose = row.choose;
    }
    else if (id == "console-memory")
    {
        step.title = tr("Console memory");
        step.body = tr("Every game is on Auto: it gets the memory it needs, and more when it or its mods need it. "
                       "There is nothing to set.");
        step.note = tr("A game can have a size of its own in Game settings > Console memory.");
        step.control = SetupStep::Control::none;
        step.info_value = tr("Auto");
        step.info_detail = tr("Switch: 4 GB, up to 8 GB when needed. Switch 2: 12 GB.");
    }
    else if (id == "mods-cheats")
    {
        step.title = tr("Mods");
        step.body = tr("Mods can be downloaded for each game, or copied into its folder. This is about the list they are "
                       "downloaded from.");
        step.note = tr("Settings > Mods changes this later.");
        step.control = SetupStep::Control::rows;
        toggle_row(TR("Show mods marked as sensitive"), TR("Mods with content ratings."),
                   services_.show_sensitive_mods(),
                   [self](bool on) { return self->services_.set_show_sensitive_mods(on); });
    }
    else if (id == "logs")
    {
        step.title = tr("Logs");
        step.body = tr("Off for the best performance: no log files are written. Turn them on to report a problem, "
                       "and off again afterwards.");
        step.control = SetupStep::Control::rows;
        toggle_row(TR("Logs"), TR("From the next game."), prefs_.logs,
                   [self](bool on) { return self->edit_prefs([&](Preferences &p) { p.logs = on; }); });
    }
    else if (id == "achievement-sharing") sharing_step(&step);
    // In "New options", a step seen before is here for what was added to it: marked "New".
    if (setup_mode_ == SetupMode::news)
    {
        const std::vector<std::string> now = setup_choice_ids(id);
        const std::vector<std::string> added = new_setup_choices(id, now, prefs_.introduced, prefs_.shown_choices);
        step.fresh.assign(now.size(), false);
        for (std::size_t i = 0; i < now.size(); ++i)
            step.fresh[i] = setup_has(added, now[i]);
        for (std::size_t i = 0; i < step.fresh.size() && i < step.labels.size(); ++i)
            if (step.fresh[i])
            {
                step.tags.resize(step.labels.size());
                step.tags[i] = tr("New");
            }
    }
    return step;
}

// Which folder the games are read from: ours, or one that is there already, used where it is.
void Launcher::game_files_step(SetupStep *step) const
{
    Launcher *self = const_cast<Launcher *>(this);
    step->title = tr("Where are your games?");
    step->body = tr("Use " EDEN_APP_NAME "'s own folder, or one you already have. Nothing is moved or copied.");
    step->note = tr("Any other folder: Settings > Game files.");
    step->control = SetupStep::Control::rows;
    PageRow row;
    row.kind = PageRow::Kind::choice;
    row.label = tr("Game files folder");
    row.help = tr("Keys, firmware, games, updates and mods are read from here.");
    for (const DataFolder &each : game_places_)
        row.choices.push_back(fill(tr("{0} (games: {1})"), {each.path, std::to_string(each.games)}));
    row.chosen = game_place_;
    row.value = game_places_[static_cast<std::size_t>(game_place_)].path;
    row.choose = [self](int i) {
        if (!self->services_.set_files_folder(self->game_places_[static_cast<std::size_t>(i)].path))
            return false;
        self->game_place_ = i;
        return true;
    };
    step->rows.push_back(std::move(row));
}

// What players miss most often: a line each, and the button that does it.
void Launcher::features_step(SetupStep *step) const
{
    step->title = tr("Good to know");
    step->body = tr("Four things that are easy to miss.");
    step->note = tr("How: choose a game in the Library, then press the button on the right.");
    step->control = SetupStep::Control::rows;
    const auto line = [&](const char *label, const char *help, const char *button) {
        PageRow row;
        row.kind = PageRow::Kind::action;
        row.label = tr(label);
        row.help = tr(help);
        row.value = button;
        step->rows.push_back(std::move(row));
    };
    line(TR("Find mods"), TR("New looks, levels and characters for your games."), "L2");
    line(TR("Achievements"), TR("For many games, earned as you play."), tr("Square"));
    line(TR("Versions"), TR("One game, started in different ways: other updates, other mods."), tr("Options"));
    line(TR("PS5 home screen tiles"), TR("Start a game straight from the PS5 home screen."), "R2");
}

// Asked, never on by itself: it costs the console's time, and a game can show errors with it.
void Launcher::frames_step(SetupStep *step) const
{
    auto *self = const_cast<Launcher *>(this);
    step->title = tr("Frame generation");
    step->body = tr("Adds calculated frames between a game's own, so movement looks smoother. The game's speed stays the same, and buttons do not react faster.");
    step->note = tr("If a game runs slower than it should or you see picture errors, try turning it off for that game: Game settings > Video.");
    step->control = SetupStep::Control::rows;
    PageRow row;
    row.kind = PageRow::Kind::toggle;
    row.label = tr("Frame generation");
    row.help = tr("Off by default.");
    row.on = prefs_.frame_gen;
    row.toggle = [self](bool on) { return self->edit_prefs([&](Preferences &p) { p.frame_gen = on; }); };
    step->rows.push_back(std::move(row));
}

// The steps of their own: about folders, when there is something to ask, and what is good to know.
bool Launcher::folder_step(const std::string &id, SetupStep *step) const
{
    if (id == "data-folder" && data_folders_.size() == 2)
        data_folder_step(step);
    else if (id == "other-emulator" && !others_.empty())
        other_emulator_step(step);
    else if (id == "game-files" && !game_places_.empty())
        game_files_step(step);
    else if (id == "features")
        features_step(step);
    else if (id == "home-name")
        name_step(step);
    else if (id == "home-character")
        character_step(step);
    else
        return false;
    return true;
}

// The side of the letters the chosen game's name has on Home.
void Launcher::name_step(SetupStep *step) const
{
    const PageRow row = const_cast<Launcher *>(this)->home_name_row();
    step->title = row.label;
    step->body = row.help;
    step->note = tr("Settings > Appearance changes it at any time.");
    step->control = SetupStep::Control::cards;
    step->preview = row.preview;
    step->labels = row.choices;
    step->details = row.details;
    step->tags = {tr("Default"), ""};
    step->icons.resize(row.choices.size(), Icon::none);
    step->chosen = row.chosen;
    step->choose = row.choose;
}

// The player's character on Home, or the whole width for the games.
void Launcher::character_step(SetupStep *step) const
{
    Launcher *self = const_cast<Launcher *>(this);
    step->title = tr("Character on Home");
    step->body = tr("Your character can stand on Home and move a little. Without it, the row of games has the whole width.");
    step->control = SetupStep::Control::cards;
    step->preview = PreviewKind::home_character;
    const bool own_look = look_style() != nullptr; // (whose Home has them from the start)
    for (const char *label : {TR("Show"), TR("Hide")})
    {
        step->labels.emplace_back(tr(label));
        step->details.emplace_back();
        step->tags.emplace_back(own_look == step->tags.empty() ? tr("Default") : "");
        step->icons.push_back(Icon::none);
    }
    step->chosen = (own_look ? prefs_.home_look_figure : !prefs_.home_figure.empty()) ? 0 : 1;
    step->choose = [self](int i) {
        return self->edit_prefs([&](Preferences &p) {
            if (look_style() != nullptr)
                p.home_look_figure = i == 0;
            else
                p.home_figure = i == 0 ? self->playing_character_ : std::string{};
        }, true);
    };
}

// Two data folders whose names differ in one capital letter: which one is it?
void Launcher::data_folder_step(SetupStep *step) const
{
    Launcher *self = const_cast<Launcher *>(this);
    step->title = tr("Which folder is yours?");
    step->body = tr("There are two on this console. Choose the one to use. The other one stays as it is.");
    step->control = SetupStep::Control::cards;
    for (const DataFolder &each : data_folders_)
    {
        step->labels.push_back(each.path);
        const std::string holds = fill(tr("Games: {0}. With saves: {1}."), {std::to_string(each.games), std::to_string(each.saves)});
        step->details.push_back(each.in_use ? std::string{tr("In use now")} + "  \xC2\xB7  " + holds : holds);
        step->tags.emplace_back();
        step->icons.push_back(Icon::none);
    }
    step->chosen = data_folder_;
    step->choose = [self](int i) {
        if (!self->services_.choose_data_folder(self->data_folders_[static_cast<std::size_t>(i)].path))
            return false;
        self->data_folder_ = i;
        return true;
    };
}

// Another emulator's saves and games, taken over (services.hpp OtherEmulator). Everything shown was read as the guide opened.
void Launcher::other_emulator_step(SetupStep *step) const
{
    Launcher *self = const_cast<Launcher *>(this);
    const OtherEmulator &other = others_[static_cast<std::size_t>(std::clamp(other_chosen_, 0, static_cast<int>(others_.size()) - 1))];
    step->title = tr("Coming from another emulator?");
    step->body = tr("Take your saves and games with you, or start from scratch: then just choose Next.");
    step->control = SetupStep::Control::rows;
    if (others_.size() > 1)
    {
        PageRow row;
        row.kind = PageRow::Kind::choice;
        row.label = tr("Emulator");
        for (const OtherEmulator &each : others_)
            row.choices.push_back(each.name);
        row.chosen = other_chosen_;
        row.value = other.name;
        row.help = other.folder;
        row.choose = [self](int i) {
            self->other_chosen_ = i;
            self->move_armed_ = false;
            return true;
        };
        step->rows.push_back(std::move(row));
    }
    PageRow files;
    files.kind = PageRow::Kind::toggle;
    files.label = tr("Copy your keys and firmware");
    files.on = files_from_ == other.folder;
    files.help = fill(tr("Only what is missing here. They stay in {0} too."), {other.name});
    files.enabled = other.files == OtherEmulator::Files::missing;
    if (!files.enabled)
        files.reason = other.files == OtherEmulator::Files::none ? tr("There are none there.") : tr("You already have them here.");
    files.toggle = [self, folder = other.folder](bool on) {
        const std::string from = on ? folder : std::string{};
        if (!self->services_.set_files_copy_folder(from))
            return false;
        self->files_from_ = from;
        return true;
    };
    step->rows.push_back(std::move(files));
    PageRow saves;
    saves.kind = PageRow::Kind::toggle;
    saves.label = tr("Copy your saves");
    saves.on = copy_from_ == other.folder;
    saves.help = fill(tr("Games with saves: {0}. They stay in {1} too."), {std::to_string(other.saves), other.name});
    saves.enabled = other.saves > 0 && can_copy_saves_;
    if (!saves.enabled)
        saves.reason = other.saves == 0 ? tr("There are no saves there.") : tr("You already have saves here. They are never replaced.");
    saves.toggle = [self, folder = other.folder](bool on) {
        const std::string from = on ? folder : std::string{};
        if (!self->services_.set_save_copy_folder(from))
            return false;
        self->copy_from_ = from;
        return true;
    };
    step->rows.push_back(std::move(saves));
    PageRow games;
    games.kind = PageRow::Kind::action;
    games.label = tr("Move your games here");
    games.value = move_armed_ ? tr("Press again") : std::to_string(other.games);
    games.help = fill(tr("Moved, not copied: {0} will not find them any more."), {other.name});
    games.enabled = other.games > 0;
    games.reason = tr("There are no games there.");
    games.open = [self, folder = other.folder] {
        if (!self->move_armed_)
        {
            self->move_armed_ = true;
            return;
        }
        self->move_armed_ = false;
        std::string message;
        const bool moved = self->services_.move_games(folder, &message);
        self->say(message, !moved);
        self->cue(moved ? Cue::saved : Cue::error);
        if (moved)
            self->needs_restart(); // (the library is read at the start)
        const int chosen = self->other_chosen_;
        const std::vector<OtherEmulator> before = self->others_;
        self->read_other_emulators();
        if (self->others_.size() != before.size()) // (nothing left there: the step stays as it is until the guide closes)
        {
            self->others_ = before;
            self->others_[static_cast<std::size_t>(chosen)].games = 0;
        }
        self->other_chosen_ = chosen;
    };
    step->rows.push_back(std::move(games));
}

// What is sent of achievements (headless/achievements/sharing.h), said before anything is.
void Launcher::sharing_step(SetupStep *step) const
{
    const bool in_use = Eden::Achievements::Sharing::kCanSend && !Eden::Achievements::Sharing::kServer.empty();
    Launcher *self = const_cast<Launcher *>(this);
    ReportServices *const reports = services_.reports();
    step->title = tr("Want to help other players?");
    step->body = std::string{tr(kAnonymousAndFast)} + " " + tr("Your name, account and saves are never sent.");
    step->note = tr("To count each person once, a scrambled form of your internet address is kept. You can turn both off in Settings.");
    step->control = SetupStep::Control::rows;
    PageRow row;
    row.kind = PageRow::Kind::toggle;
    if (reports != nullptr && reports->in_use())
    {
        row.label = tr("Send crash reports");
        row.help = tr(kCrashReportHelp);
        row.on = !reports->answered() || reports->crash_reports(); // (going on with it as it stands is the answer: setup_go)
        row.toggle = [reports](bool on) { return reports->set_crash_reports(on); };
        step->rows.push_back(row);
    }
    row.label = tr("Help confirm achievements");
    row.help = in_use ? tr("Which unconfirmed achievements you earn. After 7 players, one counts as confirmed.") :
                        tr("Not part of this version. Nothing is sent.");
    row.on = prefs_.achievement_sharing;
    row.toggle = [self](bool on) { return self->edit_prefs([&](Preferences &p) { p.achievement_sharing = on; }); };
    step->rows.push_back(std::move(row));
}

// ---------------------------------------------------------------- opening and closing

void Launcher::setup_offer()
{
    if (held_back_ || !setup_waiting_ || modal_ != Modal::none || modal_shown_ != Modal::none || transition_.running ||
        !selected_game_.empty() || intro_ < 0.9f)
        return;
    setup_waiting_ = false;
    open_setup(prefs_.new_install ? SetupMode::first : SetupMode::news);
}

void Launcher::read_other_emulators()
{
    others_ = services_.other_emulators();
    can_copy_saves_ = services_.can_copy_saves();
    copy_from_ = services_.save_copy_folder();
    files_from_ = services_.files_copy_folder();
    game_places_ = services_.game_places();
    game_place_ = 0;
    const std::string saved = services_.saved_files_folder().empty() ? services_.files_folder() : services_.saved_files_folder();
    for (std::size_t i = 0; i < game_places_.size(); ++i)
        if (game_places_[i].path == saved)
            game_place_ = static_cast<int>(i);
    if (!game_places_.empty() && game_places_[static_cast<std::size_t>(game_place_)].path != saved)
        game_places_.clear(); // (a folder of the player's own choice, not among them: not asked)
    other_chosen_ = 0;
    move_armed_ = false;
}

void Launcher::open_setup(SetupMode mode)
{
    if (mode != SetupMode::news)
        read_other_emulators();
    setup_mode_ = mode;
    setup_ids_ = setup_steps(mode != SetupMode::again);
    if (setup_ids_.empty())
        return;
    const std::size_t count = setup_ids_.size();
    setup_index_ = 0;
    setup_leaving_ = -1;
    setup_slide_.running = false;
    setup_dots_.assign(count, tween::Spring{});
    setup_dots_.front().snap(1.0f);
    setup_switches_.clear();
    setup_enter();
    page_bar_focus_ = false;
    open_modal(Modal::setup);
}

void Launcher::setup_enter()
{
    const SetupStep step = setup_step(setup_ids_[static_cast<std::size_t>(setup_index_)]);
    setup_cards_.reset(static_cast<int>(step.labels.size()), step.chosen);
    setup_row_ = 0;
    // (A step with nothing to set: the focus is on Next.)
    setup_button_ = step.control == SetupStep::Control::none ? 1 : -1;
    setup_button_hl_.reset();
    setup_rows_hl_.reset();
    setup_badges_.clear();
    if (step.control == SetupStep::Control::ticks)
    {
        setup_badges_.resize(step.rows.front().ticks.size());
        for (std::size_t i = 0; i < setup_badges_.size(); ++i)
            setup_badges_[i].set(step.rows.front().ticks[i] > 0, false);
    }
    setup_heard_ = -1;
    setup_dwell_ = 0.0f;
    if (setup_list_.transition().open())
        setup_list_.close();
}

void Launcher::setup_go(int to)
{
    // Past "Want to help other players?": what it showed for crash reports is what the player agreed to.
    if (ReportServices *const reports = services_.reports(); to > setup_index_ && setup_ids_[static_cast<std::size_t>(setup_index_)] == "achievement-sharing" &&
                                                             reports != nullptr && reports->in_use() && !reports->answered())
        (void)reports->set_crash_reports(true);
    to = std::clamp(to, 0, static_cast<int>(setup_ids_.size()) - 1);
    if (to == setup_index_)
        return;
    setup_cards_leaving_ = setup_cards_;
    setup_preview_leaving_ = setup_preview_;
    setup_preview_.reset();
    setup_rows_leaving_ = setup_rows_hl_;
    setup_leaving_ = setup_index_;
    setup_forward_ = to > setup_index_;
    setup_index_ = to;
    setup_slide_.start(th().screen_seconds);
    message_.clear();
    home_tiles_armed_ = false;
    move_armed_ = false;
    setup_enter();
}

void Launcher::close_setup()
{
    // Every step of this run counts as shown, whether set or skipped: Settings > Setup guide has them.
    bool added = false;
    for (const std::string &id : setup_ids_)
        added = remember_setup_step(id, setup_choice_ids(id), prefs_.introduced, prefs_.shown_choices) || added;
    if (added)
        save_preferences(true);
    prefs_.new_install = false;
    home_tiles_armed_ = false;
    if (data_folders_.size() == 2)
    {
        // (Not touched: the one in use is the answer.)
        const DataFolder &answer = data_folders_[static_cast<std::size_t>(data_folder_)];
        (void)services_.choose_data_folder(answer.path);
        if (!answer.in_use)
            needs_restart();
        data_folders_.clear();
    }
    if (!copy_from_.empty() || !files_from_.empty() || (!game_places_.empty() && game_places_[static_cast<std::size_t>(game_place_)].path != services_.files_folder()))
        needs_restart();
    close_modal();
    if (setup_mode_ != SetupMode::again)
        say(tr("Settings > Setup guide shows these steps again."));
}

// ---------------------------------------------------------------- the buttons

const char *Launcher::setup_next_label() const
{
    return setup_index_ + 1 >= static_cast<int>(setup_ids_.size()) ? TR("Done") : TR("Next");
}

std::vector<Rect> Launcher::setup_buttons(const Fonts &fonts) const
{
    // (As wide as the longest thing it can say, so that it is the same size on every step.)
    const auto wide = [&](std::initializer_list<const char *> labels) {
        float most = kButtonWidth;
        for (const char *label : labels)
            most = std::max(most, fonts.font->measure(tr(label), text_size(th().size_text)) + 2.0f * tok::kSpace6);
        return std::min(most, 380.0f);
    };
    const float y = kDotsY - kButtonHeight * 0.5f, back = wide({TR("Back")}), next = wide({TR("Next"), TR("Done")});
    return {{kPanel.x + kPad, y, setup_index_ > 0 ? back : 0.0f, kButtonHeight},
            {kPanel.x + kPanel.w - kPad - next, y, next, kButtonHeight}};
}

void Launcher::setup_focus_button(int button)
{
    if (button == setup_button_)
        return;
    const bool cards = !setup_ids_.empty() && setup_step(setup_ids_[static_cast<std::size_t>(setup_index_)]).control == SetupStep::Control::cards;
    FocusHighlight &control = cards ? setup_cards_.highlight() : setup_rows_hl_;
    // One mark: it goes from the control to the button and back.
    if (setup_button_ < 0)
        setup_button_hl_.come_from(control.rect(), control.radius());
    else if (button < 0)
        control.come_from(setup_button_hl_.rect(), setup_button_hl_.radius());
    setup_button_ = button;
    play(Interaction::move);
}

// ---------------------------------------------------------------- input

void Launcher::press_setup(Key key)
{
    // The system keyboard is open for the API key: it has the controller until it closes.
    if (art_key_edit_.valid())
        return;
    const std::size_t heard = cues_.size();
    const SetupStep step = setup_step(setup_ids_[static_cast<std::size_t>(setup_index_)]);
    const int last = static_cast<int>(setup_ids_.size()) - 1;
    // ---- a choice of many, over the step ----
    if (setup_list_.transition().open())
    {
        const PageRow *row = step.rows.empty() ? nullptr : &step.rows[static_cast<std::size_t>(std::clamp(setup_row_, 0, static_cast<int>(step.rows.size()) - 1))];
        switch (key)
        {
        case Key::circle:
            play(setup_list_.close());
            return;
        case Key::up:
        case Key::down:
            play(setup_list_.move(key == Key::down ? 1 : -1));
            return;
        case Key::cross:
        {
            if (row == nullptr)
                return;
            std::vector<DialogRow> rows(row->choices.size());
            for (std::size_t i = 0; i < rows.size(); ++i)
                rows[i].title = row->choices[i];
            const Interaction what = setup_list_.choose(rows);
            if (what != Interaction::select)
                return play(what);
            const int chosen = setup_list_.selected();
            if (chosen != row->chosen && (!row->choose || !row->choose(chosen)))
                return play(Interaction::refuse);
            setup_list_.close();
            play(Interaction::select);
            return;
        }
        default:
            return;
        }
    }
    switch (key)
    {
    case Key::r1:
        if (setup_index_ >= last)
            return close_setup();
        setup_go(setup_index_ + 1);
        return play(Interaction::page);
    case Key::l1:
    case Key::circle:
        if (setup_index_ == 0)
        {
            if (key == Key::circle)
                close_setup();
            return;
        }
        setup_go(setup_index_ - 1);
        return play(key == Key::circle ? Interaction::back : Interaction::page);
    case Key::options:
        return close_setup();
    default:
        break;
    }
    if (setup_button_ >= 0)
    {
        switch (key)
        {
        case Key::left:
            if (setup_index_ > 0)
                setup_focus_button(0);
            return;
        case Key::right:
            return setup_focus_button(1);
        case Key::up:
            if (step.control != SetupStep::Control::none)
                setup_focus_button(-1);
            return;
        case Key::cross:
            setup_button_hl_.press();
            if (setup_button_ == 0)
            {
                setup_go(setup_index_ - 1);
                return play(Interaction::back);
            }
            if (setup_index_ >= last)
                return close_setup();
            setup_go(setup_index_ + 1);
            return play(Interaction::page);
        default:
            return;
        }
    }
    switch (step.control)
    {
    case SetupStep::Control::cards:
    {
        if (key == Key::down)
            return setup_focus_button(1);
        if (key == Key::left || key == Key::right)
            return play(setup_cards_.move(key == Key::right ? 1 : -1));
        if (key != Key::cross)
            return;
        std::vector<Card> cards(step.labels.size());
        for (std::size_t i = 0; i < cards.size(); ++i)
            cards[i].label = step.labels[i];
        const Interaction what = setup_cards_.choose(cards);
        if (what == Interaction::select && setup_cards_.selected() != step.chosen)
        {
            if (!step.choose || !step.choose(setup_cards_.selected()))
            {
                setup_cards_.reset(static_cast<int>(step.labels.size()), step.chosen);
                return play(Interaction::refuse);
            }
        }
        // Chosen in a sound set, "select" is the set's own: its preview.
        return play(what);
    }
    case SetupStep::Control::rows:
    {
        const int count = static_cast<int>(step.rows.size());
        if (key == Key::right || (key == Key::down && setup_row_ >= count - 1))
            return setup_focus_button(1);
        if (key == Key::up || key == Key::down)
        {
            const int next = std::clamp(setup_row_ + (key == Key::down ? 1 : -1), 0, std::max(0, count - 1));
            if (next == setup_row_)
                return;
            setup_row_ = next;
            return play(Interaction::move);
        }
        if (key != Key::cross || count == 0)
            return;
        const PageRow &row = step.rows[static_cast<std::size_t>(std::clamp(setup_row_, 0, count - 1))];
        if (!row.enabled)
            return play(Interaction::refuse);
        if (row.kind == PageRow::Kind::action && !row.open)
            return setup_focus_button(1); // (a line to read: on to the button)
        setup_rows_hl_.press();
        switch (row.kind)
        {
        case PageRow::Kind::toggle:
            if (!row.toggle || !row.toggle(!row.on))
                return play(Interaction::refuse);
            if (cues_.size() == heard)
                play(Interaction::toggle, row.on ? -1 : 1);
            return;
        case PageRow::Kind::link:
        case PageRow::Kind::action:
            if (row.open)
                row.open();
            if (cues_.size() == heard)
                play(Interaction::select);
            return;
        case PageRow::Kind::choice:
            setup_list_.open(static_cast<int>(row.choices.size()), std::max(0, row.chosen));
            return play(Interaction::dialog_open);
        }
        return;
    }
    case SetupStep::Control::ticks:
    {
        const PageRow &row = step.rows.front();
        const int count = static_cast<int>(row.choices.size());
        if (key == Key::right || (key == Key::down && setup_row_ >= count - 1))
            return setup_focus_button(1);
        if (key == Key::up || key == Key::down)
        {
            const int next = std::clamp(setup_row_ + (key == Key::down ? 1 : -1), 0, count - 1);
            if (next == setup_row_)
                return;
            setup_row_ = next;
            setup_dwell_ = 0.0f;
            return play(Interaction::move);
        }
        if (key != Key::cross)
            return;
        if (!row.choose || !row.choose(setup_row_))
            return play(Interaction::refuse);
        const PageRow now = setup_step(setup_ids_[static_cast<std::size_t>(setup_index_)]).rows.front();
        for (std::size_t i = 0; i < setup_badges_.size() && i < now.ticks.size(); ++i)
            setup_badges_[i].set(now.ticks[i] > 0, true);
        setup_heard_ = setup_row_; // what was just switched is what plays
        return play(Interaction::toggle,
                    static_cast<std::size_t>(setup_row_) < now.ticks.size() && now.ticks[static_cast<std::size_t>(setup_row_)] > 0 ? 1 : -1);
    }
    case SetupStep::Control::none:
        return;
    }
}

// ---------------------------------------------------------------- motion

void Launcher::setup_update(float dt)
{
    setup_offer();
    restart_offer();
    crash_question_offer();
    art_question_offer(dt);
    setup_slide_.update(dt);
    setup_cards_.update(dt);
    setup_cards_leaving_.update(dt);
    if (modal_shown_ == Modal::setup)
    {
        setup_preview_.update(dt);
        if (setup_slide_.running)
            setup_preview_leaving_.update(dt);
    }
    setup_rows_hl_.update(dt);
    setup_rows_leaving_.update(dt);
    setup_button_hl_.update(dt);
    setup_list_.update(dt);
    for (CheckBadge &badge : setup_badges_)
        badge.update(dt);
    // A piece rested on is played (Settings does the same in its list).
    if (modal_ == Modal::setup && !setup_badges_.empty() && setup_heard_ != setup_row_ &&
        (setup_dwell_ += dt) >= SettingsPage::kMusicDwell)
        setup_heard_ = setup_row_;
    for (auto &entry : setup_switches_)
        entry.second.update(dt);
    for (std::size_t i = 0; i < setup_dots_.size(); ++i)
    {
        setup_dots_[i].target = static_cast<int>(i) == setup_index_ ? 1.0f : 0.0f;
        if (motion() <= 0.0f)
            setup_dots_[i].snap(setup_dots_[i].target);
        else
            setup_dots_[i].update(dt, th().focus_spring);
    }
}

// ---------------------------------------------------------------- drawing

void Launcher::draw_setup_step(Canvas &c, const Rect &panel, int index, bool focused)
{
    if (index < 0 || index >= static_cast<int>(setup_ids_.size()))
        return;
    const std::string &id = setup_ids_[static_cast<std::size_t>(index)];
    const SetupStep step = setup_step(id);
    const float left = panel.x + kPad;
    const float width = panel.w - 2.0f * kPad;
    float top = panel.y + kPad + kCaptionHeight;

    // ---- the title and its lines ----
    text_shrink(c, step.title, left, baseline(top, kTitleHeight, th().size_display), th().size_display, th().title, width);
    top += kTitleHeight + tok::kSpace2;
    const float body_pitch = std::max(36.0f, text_size(th().size_text) * 1.5f);
    const int body_lines = line_count(c, step.body, th().size_text, width, 3);
    text_block(c, step.body, left, baseline(top, body_pitch, th().size_text), th().size_text, body_pitch, th().copy,
               width, 3, kShrink);
    top += body_pitch * static_cast<float>(body_lines);
    if (!step.note.empty())
    {
        const float note_pitch = std::max(32.0f, text_size(th().size_small) * 1.45f);
        const int note_lines = line_count(c, step.note, th().size_small, width, 2);
        top += tok::kSpace3;
        text_block(c, step.note, left, baseline(top, note_pitch, th().size_small), th().size_small, note_pitch,
                   th().muted, width, 2, kShrink);
        top += note_pitch * static_cast<float>(note_lines);
    }
    top += tok::kSpace6;

    // ---- the control, and what the highlighted choice looks like ----
    const float bottom = kDotsY - kButtonHeight * 0.5f - tok::kSpace4; // (the buttons keep their place under it)
    const bool lit = focused && setup_button_ < 0; // the control has the focus, not the buttons
    const auto preview = [&](const Rect &area, int choice) {
        if (step.preview == PreviewKind::none || area.h < 120.0f)
            return; // (large text: no room left)
        if (choice >= 0 && choice < static_cast<int>(step.preview_choices.size()))
            choice = step.preview_choices[static_cast<std::size_t>(choice)];
        OptionPreview &shown = focused ? setup_preview_ : setup_preview_leaving_;
        if (step.preview == PreviewKind::home_character)
            shown.stander = home_stander();
        shown.draw(c, area, step.preview, choice);
    };
    switch (step.control)
    {
    case SetupStep::Control::cards:
    {
        std::vector<Card> cards(step.labels.size());
        for (std::size_t i = 0; i < cards.size(); ++i)
        {
            cards[i].label = step.labels[i];
            if (!step.details_below && i < step.details.size())
                cards[i].detail = step.details[i];
            if (i < step.icons.size())
                cards[i].icon = step.icons[i];
            if (i < step.tags.size())
                cards[i].tag = step.tags[i];
            if (i < step.pictures.size())
                cards[i].picture = step.pictures[i];
        }
        // Cards without an icon are shorter: the name and its line, centred.
        const bool icons = std::any_of(step.icons.begin(), step.icons.end(), [](Icon icon) { return icon != Icon::none; });
        const float height = !step.pictures.empty() ? tok::kPictureCardHeight :
                             icons                   ? tok::kCardHeight :
                                                       tok::kCardHeight - 56.0f;
        CardChooser &chooser = focused ? setup_cards_ : setup_cards_leaving_;
        chooser.draw(c, {left, top, width, height}, cards, lit);
        top += height;
        if (step.details_below)
        {
            const int shown = focused ? chooser.highlighted() : std::max(0, chooser.selected());
            const std::string &detail = shown >= 0 && shown < static_cast<int>(step.details.size()) ?
                                            step.details[static_cast<std::size_t>(shown)] : std::string{};
            text_shrink(c, detail, left + 4.0f, baseline(top + tok::kSpace4, 40.0f, th().size_text), th().size_text,
                        th().body, width - 8.0f);
            top += tok::kSpace4 + 40.0f;
        }
        top += tok::kSpace6;
        preview({left, top, width, std::min(kPreviewHeight, bottom - top)},
                focused ? chooser.highlighted() : std::max(0, chooser.selected()));
        break;
    }
    case SetupStep::Control::rows:
    {
        std::vector<SettingRow> rows;
        rows.reserve(step.rows.size());
        for (std::size_t i = 0; i < step.rows.size(); ++i)
        {
            const PageRow &row = step.rows[i];
            float position = row.on ? 1.0f : 0.0f;
            if (row.kind == PageRow::Kind::toggle)
            {
                const std::string key = id + "#" + std::to_string(i);
                auto found = setup_switches_.find(key);
                if (found == setup_switches_.end())
                {
                    SwitchState state;
                    state.set(row.on, false);
                    found = setup_switches_.emplace(key, state).first;
                }
                else if (found->second.on() != row.on)
                    found->second.set(row.on);
                position = found->second.position();
            }
            rows.push_back(as_setting_row(row, position));
        }
        const int count = static_cast<int>(rows.size());
        const int row_focus = lit && !setup_list_.shown() ? std::clamp(setup_row_, 0, std::max(0, count - 1)) : -1;
        // A preview takes the right side; the rows keep the rest.
        const float side = step.preview == PreviewKind::none ? 0.0f : 432.0f;
        draw_setting_rows(c, focused ? setup_rows_hl_ : setup_rows_leaving_, left, top,
                          width - (side > 0.0f ? side + tok::kSpace7 : 0.0f), rows, row_focus);
        if (side > 0.0f)
            preview({left + width - side, top, side, std::min(kPreviewHeight, bottom - top)},
                    !step.rows.empty() && step.rows.front().on ? 1 : 0);
        break;
    }
    case SetupStep::Control::ticks:
    {
        const PageRow &row = step.rows.front();
        std::vector<DialogRow> rows(row.choices.size());
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            rows[i].title = row.choices[i];
            rows[i].detail = row.details[i];
            rows[i].tick = row.ticks[i];
            if (i < step.fresh.size() && step.fresh[i])
                rows[i].tag = tr("New");
        }
        // The one sliding away: its ticks as they stand.
        std::vector<CheckBadge> still;
        if (!focused)
        {
            still.resize(rows.size());
            for (std::size_t i = 0; i < still.size(); ++i)
                still[i].set(row.ticks[i] > 0, false);
        }
        const std::span<const CheckBadge> badges = focused ? std::span<const CheckBadge>{setup_badges_} :
                                                             std::span<const CheckBadge>{still};
        draw_tick_rows(c, focused ? setup_rows_hl_ : setup_rows_leaving_, {left, top, width, bottom - top}, rows,
                       lit ? setup_row_ : -1, badges);
        break;
    }
    case SetupStep::Control::none:
    {
        // An information plate: not focusable, so nothing on it looks focused.
        const Rect plate{left, top, width, tok::kRowHeightTwo};
        plate_rest(c, row_plate(), plate);
        const float icon = 40.0f;
        draw_icon(c, Icon::gauge, {plate.x + layout::kRowPad, plate.y + (plate.h - icon) * 0.5f, icon, icon}, th().value,
                  3.0f);
        const float text_left = plate.x + layout::kRowPad + icon + tok::kSpace5;
        const TwoLines lines = two_lines(plate.y, plate.h, th().size_text, th().size_small);
        text_shrink(c, step.info_value, text_left, lines.first, th().size_text, th().title, plate.w - (text_left - plate.x) - layout::kRowPad);
        text_shrink(c, step.info_detail, text_left, lines.second, th().size_small, th().muted,
                    plate.w - (text_left - plate.x) - layout::kRowPad);
        break;
    }
    }
}

void Launcher::draw_setup(Canvas &c, float open)
{
    if (setup_ids_.empty())
        return;
    gfx::DrawList &list = c.list;
    const float rise = tween::cubic_out(open);
    list.push_opacity(open);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - rise) * 32.0f * motion());
    // Over the screen behind, whose own hints and lines must not read through.
    dialog_backdrop(c, 1.0f);
    const Rect panel = kPanel;
    glass(c, panel, tok::kRadiusPanel, th().panel, th().panel_edge, 1.0f);

    // ---- what this is, and how far along ----
    const char *caption = setup_mode_ == SetupMode::first ? TR("Set up " EDEN_APP_NAME) :
                          setup_mode_ == SetupMode::news  ? TR("New options") :
                                                            TR("Setup guide");
    const float caption_baseline = baseline(panel.y + kPad, kCaptionHeight, th().size_small);
    const std::string count = fill(tr("{0} of {1}"), {std::to_string(setup_index_ + 1), std::to_string(setup_ids_.size())});
    // A guide of one step (one new option) has no count and no dots.
    const bool several = setup_ids_.size() > 1;
    const float count_width = several ? text(c, count, panel.x + panel.w - kPad, caption_baseline, th().size_small,
                                             th().muted, Align::right) :
                                        0.0f;
    text_shrink(c, tr(caption), panel.x + kPad, caption_baseline, th().size_small, th().accent_pale,
                panel.w - 2.0f * kPad - count_width - tok::kSpace6);

    // ---- the step, and the one it replaces sliding away ----
    list.push_clip(painted() ? Rect{0.0f, panel.y, 1920.0f, panel.h} : panel); // (the bright stroke starts outside it)
    const bool sliding = setup_slide_.running && setup_leaving_ >= 0;
    const float t = sliding ? setup_slide_.progress() : 1.0f;
    const float e = tween::cubic_out(t);
    const float direction = setup_forward_ ? 1.0f : -1.0f;
    if (sliding)
    {
        list.push_opacity(1.0f - tween::clamp01(e * 1.8f));
        list.push_transform(1.0f, 0.0f, 0.0f, -direction * kSlideDistance * e * motion(), 0.0f);
        draw_setup_step(c, panel, setup_leaving_, false);
        list.pop_transform();
        list.pop_opacity();
        list.push_opacity(tween::clamp01(e * 1.6f - 0.2f)); // (over words the two would be unreadable together)
        list.push_transform(1.0f, 0.0f, 0.0f, direction * kSlideDistance * (1.0f - e) * motion(), 0.0f);
    }
    draw_setup_step(c, panel, setup_index_, true);
    if (sliding)
    {
        list.pop_transform();
        list.pop_opacity();
    }
    list.pop_clip();

    // ---- Back and Next, in their place whatever the step holds ----
    {
        const std::vector<Rect> buttons = setup_buttons(c.fonts);
        const char *const labels[2] = {TR("Back"), setup_next_label()};
        const bool lit = setup_button_ >= 0 && !setup_list_.shown();
        const auto style_of = [](int i) { return i == 1 ? primary_plate() : button_plate(); };
        for (int i = 0; i < 2; ++i)
            if (buttons[static_cast<std::size_t>(i)].w > 0.0f)
                plate_rest(c, style_of(i), buttons[static_cast<std::size_t>(i)]);
        if (lit)
        {
            const Plate style = style_of(setup_button_);
            setup_button_hl_.to(buttons[static_cast<std::size_t>(setup_button_)], style.radius, setup_button_);
            setup_button_hl_.draw_fill(c, style);
        }
        for (int i = 0; i < 2; ++i)
        {
            const Rect &r = buttons[static_cast<std::size_t>(i)];
            if (r.w <= 0.0f)
                continue;
            const OnMark ink(motion_spec::paint_ink(r));
            text_shrink(c, tr(labels[i]), r.x + r.w * 0.5f, baseline(r.y, r.h, th().size_text), th().size_text,
                        i == 1 ? on_main_button(th().title) : th().title, r.w - 2.0f * tok::kSpace4,
                        Align::center);
        }
        if (lit)
            setup_button_hl_.draw_ring(c, style_of(setup_button_));
    }

    // ---- the progress: a dot a step, the one shown a pill ----
    if (several)
    {
        const int n = static_cast<int>(setup_ids_.size());
        float total = 0.0f;
        for (int i = 0; i < n; ++i)
            total += kDot + (kDotWide - kDot) * tween::clamp01(setup_dots_[static_cast<std::size_t>(i)].value) +
                     (i + 1 < n ? kDotGap : 0.0f);
        float x = panel.x + (panel.w - total) * 0.5f;
        const float cy = kDotsY;
        for (int i = 0; i < n; ++i)
        {
            const float lit = tween::clamp01(setup_dots_[static_cast<std::size_t>(i)].value);
            const float w = kDot + (kDotWide - kDot) * lit;
            const Color rest = i < setup_index_ ? th().text.with_alpha(0.55f) : th().text.with_alpha(0.22f);
            list.rounded_rect({x, cy - kDot * 0.5f, w, kDot}, kDot * 0.5f, gfx::mix(rest, painted() ? marks().mark : th().accent, lit));
            x += w + kDotGap;
        }
    }
    list.pop_transform();
    list.pop_opacity();

    // ---- a choice of many over it ----
    if (setup_list_.shown())
    {
        const SetupStep step = setup_step(setup_ids_[static_cast<std::size_t>(setup_index_)]);
        if (!step.rows.empty())
        {
            const PageRow &row = step.rows[static_cast<std::size_t>(std::clamp(setup_row_, 0, static_cast<int>(step.rows.size()) - 1))];
            std::vector<DialogRow> rows(row.choices.size());
            for (std::size_t i = 0; i < rows.size(); ++i)
            {
                rows[i].title = row.choices[i];
                if (static_cast<int>(i) == row.chosen)
                    rows[i].tag = tr("Current");
            }
            static constexpr Hint kListHints[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
            setup_list_.draw(c, row.label, row.help, rows, kListHints);
        }
        return;
    }

    // ---- the hint bar ----
    const SetupStep step = setup_step(setup_ids_[static_cast<std::size_t>(setup_index_)]);
    std::vector<Hint> hints;
    if (setup_button_ >= 0)
    {
        hints.push_back({Pad::cross, TR("Select")});
        if (step.control != SetupStep::Control::none || setup_index_ > 0)
            hints.push_back({Pad::dpad, TR("Move")});
    }
    else switch (step.control)
    {
    case SetupStep::Control::cards:
        hints.push_back({Pad::cross, TR("Choose")});
        hints.push_back({Pad::dpad, TR("Move")});
        break;
    case SetupStep::Control::rows:
        if (!step.rows.empty())
        {
            const PageRow &row = step.rows[static_cast<std::size_t>(std::clamp(setup_row_, 0, static_cast<int>(step.rows.size()) - 1))];
            if (row.kind != PageRow::Kind::action || row.open) // (a line to read has nothing to press)
                hints.push_back({Pad::cross, row.kind == PageRow::Kind::toggle ? TR("Turn on or off") :
                                             row.kind == PageRow::Kind::choice ? TR("Change") :
                                             row.kind == PageRow::Kind::action ? TR("Choose") : TR("Open")});
            hints.push_back({Pad::updown, TR("Move")});
        }
        break;
    case SetupStep::Control::ticks:
        hints.push_back({Pad::cross, TR("Turn on or off")});
        hints.push_back({Pad::updown, TR("Move")});
        break;
    case SetupStep::Control::none:
        break;
    }
    hints.push_back({Pad::circle, setup_index_ == 0 ? TR("Close") : TR("Back")});
    hints.push_back({Pad::r1, setup_next_label()});
    if (setup_index_ > 0)
        hints.push_back({Pad::options, TR("Close")});
    draw_hint_bar(c, hints, message_, message_warning_, open);
}

} // namespace pe::ui
