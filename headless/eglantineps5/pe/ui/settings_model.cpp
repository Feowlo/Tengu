// EglantinePS5 - What Settings and a game's own settings hold: their categories and rows, as the
// settings page (settings_page.hpp) shows them.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../../achievements/sharing_queue.h"
#include "pe/ui/home_layout.hpp"
#include "pe/ui/launcher.hpp"

#include <algorithm>
#include <span>
#include <string>
#include <vector>

namespace pe::ui
{

namespace
{

using Kind = PageRow::Kind;

constexpr const char *kOutputs[] = {"1080p", "1440p", "2160p"};
constexpr const char *kHudSizeNames[] = {TR("Regular"), TR("Medium"), TR("Large")};
constexpr const char *kHudCornerNames[] = {TR("Top left"), TR("Top right"), TR("Bottom left"), TR("Bottom right")};
// The overlay's fields, in the order of hud.h's kHudField* bits.
constexpr const char *kHudFieldNames[] = {TR("Renderer"), TR("FPS"),    TR("Worst frame"), TR("Speed"),     TR("CPU"),
                                          TR("GPU"),      TR("Free memory"), TR("Ping"),   TR("Render size"),
                                          TR("Temperature"), TR("Fan"),    TR("Power")};
constexpr const char *kFrameGenTypeNames[] = {"AMD FSR 3", "Lossless Scaling", "MihawkGen"}; // product names
constexpr int kFrameGenTypeLossless = 1;

std::string percent(int value)
{
    return fill(tr("{0}%"), {std::to_string(value)});
}

std::string pick(const std::vector<std::string> &values, int index)
{
    return index >= 0 && index < static_cast<int>(values.size()) ? values[static_cast<std::size_t>(index)] :
                                                                   std::string{"-"};
}

std::vector<std::string> translated(std::initializer_list<const char *> names)
{
    std::vector<std::string> out;
    for (const char *name : names)
        out.emplace_back(tr(name));
    return out;
}

std::vector<std::string> levels(int from, int to, int step)
{
    std::vector<std::string> out;
    for (int v = from; v <= to; v += step)
        out.push_back(percent(v));
    return out;
}

std::vector<std::string> frame_gen_targets()
{
    std::vector<std::string> out;
    for (const char *hz : {"60", "90", "120"})
        out.push_back(fill(tr("{0} Hz"), {hz}));
    return out;
}

// A category's status from its rows: what one change is, or how many there are.
void status_from(PageCategory &category, const std::vector<PageRow> &rows, const std::string &unchanged)
{
    int changed = 0;
    const PageRow *one = nullptr;
    for (const PageRow &row : rows)
        if (row.changed)
        {
            ++changed;
            one = &row;
        }
    category.changed = changed > 0;
    if (changed == 0)
        category.status = unchanged;
    else if (changed == 1)
        category.status = one->label + ": " + (one->kind == Kind::toggle ? std::string{one->on ? tr("On") : tr("Off")} :
                                                                           one->value);
    else
        category.status = fill(tr("Settings changed: {0}"), {std::to_string(changed)});
}

// The performance presets: what the riskier switches are in each (the others are left alone).
struct SpeedPreset
{
    const char *name;
    const char *detail;
    Icon icon;
    bool fast_gpu, unsafe_cpu, unsafe_dma, reactive_flushing, skip_invalidation;
};
constexpr SpeedPreset kSpeedPresets[] = {
    {TR("Accurate"), TR("What games expect. The default."), Icon::gem, false, false, false, true, false},
    {TR("Balanced"), TR("Faster GPU and CPU emulation."), Icon::gauge, true, true, false, true, false},
    {TR("Fastest"), TR("Every shortcut. Some games break."), Icon::bolt, true, true, true, false, true},
};
int speed_preset_of(bool fast_gpu, bool unsafe_cpu, bool unsafe_dma, bool reactive, bool skip)
{
    for (int i = 0; i < static_cast<int>(std::size(kSpeedPresets)); ++i)
    {
        const SpeedPreset &p = kSpeedPresets[i];
        if (p.fast_gpu == fast_gpu && p.unsafe_cpu == unsafe_cpu && p.unsafe_dma == unsafe_dma &&
            p.reactive_flushing == reactive && p.skip_invalidation == skip)
            return i;
    }
    return -1;
}

} // namespace

bool Launcher::edit_prefs(const std::function<void(Preferences &)> &edit, bool quiet)
{
    const Preferences before = prefs_;
    edit(prefs_);
    if (!save_preferences(quiet))
    {
        prefs_ = before;
        return false;
    }
    settings_changed(before);
    apply_look();
    return true;
}

bool Launcher::edit_game(const std::function<void(GameSettings &)> &edit)
{
    if (games_.empty())
        return false;
    GameSettings next = game_settings_;
    edit(next);
    const bool saved = services_.set_game_settings(games_[static_cast<std::size_t>(library_.selected)].title_id, next);
    if (saved)
        game_settings_ = next;
    say(saved ? tr("Saved for this game. Applies on next launch.") : tr("Could not save. Please try again."), !saved);
    return saved;
}

// ---------------------------------------------------------------- Settings

// Settings > Audio's Home music and Menu music, for Settings and the setup guide.
PageRow Launcher::music_row(MusicRow which)
{
    const bool home = which == MusicRow::home;
    const Preferences defaults{};
    const std::span<const tok::MusicPiece> pieces = home ? std::span<const tok::MusicPiece>{tok::kHomeMusic} :
                                                           std::span<const tok::MusicPiece>{tok::kMenuMusic};
    int Preferences::*const pieces_field = home ? &Preferences::home_pieces : &Preferences::menu_pieces;
    int Preferences::*const field = home ? &Preferences::home_music : &Preferences::menu_music;
    PageRow row;
    row.kind = PageRow::Kind::choice;
    row.label = home ? tr("Home music") : tr("Menu music");
    row.help = home ? fill(tr("Your own: music/home.ogg or home.at9 in {0}, 48 kHz."), {services_.default_files_folder()}) :
                      tr("On every page but Home.");
    for (const tok::MusicPiece &piece : pieces)
    {
        row.choices.emplace_back(tr(piece.name));
        row.details.emplace_back(tr(piece.summary));
    }
    row.music = which;
    const int ticked = prefs_.*pieces_field;
    const int alone = prefs_.*field; // the row on alone, when no piece is ticked
    row.ticks.assign(pieces.size(), 0);
    std::string value;
    for (int i = 0; i < static_cast<int>(pieces.size()); ++i)
    {
        const bool on = i < tok::kMusicPieces ? (ticked >> i) & 1 : ticked == 0 && alone == i;
        row.ticks[static_cast<std::size_t>(i)] = on ? 1 : 0;
        if (on)
            value += (value.empty() ? "" : ", ") + row.choices[static_cast<std::size_t>(i)];
    }
    row.chosen = -1;
    row.value = ticked == defaults.*pieces_field ? std::string{tr("All three")} :
                value.empty()                    ? std::string{tr("Off")} :
                                                   value;
    row.changed = ticked != defaults.*pieces_field;
    const auto put = [this, pieces_field, field](int ticks, int alone_row) {
        return edit_prefs([&](Preferences &p) {
            p.*pieces_field = ticks;
            p.*field = alone_row;
        }, true);
    };
    row.state = ticked | (alone << tok::kMusicPieces);
    row.restore = [put](int state) {
        return put(state & ((1 << tok::kMusicPieces) - 1), state >> tok::kMusicPieces);
    };
    row.choose = [put, ticked, alone](int i) {
        if (i < tok::kMusicPieces)
            return put(ticked ^ (1 << i), 0);
        return put(0, ticked == 0 && alone == i ? 0 : i);
    };
    row.reset = [put, defaults, pieces_field, field] {
        return put(defaults.*pieces_field, defaults.*field);
    };
    return row;
}

// Settings > Appearance > App background (the setup guide shows the same choices).
PageRow Launcher::background_row()
{
    PageRow row;
    row.kind = PageRow::Kind::choice;
    row.label = tr("App background");
    row.help = tr("Behind the menus. It is also set for the PS5 home screen, which may show it later.");
    for (const tok::AppBackground &picture : tok::kBackgrounds)
    {
        row.choices.emplace_back(tr(picture.name));
        row.pictures.emplace_back(picture.id);
    }
    row.cards = true;
    row.chosen = tok::background_index(prefs_.app_background);
    row.value = row.choices[static_cast<std::size_t>(row.chosen)];
    row.changed = row.chosen != 0;
    const auto put = [this](int i) {
        return edit_prefs([&](Preferences &p) { p.app_background = tok::kBackgrounds[static_cast<std::size_t>(i)].id; },
                          true);
    };
    row.choose = put;
    row.reset = [put] { return put(0); };
    return row;
}

PageModel Launcher::settings_model()
{
    PageModel model;
    const Preferences defaults{};
    // ---- row makers ----
    int key = 0;
    const auto toggle = [&](std::vector<PageRow> &rows, const char *label, const char *help, bool Preferences::*field,
                            bool advanced = false) -> PageRow & {
        PageRow row;
        row.kind = Kind::toggle;
        row.key = ++key;
        row.label = tr(label);
        row.help = help != nullptr ? tr(help) : "";
        row.on = prefs_.*field;
        row.changed = prefs_.*field != defaults.*field;
        row.advanced = advanced;
        row.warning = advanced;
        row.toggle = [this, field](bool on) { return edit_prefs([&](Preferences &p) { p.*field = on; }); };
        row.reset = [this, field, defaults] { return edit_prefs([&](Preferences &p) { p.*field = defaults.*field; }); };
        rows.push_back(std::move(row));
        return rows.back();
    };
    const auto choice = [&](std::vector<PageRow> &rows, const char *label, const char *help, int Preferences::*field,
                            std::vector<std::string> choices, bool cards = false) -> PageRow & {
        PageRow row;
        row.kind = Kind::choice;
        row.key = ++key;
        row.label = tr(label);
        row.help = help != nullptr ? tr(help) : "";
        row.chosen = std::clamp(prefs_.*field, 0, static_cast<int>(choices.size()) - 1);
        row.value = pick(choices, row.chosen);
        row.choices = std::move(choices);
        row.cards = cards;
        row.changed = prefs_.*field != defaults.*field;
        row.choose = [this, field](int i) { return edit_prefs([&](Preferences &p) { p.*field = i; }); };
        row.reset = [this, field, defaults] { return edit_prefs([&](Preferences &p) { p.*field = defaults.*field; }); };
        rows.push_back(std::move(row));
        return rows.back();
    };
    const auto link = [&](std::vector<PageRow> &rows, std::string label, std::string help, std::string value,
                          std::function<void()> open) -> PageRow & {
        PageRow row;
        row.kind = Kind::link;
        row.key = ++key;
        row.label = std::move(label);
        row.help = std::move(help);
        row.value = std::move(value);
        row.open = std::move(open);
        rows.push_back(std::move(row));
        return rows.back();
    };

    enum : int
    {
        c_video,
        c_performance,
        c_audio,
        c_controls,
        c_achievements,
        c_appearance,
        c_language,
        c_mods_cheats,
        c_profiles,
        c_setup,
        c_files,
        c_downloads,
        c_nfs,
        c_save_sync,
        c_multiplayer,
        c_home_screen,
        c_updates,
        c_diagnostics,
        c_count,
    };
    const bool frame_gen_built = services_.frame_gen_state() != 0;
    model.categories.resize(c_count);
    const auto category = [&](int id, const char *label, const char *group, const char *about) {
        PageCategory &cat = model.categories[static_cast<std::size_t>(id)];
        cat.label = tr(label);
        cat.group = group != nullptr ? tr(group) : "";
        cat.about = about != nullptr ? tr(about) : "";
    };
    category(c_video, TR("Video"), TR("Play"), TR("How games are drawn and scaled to your TV."));
    model.categories[c_video].tabs = translated({TR("Picture"), TR("Quality"), TR("Overlay")});
    if (frame_gen_built)
        model.categories[c_video].tabs.push_back(tr("Frame generation"));
    category(c_performance, TR("Performance"), nullptr, TR("Faster or more exact, for every game."));
    category(c_audio, TR("Audio"), nullptr, TR("Game sound, and the sounds of this menu."));
    category(c_controls, TR("Controls"), nullptr,
             TR("During a game: Touchpad + L1 ends it, Touchpad + R1 shows the FPS overlay."));
    category(c_achievements, TR("Achievements"), nullptr, TR("Earned by playing. Each game's list is in Achievements."));
    category(c_appearance, TR("Appearance"), TR("Launcher"), TR("How this menu looks, moves and reads."));
    category(c_language, TR("Language"), nullptr, TR("The language games use when they offer it."));
    category(c_mods_cheats, TR("Mods"), nullptr, TR("What the list of mods shows."));
    category(c_profiles, TR("Users"), nullptr, TR("Who is playing. Each user has their own save data."));
    category(c_setup, TR("Setup guide"), nullptr, TR("The options most people want, one step at a time."));
    category(c_files, TR("Game files"), TR("Library & network"), TR("The folder with your keys, firmware and games."));
    category(c_downloads, TR("Downloads"), nullptr, TR("Games on your network, downloaded when you play them."));
    category(c_nfs, TR("NFS shares"), nullptr, TR("Games on a PC or a NAS, played over the network."));
    category(c_save_sync, TR("Save sync"), nullptr, TR("Each user's save data on a server, synced before and after a game."));
    category(c_multiplayer, TR("Multiplayer"), nullptr, TR("Online rooms for Local Wireless play."));
    category(c_home_screen, TR("PS5 home screen"), nullptr, TR("Tiles on the PS5 home screen that start a game."));
    category(c_updates, TR("Updates"), nullptr, TR("New versions of " EDEN_APP_NAME ", for everyone on this console."));
    category(c_diagnostics, TR("Diagnostics"), TR("Advanced"), TR("Setup status and logs for reporting a problem."));

    // Every category's rows are built for its status line; the shown one's are kept.
    const int shown = settings_page_.category();
    const int tab = settings_page_.tab();
    for (int id = 0; id < c_count; ++id)
    {
        std::vector<PageRow> rows;
        std::string unchanged = tr("As set up");
        switch (id)
        {
        case c_video:
        {
            // ---- Picture ----
            std::vector<PageRow> picture;
            const auto &presets = services_.video_presets();
            if (!presets.empty())
            {
                PageRow row;
                row.kind = Kind::choice;
                row.key = ++key;
                row.label = tr("Video preset");
                row.help = tr("Sets resolution, filter, anti-aliasing and texture filtering at once.");
                const int current = video_preset_of(prefs_.resolution, prefs_.filter, prefs_.anti_aliasing, prefs_.anisotropy);
                for (int i = 0; i < static_cast<int>(presets.size()); ++i)
                {
                    row.choices.emplace_back(tr(presets[static_cast<std::size_t>(i)].name));
                    row.details.push_back(video_preset_detail(i));
                    row.icons.push_back(video_preset_icon(i));
                }
                row.cards = presets.size() <= 4;
                row.chosen = current;
                row.value = video_preset_name(current);
                row.choose = [this](int i) {
                    const VideoPreset preset = services_.video_presets()[static_cast<std::size_t>(i)];
                    return edit_prefs([&](Preferences &p) {
                        p.resolution = preset.resolution;
                        p.filter = preset.filter;
                        p.anti_aliasing = preset.anti_aliasing;
                        p.anisotropy = preset.anisotropy;
                    });
                };
                row.changed = current != video_preset_of(defaults.resolution, defaults.filter, defaults.anti_aliasing,
                                                         defaults.anisotropy);
                row.reset = [this, defaults] {
                    return edit_prefs([&](Preferences &p) {
                        p.resolution = defaults.resolution;
                        p.filter = defaults.filter;
                        p.anti_aliasing = defaults.anti_aliasing;
                        p.anisotropy = defaults.anisotropy;
                    });
                };
                picture.push_back(std::move(row));
            }
            choice(picture, TR("Renderer"), TR("Vulkan is faster and recommended."), &Preferences::renderer,
                   {"OpenGL", tr("Vulkan (recommended)")}, true)
                .icons = {Icon::none, Icon::bolt};
            choice(picture, TR("Output resolution"), TR("The size of the picture sent to your TV, menu included."),
                   &Preferences::output, {kOutputs[0], kOutputs[1], kOutputs[2]}, true);
            choice(picture, TR("Resolution"), TR("How sharp games are drawn: higher is sharper and slower."),
                   &Preferences::resolution, services_.resolution_labels());
            choice(picture, TR("Upscaling filter"), TR("How the picture is scaled to the output."), &Preferences::filter,
                   services_.filter_labels());
            {
                PageRow &row = choice(picture, TR("Refresh rate"), TR("A display that cannot show 120 Hz stays at 60 Hz."),
                                      &Preferences::refresh, {hertz(0), hertz(1)}, true);
                row.choose = [this](int i) {
                    const bool saved = edit_prefs([&](Preferences &p) { p.refresh = i; });
                    if (saved && i == 1)
                        say(tr("Saved. A display that cannot show 120 Hz stays at 60 Hz."));
                    return saved;
                };
            }
            // ---- Quality ----
            std::vector<PageRow> quality;
            choice(quality, TR("Anti-aliasing"), TR("Smooths jagged edges."), &Preferences::anti_aliasing,
                   {tr("Off"), "FXAA", "SMAA"}, true);
            choice(quality, TR("Texture filtering"), TR("Sharper textures at an angle."), &Preferences::anisotropy,
                   {tr("Auto"), "2x", "4x", "8x", "16x"});
            {
                PageRow row;
                row.kind = Kind::choice;
                row.key = ++key;
                row.label = tr("FSR sharpness");
                row.help = tr("How much AMD FSR sharpens the picture.");
                row.choices = levels(0, 100, 10);
                row.chosen = std::clamp(prefs_.fsr_sharpness, 0, 100) / 10;
                row.value = pick(row.choices, row.chosen);
                row.changed = prefs_.fsr_sharpness != defaults.fsr_sharpness;
                row.choose = [this](int i) { return edit_prefs([&](Preferences &p) { p.fsr_sharpness = i * 10; }); };
                row.reset = [this, defaults] {
                    return edit_prefs([&](Preferences &p) { p.fsr_sharpness = defaults.fsr_sharpness; });
                };
                quality.push_back(std::move(row));
            }
            toggle(quality, TR("AMD FSR 3.1"), TR("In place of a game's own upscaler, where supported."),
                   &Preferences::amd_fsr31);
            // ---- Overlay ----
            std::vector<PageRow> overlay;
            toggle(overlay, TR("FPS overlay"), TR("Touchpad + R1 shows or hides it during a game."), &Preferences::hud);
            choice(overlay, TR("Overlay size"), nullptr, &Preferences::hud_size,
                   translated({kHudSizeNames[0], kHudSizeNames[1], kHudSizeNames[2]}), true);
            choice(overlay, TR("Overlay corner"), nullptr, &Preferences::hud_corner,
                   translated({kHudCornerNames[0], kHudCornerNames[1], kHudCornerNames[2], kHudCornerNames[3]}), true);
            for (int bit = 0; bit < static_cast<int>(std::size(kHudFieldNames)); ++bit)
            {
                PageRow row;
                row.kind = Kind::toggle;
                row.key = ++key;
                row.label = fill(tr("Show {0}"), {tr(kHudFieldNames[bit])});
                row.on = (prefs_.hud_fields & (1 << bit)) != 0;
                row.changed = row.on != ((defaults.hud_fields & (1 << bit)) != 0);
                row.enabled = prefs_.hud;
                row.reason = tr("Turn on the FPS overlay first.");
                row.toggle = [this, bit](bool on) {
                    return edit_prefs([&](Preferences &p) { p.hud_fields = on ? p.hud_fields | (1 << bit) : p.hud_fields & ~(1 << bit); });
                };
                row.reset = [this, bit, defaults] {
                    return edit_prefs([&](Preferences &p) {
                        p.hud_fields = (p.hud_fields & ~(1 << bit)) | (defaults.hud_fields & (1 << bit));
                    });
                };
                overlay.push_back(std::move(row));
            }
            // ---- Frame generation ----
            std::vector<PageRow> generation;
            if (frame_gen_built)
            {
                const bool locked = frame_gen_locked();
                const std::string why = tr("Needs Lossless.dll from Lossless Scaling in the lossless folder.");
                PageRow &on = toggle(generation, TR("Frame generation"),
                                     TR("Adds generated frames between a game's own, up to the target rate. Vulkan only."),
                                     &Preferences::frame_gen);
                if (locked)
                {
                    on.enabled = false;
                    on.reason = why;
                }
                if (prefs_.frame_gen)
                {
                    PageRow &type = choice(generation, TR("Frame generation type"), nullptr, &Preferences::frame_gen_type,
                                           {kFrameGenTypeNames[0], kFrameGenTypeNames[1], kFrameGenTypeNames[2]}, true);
                    type.details = {tr("Built in."), tr("Needs your own Lossless.dll."), tr("Built in. The default.")};
                    PageRow &target = choice(generation, TR("Target rate"), TR("A game that runs at 60 FPS by itself gets no extra frames at 60 Hz. More than 60 Hz needs a refresh rate of 120 Hz."),
                                             &Preferences::frame_gen_target, frame_gen_targets());
                    if (locked)
                    {
                        target.enabled = false;
                        target.reason = why;
                    }
                }
            }
            for (std::vector<PageRow> *part : {&picture, &quality, &overlay, &generation})
                rows.insert(rows.end(), part->begin(), part->end());
            unchanged = video_preset_name(video_preset_of(prefs_.resolution, prefs_.filter, prefs_.anti_aliasing,
                                                          prefs_.anisotropy));
            if (id == shown)
            {
                std::vector<PageRow> *tabs[] = {&picture, &quality, &overlay, &generation};
                model.rows = *tabs[std::clamp(tab, 0, frame_gen_built ? 3 : 2)];
            }
            {
                // The status: resolution / filter / output / refresh, as Home says it.
                std::string resolution = pick(services_.resolution_labels(), prefs_.resolution);
                resolution = resolution.substr(0, resolution.find(' '));
                PageCategory &cat = model.categories[c_video];
                int changed = 0;
                for (const PageRow &row : rows)
                    changed += row.changed ? 1 : 0;
                cat.changed = changed > 0;
                cat.status = resolution + " / " + pick(services_.filter_labels(), prefs_.filter) + " / " +
                             kOutputs[std::clamp(prefs_.output, 0, 2)] + " / " + hertz(prefs_.refresh);
            }
            continue;
        }
        case c_performance:
        {
            PageRow preset;
            preset.kind = Kind::choice;
            preset.key = ++key;
            preset.label = tr("Performance preset");
            preset.help = tr("Sets the riskier options below at once.");
            const int current = speed_preset_of(prefs_.fast_gpu, prefs_.unsafe_cpu, prefs_.unsafe_dma,
                                                prefs_.reactive_flushing, prefs_.skip_invalidation);
            for (const SpeedPreset &p : kSpeedPresets)
            {
                preset.choices.emplace_back(tr(p.name));
                preset.details.emplace_back(tr(p.detail));
                preset.icons.push_back(p.icon);
            }
            preset.cards = true;
            preset.chosen = current;
            preset.value = current >= 0 ? preset.choices[static_cast<std::size_t>(current)] : std::string{tr("Custom")};
            preset.changed = current != 0;
            preset.choose = [this](int i) {
                const SpeedPreset &p = kSpeedPresets[i];
                return edit_prefs([&](Preferences &prefs) {
                    prefs.fast_gpu = p.fast_gpu;
                    prefs.unsafe_cpu = p.unsafe_cpu;
                    prefs.unsafe_dma = p.unsafe_dma;
                    prefs.reactive_flushing = p.reactive_flushing;
                    prefs.skip_invalidation = p.skip_invalidation;
                });
            };
            preset.reset = [choose = preset.choose] { return choose(0); };
            rows.push_back(std::move(preset));
            toggle(rows, TR("Direct renderer"), TR("Draws on the console's GPU directly: much faster. Next app start."),
                   &Preferences::direct_renderer);
            toggle(rows, TR("Compile ahead"), TR("When a game starts, prepares code it used before: less stutter."),
                   &Preferences::block_list);
            toggle(rows, TR("Asynchronous shaders"), TR("Vulkan: draws effects once ready instead of pausing."),
                   &Preferences::async_shaders);
            toggle(rows, TR("Texture cache"), TR("Converts textures once and keeps them: faster loads."),
                   &Preferences::texture_cache);
            toggle(rows, TR("Dedicated game cores"), TR("A game's last two cores get a CPU core each. Next app start."),
                   &Preferences::guest_cores);
            toggle(rows, TR("Compact shader memory"), TR("Gives back shader compiler memory after loading. Next app start."),
                   &Preferences::heap_scratch);
            toggle(rows, TR("Skip GPU zero writes"), TR("Doesn't clear memory a game never uses. Next app start."),
                   &Preferences::gpu_zero_skip);
            toggle(rows, TR("Give back freed memory"), TR("Memory a game frees goes back to the console. Next app start."),
                   &Preferences::free_hooks);
            toggle(rows, TR("Asset storage"), TR("Keeps textures and models in storage, written once. Next app start."),
                   &Preferences::asset_store);
            toggle(rows, TR("Faster GPU emulation"), TR("Lowest GPU accuracy: graphics can be wrong."),
                   &Preferences::fast_gpu, true);
            toggle(rows, TR("Faster CPU emulation"), TR("Less exact math: a few games misbehave."),
                   &Preferences::unsafe_cpu, true);
            toggle(rows, TR("Faster DMA"), TR("Less exact memory transfers: wrong graphics in a few games."),
                   &Preferences::unsafe_dma, true);
            toggle(rows, TR("Reactive flushing"), TR("Off is faster; some effects break."),
                   &Preferences::reactive_flushing, true);
            toggle(rows, TR("Skip CPU invalidation"), TR("Fewer memory checks: textures can be stale."),
                   &Preferences::skip_invalidation, true);
            unchanged = tr("Accurate");
            break;
        }
        case c_audio:
        {
            PageRow &volume = choice(rows, TR("Game volume"), nullptr, &Preferences::volume, levels(0, 100, 10));
            volume.chosen = std::clamp(prefs_.volume, 0, 100) / 10;
            volume.value = percent(prefs_.volume);
            volume.choose = [this](int i) { return edit_prefs([&](Preferences &p) { p.volume = i * 10; }); };
            toggle(rows, TR("Mute"), TR("Games make no sound. The menu's sounds stay."), &Preferences::mute);
            PageRow &output = choice(rows, TR("Sound output"), TR("From the next game you start."), &Preferences::sound_output,
                                     translated({TR("Automatic"), TR("Stereo"), TR("Surround")}), true);
            output.details = translated({TR("5.1 when the PS5 sends 5.1."), TR("Always stereo."),
                                         TR("5.1 in every game that has it.")});
            PageRow &menu = choice(rows, TR("Menu sounds"), TR("The volume of this menu's sounds."), &Preferences::menu_volume,
                                   levels(0, 100, 10));
            menu.choices.front() = tr("Off");
            menu.chosen = std::clamp(prefs_.menu_volume, 0, 100) / 10;
            menu.value = pick(menu.choices, menu.chosen);
            menu.choose = [this](int i) { return edit_prefs([&](Preferences &p) { p.menu_volume = i * 10; }, true); };
            PageRow row;
            row.kind = Kind::choice;
            row.key = ++key;
            row.label = tr("Interface sounds");
            row.help = tr("Each plays as you choose it.");
            for (const tok::SoundSet &set : tok::kSoundSets)
            {
                row.choices.emplace_back(tr(set.name));
                row.details.emplace_back(tr(set.summary));
            }
            row.cards = true;
            row.chosen = static_cast<int>(tok::sound_set_index(prefs_.interface_sounds));
            row.value = pick(row.choices, row.chosen);
            row.changed = row.chosen != 0;
            row.choose = [this](int i) {
                return edit_prefs([&](Preferences &p) { p.interface_sounds = tok::kSoundSets[static_cast<std::size_t>(i)].id; }, true);
            };
            row.reset = [this] { return edit_prefs([](Preferences &p) { p.interface_sounds.clear(); }, true); };
            rows.push_back(std::move(row));
            // The launcher's music (frontend.cpp, pe/audio/music.hpp): Home's, the menus' and their
            // volume. The frontend follows each change at once, and plays the piece highlighted
            // in either list (SettingsPage::music_preview). Every row is switched with Cross: any of
            // the app's pieces together, every other row alone; all off is silence.
            const auto music = [&](MusicRow which) {
                PageRow row = music_row(which);
                row.key = ++key;
                rows.push_back(std::move(row));
            };
            music(MusicRow::home);
            music(MusicRow::menu);
            PageRow &music_volume = choice(rows, TR("Music volume"), nullptr, &Preferences::music_volume, levels(0, 100, 10));
            music_volume.choices.front() = tr("Off");
            music_volume.chosen = std::clamp(prefs_.music_volume, 0, 100) / 10;
            music_volume.value = pick(music_volume.choices, music_volume.chosen);
            music_volume.choose = [this](int i) { return edit_prefs([&](Preferences &p) { p.music_volume = i * 10; }, true); };
            music_volume.reset = [this, defaults] {
                return edit_prefs([&](Preferences &p) { p.music_volume = defaults.music_volume; }, true);
            };
            // (A row alone is past the pieces: below them nothing is on.)
            const auto silent = [](int ticked, int alone) { return ticked == 0 && alone < tok::kMusicPieces; };
            music_volume.enabled = !silent(prefs_.home_pieces, prefs_.home_music) ||
                                   !silent(prefs_.menu_pieces, prefs_.menu_music);
            music_volume.reason = tr("Choose Home music or Menu music first.");
            unchanged = percent(prefs_.volume);
            break;
        }
        case c_controls:
        {
            toggle(rows, TR("Vibration"), nullptr, &Preferences::vibration);
            PageRow &strength = choice(rows, TR("Vibration strength"), TR("How strong, compared with what the game asks for."),
                                       &Preferences::vibration_strength, {percent(25), percent(50), percent(75), percent(100)},
                                       true);
            strength.chosen = std::clamp(prefs_.vibration_strength / 25 - 1, 0, 3);
            strength.value = percent(prefs_.vibration_strength);
            strength.enabled = prefs_.vibration;
            strength.reason = tr("Turn on vibration first.");
            strength.choose = [this](int i) { return edit_prefs([&](Preferences &p) { p.vibration_strength = (i + 1) * 25; }); };
            PageRow &feel = choice(rows, TR("Vibration feel"),
                                   TR("Faithful: as the game intends. Stronger: boosts weak vibration."),
                                   &Preferences::rumble_feel, {tr("Faithful"), tr("Stronger")}, true);
            feel.enabled = prefs_.vibration;
            feel.reason = tr("Turn on vibration first.");
            // The frontend plays it from the next frame on, so each choice is felt as it is chosen.
            PageRow &menu = choice(rows, TR("Menu vibration"), TR("How this menu feels in your hands. Games have their own setting."),
                                   &Preferences::menu_rumble, translated({TR("Off"), TR("Light"), TR("Normal"), TR("Strong")}), true);
            menu.choose = [this](int i) { return edit_prefs([&](Preferences &p) { p.menu_rumble = i; }, true); };
            menu.reset = [this, defaults] {
                return edit_prefs([&](Preferences &p) { p.menu_rumble = defaults.menu_rumble; }, true);
            };
            PageRow &mapping = link(rows, tr("Button mapping"), tr("Which DualSense button is which game button."),
                                    prefs_.mapping == kDefaultMapping ? tr("As usual") : tr("Changed"),
                                    [this] { open_mapping(false); });
            mapping.changed = prefs_.mapping != kDefaultMapping;
            mapping.reset = [this] { return edit_prefs([](Preferences &p) { p.mapping = kDefaultMapping; }); };
            unchanged = prefs_.vibration ? tr("Vibration on") : tr("Vibration off");
            break;
        }
        case c_achievements:
        {
            toggle(rows, TR("Achievements"), TR("Follow what you earn while you play."), &Preferences::achievements);
            toggle(rows, TR("Pop-up"), TR("A note at the top right of the game when you earn one."),
                   &Preferences::achievement_popup);
            toggle(rows, TR("Pop-up sound"), TR("Uses the menu's sounds and their volume."),
                   &Preferences::achievement_sound);
            toggle(rows, TR("Help confirm achievements"),
                   !Eden::Achievements::Sharing::kCanSend || Eden::Achievements::Sharing::kServer.empty() ?
                       TR("Not part of this version. Nothing is sent.") :
                       TR("Sends which unconfirmed ones you earn, to be counted. No name, account or save."),
                   &Preferences::achievement_sharing);
            unchanged = prefs_.achievements ? tr("On") : tr("Off");
            break;
        }
        case c_appearance:
        {
            if (themes().size() > 1) // (with one theme there is nothing to choose)
            {
                PageRow theme;
                theme.kind = Kind::choice;
                theme.key = ++key;
                theme.label = tr("Theme");
                const std::span<const Theme> all = themes();
                for (const Theme &t : all)
                {
                    theme.choices.emplace_back(t.name);
                    theme.details.emplace_back(tr(t.summary));
                }
                theme.chosen = theme_index();
                theme.value = th().name;
                theme.help = tr(th().summary);
                theme.changed = prefs_.theme != defaults.theme;
                theme.cards = all.size() <= 4;
                theme.choose = [this](int i) {
                    return edit_prefs([&](Preferences &p) {
                        p.theme = themes()[static_cast<std::size_t>(i)].id;
                        p.accent.clear();
                    }, true);
                };
                theme.reset = [this, defaults] {
                    return edit_prefs([&](Preferences &p) {
                        p.theme = defaults.theme;
                        p.accent.clear();
                    }, true);
                };
                rows.push_back(std::move(theme));
            }
            ++key;
            rows.push_back(look_row());
            rows.back().key = key;
            ++key;
            if (look_is_light())
            {
                rows.push_back(darker_row());
                rows.back().key = key;
            }
            {
                PageRow picture = background_row();
                picture.key = ++key;
                if (look_style() != nullptr)
                    picture.help = tr("The menus have the theme's own background. The picture shows with high contrast and on the PS5 home screen.");
                rows.push_back(std::move(picture));
            }
            ++key;
            if (accent_presets().size() > 1 && look_style() == nullptr) // (a theme's highlight has the theme's colour: this is for high contrast)
            {
                PageRow accent;
                accent.kind = Kind::choice;
                accent.key = key;
                accent.label = tr("Accent color");
                accent.help = tr("The color of the highlight in this theme.");
                for (const AccentPreset &a : accent_presets())
                    accent.choices.emplace_back(a.name);
                accent.chosen = accent_index();
                accent.value = pick(accent.choices, accent.chosen);
                accent.changed = !prefs_.accent.empty();
                accent.choose = [this](int i) {
                    return edit_prefs([&](Preferences &p) {
                        p.accent = i == 0 ? std::string{} : std::string{accent_presets()[static_cast<std::size_t>(i)].id};
                    }, true);
                };
                accent.reset = [this] { return edit_prefs([](Preferences &p) { p.accent.clear(); }, true); };
                rows.push_back(std::move(accent));
            }
            home_rows(rows, key);
            // The profile's character on Home, when its figure came with the app. (In a character's look: a switch of its own.)
            if (look_style() == nullptr && !services_.figure_file(playing_character_).empty())
            {
                PageRow row;
                row.kind = Kind::toggle, row.key = ++key;
                row.label = tr("Character on Home");
                row.help = tr("She stands at the right of Home and moves a little.");
                const bool there = !prefs_.home_figure.empty();
                row.on = row.changed = there;
                row.toggle = [this](bool on) { return edit_prefs([&](Preferences &p) { p.home_figure = on ? playing_character_ : std::string{}; }, true); };
                row.reset = [this] { return edit_prefs([](Preferences &p) { p.home_figure.clear(); }, true); };
                rows.push_back(std::move(row));
                PageRow &last = toggle(rows, TR("Last game in the row"),
                                       TR("Off: the row on Home ends before the character. The games stay in the Library."),
                                       &Preferences::home_last_game);
                last.toggle = [this](bool on) { return edit_prefs([&](Preferences &p) { p.home_last_game = on; }, true); };
                last.reset = [this] { return edit_prefs([](Preferences &p) { p.home_last_game = true; }, true); };
                last.enabled = there;
                last.reason = tr("Turn the character on first.");
            }
            else if (look_style() != nullptr)
                look_figure_row(toggle(rows, TR("Character on Home"), TR("Off: the row of games on Home has the whole width."), &Preferences::home_look_figure));
            toggle(rows, TR("Larger text"), TR("Draws the menu's small text larger."), &Preferences::large_text);
            toggle(rows, TR("High contrast"), TR("Solid panels, brighter text and an outlined highlight."),
                   &Preferences::high_contrast);
            toggle(rows, TR("Reduce motion"), TR("No sliding or drifting, here and on the loading screen."),
                   &Preferences::reduce_motion);
            {
                PageRow motion_row;
                motion_row.kind = Kind::choice;
                motion_row.key = ++key;
                motion_row.label = tr("Focus motion");
                motion_row.help = tr("How the highlight moves from item to item.");
                for (const FocusStyleSpec &spec : motion_spec::styles())
                {
                    motion_row.choices.emplace_back(tr(spec.name));
                    motion_row.details.emplace_back(tr(spec.summary));
                }
                motion_row.chosen = static_cast<int>(motion_spec::style_index());
                motion_row.value = tr(motion_spec::style().name);
                motion_row.changed = !prefs_.focus_motion.empty();
                motion_row.choose = [this](int i) {
                    return edit_prefs([&](Preferences &p) { p.focus_motion = motion_spec::styles()[static_cast<std::size_t>(i)].id; }, true);
                };
                motion_row.reset = [this] { return edit_prefs([](Preferences &p) { p.focus_motion.clear(); }, true); };
                rows.push_back(std::move(motion_row));
            }
            {
                // motion.hpp FocusGlint, in its order.
                PageRow &row = choice(rows, TR("Focus glint"), TR("The frame round the selected game. Only with the Lift focus motion."),
                                      &Preferences::focus_glint,
                                      translated({TR("Ring and light"), TR("Ring"), TR("Off")}), true);
                row.preview = PreviewKind::focus_glint;
                row.details = translated({TR("Turning ring, passing light."), TR("Turning ring only."),
                                          TR("The plain white ring.")});
            }
            toggle(rows, TR("Download game art"),
                   EDEN_HAS_ART_SERVER ?
                       TR("Art for your games on Home from iiDB / SteamGridDB, once. Your own: covers/<title ID>-card.jpg") :
                       TR("Art for your games on Home from iiDB / SteamGridDB (your key), once. Your own: covers/<title ID>-card.jpg"),
                   &Preferences::background_art);
            {
                PageRow &ask = toggle(rows, TR("Ask which picture to use"), TR("Home asks when several pictures fit a game equally well."),
                                      &Preferences::art_questions);
                ask.enabled = prefs_.background_art;
                ask.reason = tr("Turn on Download game art first.");
            }
            link(rows, tr("SteamGridDB API key"),
                 EDEN_HAS_ART_SERVER ? tr("You don't need one. With your own key, the app asks SteamGridDB directly.") :
                                       tr("Needed for downloads. Paste it from your phone: no typing."),
                 prefs_.art_key.empty() ? tr("Not set") : tr("Set"), [this] { open_art_key(); });
            unchanged = themes().size() > 1 ? std::string{th().name} : std::string{tr(looks()[static_cast<std::size_t>(look_index())].name)};
            break;
        }
        case c_language:
        {
            PageRow &row = choice(rows, TR("Game language"), nullptr, &Preferences::language, services_.language_labels());
            row.help = fill(tr("Region: {0}"), {services_.language_region(prefs_.language)});
            unchanged = pick(services_.language_labels(), prefs_.language);
            break;
        }
        case c_mods_cheats:
        {
            const auto shown_switch = [&](const char *label, const char *help, bool on, std::function<bool(bool)> set) {
                PageRow row;
                row.kind = Kind::toggle;
                row.key = ++key;
                row.label = tr(label);
                row.help = tr(help);
                row.on = on;
                row.changed = on;
                row.toggle = set;
                row.reset = [set] { return set(false); };
                rows.push_back(std::move(row));
            };
            shown_switch(TR("Show mods marked as sensitive"), TR("GameBanana's content ratings. Off: not listed."),
                         services_.show_sensitive_mods(),
                         [this](bool on) { return services_.set_show_sensitive_mods(on); });
            shown_switch(TR("Compress new mods"), TR("Mods you download here take less room."), services_.compress_new_mods(),
                         [this](bool on) { return services_.set_compress_new_mods(on); });
            break;
        }
        case c_profiles:
            link(rows, tr("Users"), tr("Add one, change a name or character, hide or delete one."), playing_,
                 [this] { open_profiles(true); });
            settle_ask(toggle(rows, TR("Ask who's playing when the app starts"), TR("Before this menu opens. For everyone."), &Preferences::ask_player_app));
            settle_ask(toggle(rows, TR("Ask who's playing when a game starts from the PS5 home screen"),
                              TR("Asks before the game opens its save data, whoever plays."), &Preferences::ask_player_tile));
            unchanged = playing_;
            break;
        case c_setup:
        {
            const int steps = static_cast<int>(setup_steps(false).size());
            link(rows, tr("Run the setup guide"), tr("Background art, the video preset, sounds and more."),
                 fill(tr("{0} steps"), {std::to_string(steps)}), [this] { open_setup(SetupMode::again); });
            unchanged = fill(tr("{0} steps"), {std::to_string(steps)});
            break;
        }
        case c_files:
        {
            const std::string folder = services_.files_folder();
            const std::string next = services_.saved_files_folder();
            PageRow &row = link(rows, tr("Game files folder"),
                                !next.empty() && next != folder ? fill(tr("From the next start: {0}"), {next}) :
                                                                  std::string{tr("Keys, firmware and games are read from here.")},
                                folder, [this] { go_to(Screen::files, true); });
            (void)row;
            check_settings(rows, key);
            shrink_rows(rows, key);
            unchanged = folder;
            break;
        }
        case c_downloads:
        {
            int queued = 0;
            for (const Download &download : downloads_)
                queued += download.state != DownloadState::failed ? 1 : 0;
            const std::string sources = !sources_.configured ? std::string{tr("Not set up")} :
                                        sources_.list.size() == 1 ? sources_.list.front().name :
                                        fill(tr("{0} sources"), {std::to_string(sources_.list.size())});
            link(rows, tr("Sources and queue"),
                 fill(tr("{0} downloads queued. FTP server on port {1}."), {std::to_string(queued), std::to_string(sources_.ftp_port)}),
                 sources, [this] { open_sources(); });
            unchanged = sources;
            break;
        }
        case c_nfs:
        {
            const int shares = nfs_shares_.empty() ? 0 : 1 + static_cast<int>(std::count(nfs_shares_.begin(), nfs_shares_.end(), '\n'));
            link(rows, tr("Shares"), tr("Each server's address and exported folder, typed on the keyboard."),
                 shares == 0 ? std::string{tr("None")} : fill(tr("{0} shares"), {std::to_string(shares)}),
                 [this] { edit_nfs(); });
            unchanged = shares == 0 ? std::string{tr("Off")} : fill(tr("{0} shares"), {std::to_string(shares)});
            break;
        }
        case c_save_sync:
        {
            int linked = 0;
            for (const SaveSyncProfile &profile : sync_setup_.profiles)
                linked += profile.linked ? 1 : 0;
            const std::string state = linked == 0 ? std::string{tr("Off")} :
                                      fill(tr("{0} of {1} users"), {std::to_string(linked), std::to_string(sync_setup_.profiles.size())});
            link(rows, tr("Users and servers"), tr("Pair a user with their server by a QR code."), state,
                 [this] { open_sync_setup(); });
            unchanged = state;
            break;
        }
        case c_multiplayer:
        {
            const bool connected = services_.room_status().phase == Eden::Multiplayer::Phase::Connected;
            link(rows, tr("Rooms"), tr("Join a public room or a private one, then choose Local Wireless in the game."),
                 connected ? tr("Connected") : tr("Not in a room"), [this] { open_multiplayer(); });
            unchanged = connected ? tr("Connected") : tr("Off");
            break;
        }
        case c_home_screen:
        {
            PageRow row;
            row.kind = Kind::toggle;
            row.key = ++key;
            row.label = tr("A tile for every game");
            row.help = tr("One game alone: R2 on it in Home or the Library.");
            row.on = home_tiles_.all;
            row.enabled = home_tiles_.available;
            row.reason = tr("Needs ShadowMountPlus.");
            row.toggle = [this](bool) {
                toggle_home_tiles();
                return true;
            };
            rows.push_back(std::move(row));
            unchanged = !home_tiles_.available ? std::string{tr("Not available")} :
                        home_tiles_.all        ? std::string{tr("Every game")} :
                        home_tiles_.tiles > 0  ? fill(tr("{0} games"), {std::to_string(home_tiles_.tiles)}) :
                                                 std::string{tr("Off")};
            break;
        }
        case c_updates:
            unchanged = update_rows(rows, key);
            break;
        case c_diagnostics:
            toggle(rows, TR("Logs"), TR("Off: no log files, for the best performance. On to report a problem."),
                   &Preferences::logs);
            toggle(rows, TR("Detailed logging"), TR("Extra debug messages in a game's logs."), &Preferences::detailed_logging);
            toggle(rows, TR("Write logs at once"), TR("Keeps the last line before a crash; games stutter. Next app start."),
                   &Preferences::immediate_logs, true);
            rows.push_back(report_row(++key));
            crash_report_row(rows, key);
            unchanged = !home_.setup_ready ? tr("Needs attention") : home_.keys_ready ? tr("Ready") : tr("Unencrypted games only");
            model.categories[c_diagnostics].about = services_.setup_details();
            break;
        default:
            break;
        }
        PageCategory &cat = model.categories[static_cast<std::size_t>(id)];
        status_from(cat, rows, unchanged);
        // Link-only categories say what they hold, not "changed".
        if (std::all_of(rows.begin(), rows.end(), [](const PageRow &row) { return (row.kind == Kind::link || row.kind == Kind::action) && !row.reset; }))
            cat.changed = false;
        if (id == shown)
            model.rows = std::move(rows);
    }

    model.reset_category = [this, shown] {
        // Every row of the category back to its default.
        PageModel again = settings_model();
        bool any = false;
        (void)shown;
        for (PageRow &row : again.rows)
            if (row.changed && row.reset)
                any = row.reset() || any;
        return any;
    };
    model.reset_all = [this] { return reset_all_settings(); };
    model.reset_all_label = tr("Reset all settings");
    model.reset_all_detail = tr("Settings go back to defaults. Language, API key, users and games stay.");
    return model;
}

bool Launcher::reset_all_settings()
{
    const Preferences before = prefs_;
    Preferences fresh{};
    // What is the player's own and not a setting stays: their key, the language, the guide's steps.
    fresh.art_key = before.art_key;
    fresh.language = before.language;
    fresh.introduced = before.introduced; // the setup guide's steps stay shown
    fresh.shown_choices = before.shown_choices;
    return edit_prefs([&](Preferences &p) { p = fresh; });
}

// ---------------------------------------------------------------- a game's own settings

PageModel Launcher::game_model()
{
    PageModel model;
    if (games_.empty())
        return model;
    Game &game = games_[static_cast<std::size_t>(library_.selected)];
    const GameSettings &g = game_settings_;
    int key = 0;
    // A setting the game may have of its own: "Uses your setting: X" until it has, then its value.
    const auto own = [&](std::vector<PageRow> &rows, const char *label, int GameSettings::*field,
                         std::vector<std::string> choices, int usual, bool cards = false) -> PageRow & {
        PageRow row;
        row.kind = Kind::choice;
        row.key = ++key;
        row.label = tr(label);
        const std::string usual_name = pick(choices, usual);
        const int value = g.*field;
        row.changed = value >= 0;
        row.value = row.changed ? pick(choices, value) : usual_name;
        row.help = row.changed ? fill(tr("Changed for this game. Your setting: {0}"), {usual_name}) :
                                 fill(tr("Uses your setting: {0}"), {usual_name});
        row.choices.push_back(fill(tr("Use your setting ({0})"), {usual_name}));
        row.choices.insert(row.choices.end(), choices.begin(), choices.end());
        row.chosen = value + 1;
        row.cards = cards && row.choices.size() <= 4;
        row.choose = [this, field](int i) { return edit_game([&](GameSettings &s) { s.*field = i - 1; }); };
        row.reset = [this, field] { return edit_game([&](GameSettings &s) { s.*field = -1; }); };
        rows.push_back(std::move(row));
        return rows.back();
    };
    const auto link = [&](std::vector<PageRow> &rows, std::string label, std::string help, std::string value,
                          std::function<void()> open) -> PageRow & {
        PageRow row;
        row.kind = Kind::link;
        row.key = ++key;
        row.label = std::move(label);
        row.help = std::move(help);
        row.value = std::move(value);
        row.open = std::move(open);
        rows.push_back(std::move(row));
        return rows.back();
    };
    // Cross does it here (no ">"): a copy, a "press again" that asks first.
    const auto action = [&](std::vector<PageRow> &rows, std::string label, std::string help, std::string value,
                          std::function<void()> open) -> PageRow & {
        PageRow row;
        row.kind = Kind::action;
        row.key = ++key;
        row.label = std::move(label);
        row.help = std::move(help);
        row.value = std::move(value);
        row.open = std::move(open);
        rows.push_back(std::move(row));
        return rows.back();
    };
    enum : int
    {
        c_mode,
        c_video,
        c_performance,
        c_audio,
        c_controls,
        c_language,
        c_mods,
        c_versions,
        c_memory,
        c_achievements,
        c_save,
        c_home,
        c_art,
        c_report, // (left out below while there is no site for it)
        c_storage,
        c_delete,
        c_count,
    };
    static_assert(c_art == kGameArtCategory);
    const bool save_data = services_.save_transfer_available();
    const bool deletable = !game.sources.empty() && !game.remote;
    model.categories.resize(c_count);
    const auto category = [&](int id, const char *label, const char *group, const char *about) {
        PageCategory &cat = model.categories[static_cast<std::size_t>(id)];
        cat.label = tr(label);
        cat.group = group != nullptr ? tr(group) : "";
        cat.about = about != nullptr ? tr(about) : "";
    };
    category(c_mode, TR("Console mode"), TR("Play"), TR("Docked draws for a TV, handheld for the Switch's own small screen."));
    category(c_video, TR("Video"), nullptr, TR("This game's own picture. The rest follows Settings."));
    category(c_performance, TR("Performance"), nullptr, TR("This game's own speed options."));
    category(c_audio, TR("Audio"), nullptr, nullptr);
    category(c_controls, TR("Controls"), nullptr, nullptr);
    category(c_language, TR("Language"), nullptr, nullptr);
    category(c_mods, mods_name(), nullptr, TR("Each mod on or off for this game."));
    category(c_versions, TR("Versions"), nullptr, TR("Ways to start this game: an update, its DLC and mods."));
    category(c_memory, TR("Console memory"), nullptr, TR("More memory for heavy mods. No effect on Switch 2 games."));
    category(c_achievements, TR("Achievements"), TR("Library"), TR("What you have earned in this game."));
    category(c_save, TR("Save data"), nullptr, TR("Copy this game's save out, or another one in."));
    category(c_home, TR("PS5 home screen"), nullptr, nullptr);
    category(c_art, TR("Art"), nullptr, TR("Its pictures on Home: SteamGridDB's best, or your own."));
    category(c_report, TR("How it runs"), nullptr, TR("Tell other players how well this game runs."));
    category(c_storage, TR("Storage"), nullptr, TR("How much room this game takes."));
    category(c_delete, TR("Delete"), nullptr, TR("Removes the game, its updates and DLC. Save data stays."));
    model.categories[c_save].enabled = save_data;
    model.categories[c_home].enabled = home_tiles_.available;
    model.categories[c_delete].enabled = deletable;
    model.categories[c_delete].warning = true;

    const int shown = game_page_.category() + (!game_reports_ && game_page_.category() >= c_report ? 1 : 0);
    const std::string follows = tr("Follows Settings");
    for (int id = 0; id < c_count; ++id)
    {
        std::vector<PageRow> rows;
        std::string unchanged = follows;
        switch (id)
        {
        case c_mode:
        {
            PageRow row;
            row.kind = Kind::choice;
            row.key = ++key;
            row.label = tr("Console mode");
            row.choices = translated({TR("Docked"), TR("Handheld")});
            row.details = translated({TR("For your TV. Sharper."), TR("Lighter. Some games run faster.")});
            row.icons = {Icon::tv, Icon::handheld};
            row.cards = true;
            row.chosen = game_docked_ ? 0 : 1;
            row.value = pick(row.choices, row.chosen);
            row.choose = [this, title = game.title_id](int i) {
                const bool docked = i == 0;
                const bool saved = services_.set_docked(title, docked);
                if (saved)
                    selected_docked_ = game_docked_ = docked;
                say(saved ? tr("Saved for this game. Applies on next launch.") : tr("Could not save. Please try again."), !saved);
                return saved;
            };
            rows.push_back(std::move(row));
            unchanged = game_docked_ ? tr("Docked") : tr("Handheld");
            break;
        }
        case c_video:
        {
            const auto &presets = services_.video_presets();
            if (!presets.empty())
            {
                PageRow row;
                row.kind = Kind::choice;
                row.key = ++key;
                row.label = tr("Video preset");
                const std::string usual = game_preset_label(true);
                const int current = game_video_preset();
                row.changed = current != -2;
                row.value = row.changed ? video_preset_name(current) : usual;
                row.help = row.changed ? fill(tr("Changed for this game. Your setting: {0}"), {usual}) :
                                         fill(tr("Uses your setting: {0}"), {usual});
                row.choices.push_back(fill(tr("Use your setting ({0})"), {usual}));
                row.details.push_back(tr("Follows Settings"));
                for (int i = 0; i < static_cast<int>(presets.size()); ++i)
                {
                    row.choices.emplace_back(tr(presets[static_cast<std::size_t>(i)].name));
                    row.details.push_back(video_preset_detail(i));
                }
                row.chosen = current == -2 ? 0 : current + 1;
                row.choose = [this](int i) {
                    return edit_game([&](GameSettings &s) {
                        if (i == 0)
                            s.resolution = s.filter = s.anti_aliasing = s.anisotropy = -1;
                        else
                        {
                            const VideoPreset &preset = services_.video_presets()[static_cast<std::size_t>(i - 1)];
                            s.resolution = preset.resolution;
                            s.filter = preset.filter;
                            s.anti_aliasing = preset.anti_aliasing;
                            s.anisotropy = preset.anisotropy;
                        }
                    });
                };
                row.reset = [choose = row.choose] { return choose(0); };
                rows.push_back(std::move(row));
            }
            own(rows, TR("Renderer"), &GameSettings::renderer, {"OpenGL", "Vulkan"}, prefs_.renderer, true);
            own(rows, TR("Resolution"), &GameSettings::resolution, services_.resolution_labels(), prefs_.resolution);
            own(rows, TR("Upscaling filter"), &GameSettings::filter, services_.filter_labels(), prefs_.filter);
            own(rows, TR("Anti-aliasing"), &GameSettings::anti_aliasing, {tr("Off"), "FXAA", "SMAA"}, prefs_.anti_aliasing, true);
            own(rows, TR("Texture filtering"), &GameSettings::anisotropy, {tr("Auto"), "2x", "4x", "8x", "16x"}, prefs_.anisotropy);
            own(rows, TR("Refresh rate"), &GameSettings::refresh, {hertz(0), hertz(1)}, prefs_.refresh, true);
            own(rows, TR("FPS overlay"), &GameSettings::hud, {tr("Off"), tr("On")}, prefs_.hud ? 1 : 0, true);
            if (services_.frame_gen_state() != 0)
            {
                const int type = g.frame_gen_type >= 0 ? g.frame_gen_type : prefs_.frame_gen_type;
                const bool locked = services_.frame_gen_state() == 1 && type == kFrameGenTypeLossless;
                PageRow &fg = own(rows, TR("Frame generation"), &GameSettings::frame_gen, {tr("Off"), tr("On")},
                                  prefs_.frame_gen ? 1 : 0, true);
                own(rows, TR("Frame generation type"), &GameSettings::frame_gen_type,
                    {kFrameGenTypeNames[0], kFrameGenTypeNames[1], kFrameGenTypeNames[2]}, prefs_.frame_gen_type, false);
                PageRow &target = own(rows, TR("Target rate"), &GameSettings::frame_gen_target, frame_gen_targets(),
                                      prefs_.frame_gen_target);
                // (A game that makes 60 by itself: nothing to add at 60 Hz, and at 120 Hz no target of 60.)
                const bool at_60 = services_.video_recommendation(game.title_id).at_60;
                if (const int hz = g.refresh >= 0 ? g.refresh : prefs_.refresh; at_60 && hz == 0)
                    for (PageRow *row : {&fg, &target})
                    {
                        row->enabled = false;
                        row->value = tr("Off");
                        row->reason = tr("This game runs at 60 FPS by itself. Extra frames would need a refresh rate of 120 Hz.");
                    }
                if (locked)
                    for (PageRow *row : {&fg, &target})
                    {
                        row->enabled = false;
                        row->reason = tr("Needs Lossless.dll from Lossless Scaling in the lossless folder.");
                    }
            }
            break;
        }
        case c_performance:
        {
            static constexpr const char *kNames[] = {TR("Compile ahead"),        TR("Asynchronous shaders"),
                                                     TR("Faster GPU emulation"), TR("Faster CPU emulation"),
                                                     TR("Faster DMA"),           TR("Reactive flushing"),
                                                     TR("Skip CPU invalidation")};
            const bool usual[] = {prefs_.block_list, prefs_.async_shaders, prefs_.fast_gpu, prefs_.unsafe_cpu,
                                  prefs_.unsafe_dma, prefs_.reactive_flushing, prefs_.skip_invalidation};
            for (int i = 0; i < 7; ++i)
            {
                PageRow row;
                row.kind = Kind::choice;
                row.key = ++key;
                row.label = tr(kNames[i]);
                const std::string usual_name = usual[i] ? tr("On") : tr("Off");
                const int value = g.performance[static_cast<std::size_t>(i)];
                row.changed = value >= 0;
                row.value = row.changed ? (value != 0 ? tr("On") : tr("Off")) : usual_name;
                row.help = row.changed ? fill(tr("Changed for this game. Your setting: {0}"), {usual_name}) :
                                         fill(tr("Uses your setting: {0}"), {usual_name});
                row.choices = {fill(tr("Use your setting ({0})"), {usual_name}), tr("Off"), tr("On")};
                row.cards = true;
                row.chosen = value + 1;
                row.advanced = i >= 2;
                row.warning = i >= 2;
                row.choose = [this, i](int c) { return edit_game([&](GameSettings &s) { s.performance[static_cast<std::size_t>(i)] = c - 1; }); };
                row.reset = [this, i] { return edit_game([&](GameSettings &s) { s.performance[static_cast<std::size_t>(i)] = -1; }); };
                rows.push_back(std::move(row));
            }
            break;
        }
        case c_audio:
        {
            PageRow &volume = own(rows, TR("Game volume"), &GameSettings::volume, levels(0, 100, 10), prefs_.volume / 10);
            volume.chosen = g.volume < 0 ? 0 : g.volume / 10 + 1;
            volume.value = percent(g.volume >= 0 ? g.volume : prefs_.volume);
            volume.choose = [this](int i) { return edit_game([&](GameSettings &s) { s.volume = i == 0 ? -1 : (i - 1) * 10; }); };
            own(rows, TR("Mute"), &GameSettings::mute, {tr("Off"), tr("On")}, prefs_.mute ? 1 : 0, true);
            break;
        }
        case c_controls:
        {
            own(rows, TR("Vibration"), &GameSettings::vibration, {tr("Off"), tr("On")}, prefs_.vibration ? 1 : 0, true);
            PageRow &mapping = link(rows, tr("Button mapping"),
                                    g.own_mapping ? std::string{tr("This game has its own.")} :
                                                    fill(tr("Uses your setting: {0}"), {prefs_.mapping == kDefaultMapping ? tr("As usual") : tr("Changed")}),
                                    g.own_mapping ? tr("This game") : tr("Follows Settings"), [this] {
                                        if (!game_settings_.own_mapping)
                                            edit_game([&](GameSettings &s) {
                                                s.own_mapping = true;
                                                s.mapping = prefs_.mapping;
                                            });
                                        open_mapping(true);
                                    });
            mapping.changed = g.own_mapping;
            mapping.reset = [this] { return edit_game([](GameSettings &s) { s.own_mapping = false; }); };
            PageRow &controller = own(rows, TR("Controller type"), &GameSettings::controller,
                                      translated({TR("Pro Controller"), TR("Handheld"), TR("Dual Joy-Cons"),
                                                  TR("Left Joy-Con"), TR("Right Joy-Con")}),
                                      -1);
            controller.choices.front() = tr("Automatic");
            if (g.controller < 0)
            {
                controller.value = tr("Automatic");
                controller.help = tr("The controller the game asks for. Some games need another.");
            }
            break;
        }
        case c_language:
            own(rows, TR("Language"), &GameSettings::language, services_.language_labels(), prefs_.language);
            break;
        case c_mods:
            unchanged = mods_rows(rows, key, game);
            break;
        case c_report:
            unchanged = report_rows(rows, key, game);
            break;
        case c_storage:
            game_space_rows(rows, key, game);
            unchanged = game.size;
            break;
        case c_versions:
        {
            const int count = static_cast<int>(services_.game_versions(game.file).list.size());
            link(rows, tr("Versions"), tr("Choose, add, edit or remove the ways to start this game."),
                 count < 2 ? std::string{tr("One")} : fill(tr("{0} versions"), {std::to_string(count)}), [this, file = game.file] {
                     versions_back_ = Modal::game;
                     open_versions(file);
                 });
            unchanged = count < 2 ? std::string{tr("One")} : fill(tr("{0} versions"), {std::to_string(count)});
            break;
        }
        case c_memory:
        {
            const auto gigabytes = [](int value) { return fill(tr("{0} GB"), {std::to_string(value)}); };
            PageRow &memory = own(rows, TR("Console memory"), &GameSettings::memory_size,
                                  {gigabytes(4), gigabytes(6), gigabytes(8)}, -1, true);
            const std::string automatic =
                g.memory_auto <= 4 ? std::string{tr("Auto")} :
                fill(g.memory_auto_for_mods ? tr("Auto ({0}, for this game's mods)") : tr("Auto ({0}, needed last time)"),
                     {gigabytes(g.memory_auto)});
            memory.choices.front() = tr("Auto");
            if (g.memory_size < 0)
            {
                memory.value = automatic;
                memory.help = tr("Auto adds memory when the game runs out.");
            }
            else
                memory.help = tr("Changed for this game. Only Auto adds memory when a game runs out.");
            PageRow seed;
            seed.kind = Kind::link;
            seed.key = ++key;
            seed.label = tr("RNG seed");
            seed.help = tr("A fixed seed loads the game the same way each time. Typed on the keyboard.");
            seed.value = g.rng_seed >= 0 ? std::to_string(g.rng_seed) : std::string{tr("Random")};
            seed.changed = g.rng_seed >= 0;
            seed.advanced = true;
            seed.warning = true;
            seed.open = [this] { edit_seed(); };
            seed.reset = [this] { return edit_game([](GameSettings &s) { s.rng_seed = -1; }); };
            rows.push_back(std::move(seed));
            unchanged = automatic;
            break;
        }
        case c_achievements:
        {
            const AchievementSummary *summary = prefs_.achievements ? achievement_summary(game.title_id) : nullptr;
            std::string count = tr("Off");
            if (prefs_.achievements && summary == nullptr)
                count = tr("Reading…");
            else if (summary != nullptr && summary->counts.headline().total == 0)
                count = tr("No list");
            else if (summary != nullptr)
                count = fill(tr("{0} of {1}"), {std::to_string(summary->counts.headline().earned),
                                                std::to_string(summary->counts.headline().total)});
            link(rows, tr("See achievements"), tr("The list, with what you have earned."), count, [this] {
                const Game &shown = games_[static_cast<std::size_t>(library_.selected)];
                open_achievements(shown.title_id, shown.name, shown.cover, Modal::game);
            });
            unchanged = count;
            break;
        }
        case c_save:
        {
            action(rows, tr("Copy the save out"), tr("Into the save-export folder of the game files folder."), {}, [this] {
                std::string result;
                const bool exported = services_.save_export(games_[static_cast<std::size_t>(library_.selected)].title_id, &result);
                say(result, !exported);
                cue(exported ? audio::Cue::saved : audio::Cue::error);
            });
            action(rows, tr("Copy a save in"),
                 import_source_ != SaveSource::none ? std::string{tr("Replaces the save in use; it is backed up first.")} :
                                                      std::string{tr("Put a save in the save-import folder of the game files folder first.")},
                 {}, [this] {
                     std::string result;
                     if (import_source_ != SaveSource::none && !import_armed_)
                     {
                         import_armed_ = true;
                         say(tr("Press again to replace this game's save. The current one is backed up."), true);
                         cue(audio::Cue::notify);
                         return;
                     }
                     import_armed_ = false;
                     const bool imported = services_.save_import(games_[static_cast<std::size_t>(library_.selected)].title_id, &result);
                     say(result, !imported && import_source_ != SaveSource::none);
                     cue(imported ? audio::Cue::saved : import_source_ != SaveSource::none ? audio::Cue::error : audio::Cue::notify);
                 });
            unchanged = save_data ? tr("Copy in or out") : tr("Not in this build");
            break;
        }
        case c_home:
        {
            PageRow row;
            row.kind = Kind::toggle;
            row.key = ++key;
            row.label = tr("Tile on the PS5 home screen");
            row.help = tr("Starts this game from the PS5 home screen.");
            row.on = game_home_;
            row.enabled = home_tiles_.available;
            row.reason = tr("Needs ShadowMountPlus.");
            row.toggle = [this](bool) {
                toggle_home_tile(games_[static_cast<std::size_t>(library_.selected)]);
                cues_.clear();
                game_home_ = services_.home_tile(games_[static_cast<std::size_t>(library_.selected)].file);
                return true;
            };
            rows.push_back(std::move(row));
            unchanged = game_home_ ? tr("On") : tr("Off");
            break;
        }
        case c_art:
        {
            // Its art on Home (background_art.h): SteamGridDB's best by its score, else the player's.
            const GameArt none;
            const GameArt &art = game_art_title_ == game.title_id ? game_art_ : none;
            const std::uint64_t title = game.title_id;
            const auto source_name = [&](const ArtSide &side) -> std::string {
                if (side.iidb)
                    return "iiDB";
                switch (side.source)
                {
                case ArtSide::Source::automatic:
                    return tr("SteamGridDB");
                case ArtSide::Source::chosen:
                    return tr("SteamGridDB, chosen");
                case ArtSide::Source::uploaded:
                    return tr("Your upload");
                case ArtSide::Source::folder:
                    return tr("Covers folder");
                case ArtSide::Source::none:
                    break;
                }
                return tr("None");
            };
            const auto place = [](const ArtSide &side) {
                return fill(tr("{0} of {1}"), {std::to_string(side.pick + 1), std::to_string(std::max(side.picks, side.pick + 1))});
            };
            // An unclear game: which one it is, from SteamGridDB's closest names.
            if (art.game == 0 && !art.choices.empty())
            {
                PageRow row;
                row.kind = Kind::choice;
                row.key = ++key;
                row.label = tr("SteamGridDB game");
                row.help = tr("Several games there have a name like this one. Choose the right one.");
                row.value = tr("Choose one");
                for (const ArtGameChoice &choice : art.choices)
                {
                    row.choices.push_back(choice.name);
                    std::string detail = choice.year > 0 ? std::to_string(choice.year) : std::string{tr("Year not given")};
                    if (choice.verified)
                        detail += std::string{"  ·  "} + tr("Verified");
                    row.details.push_back(std::move(detail));
                }
                row.choices_title = fill(tr("Which game is {0}?"), {game.name});
                row.choose = [this, title, choices = art.choices](int i) {
                    if (i < 0 || i >= static_cast<int>(choices.size()))
                        return false;
                    const bool queued = services_.art_choose_game(title, choices[static_cast<std::size_t>(i)].id);
                    say(queued ? tr("Looking for its art...") : tr("Still working on the last change."), !queued);
                    return queued;
                };
                rows.push_back(std::move(row));
            }
            const char *const kind_labels[2] = {TR("Background"), TR("Card")};
            const char *const another_labels[2] = {TR("Try another background"), TR("Try another card")};
            const char *const keep_labels[2] = {TR("Keep this background"), TR("Keep this card")};
            for (int kind = 0; kind < 2; ++kind)
            {
                const ArtSide &side = art.sides[kind];
                std::string help;
                switch (side.source)
                {
                case ArtSide::Source::folder:
                    help = tr("Your picture in the covers folder. It comes before everything else.");
                    break;
                case ArtSide::Source::uploaded:
                    help = tr("Your upload. Reset to automatic takes it away.");
                    break;
                case ArtSide::Source::chosen:
                    help = side.iidb ? std::string{tr("Kept. The app won't replace it.")} :
                                       fill(tr("Chosen by you ({0}). It stays until you reset."), {place(side)});
                    break;
                case ArtSide::Source::automatic:
                    help = side.iidb   ? std::string{tr("It is automatic now.")} :
                           side.unsure ? std::string{tr("Several pictures would fit equally well. Keep this one, or try another.")} :
                                         fill(tr("The best of {0} on SteamGridDB for {1}."), {std::to_string(std::max(side.picks, 1)), art.game_name});
                    break;
                case ArtSide::Source::none:
                    help = !art.downloads ? std::string{EDEN_HAS_ART_SERVER ? tr("Turn on Download game art, or use your own picture.") :
                                                         tr("Turn on Download game art and add your SteamGridDB key, or use your own.")} :
                           art.game == 0 && !art.choices.empty() ? std::string{tr("Choose the SteamGridDB game first.")} :
                           art.game == 0 ? std::string{tr("SteamGridDB has no game of this name. Use your own picture.")} :
                           kind == 0     ? std::string{tr("SteamGridDB has none that fits, so the card is shown blurred.")} :
                                           std::string{tr("None fits on SteamGridDB: Home shows the cover.")};
                    break;
                }
                // Who made SteamGridDB's picture that is shown.
                if (!side.author.empty() &&
                    (side.source == ArtSide::Source::automatic || side.source == ArtSide::Source::chosen))
                    help += std::string{"  ·  "} + fill(tr("by {0}"), {side.author});
                // Cross opens the own-picture screen: the upload page and the covers folder.
                PageRow &shown = link(rows, tr(kind_labels[kind]), help, source_name(side), [this, kind] { open_art_upload(kind); });
                shown.changed = side.source == ArtSide::Source::chosen || side.source == ArtSide::Source::uploaded;
                PageRow &another = action(rows, tr(another_labels[kind]), tr("The next best on SteamGridDB. It stays until you reset."),
                                          art.busy ? std::string{tr("Working...")} : std::string{},
                                          [this, title, kind] {
                                              const bool queued = services_.art_try_another(title, kind);
                                              if (!queued)
                                              {
                                                  say(tr("Still working on the last change."), true);
                                                  cue(audio::Cue::error);
                                              }
                                          });
                another.enabled = art.downloads && art.game != 0 && side.source != ArtSide::Source::folder;
                another.reason = !art.downloads ? (EDEN_HAS_ART_SERVER ? tr("Needs Download game art (Settings > Appearance).") :
                                                     tr("Needs Download game art and a SteamGridDB key (Settings > Appearance).")) :
                                 art.game == 0  ? tr("It isn't matched with a game on SteamGridDB yet.") :
                                                  tr("Your picture in the covers folder comes first.");
                if (side.unsure && side.source == ArtSide::Source::automatic)
                {
                    action(rows, tr(keep_labels[kind]), tr("Several pictures would have fitted. This keeps the one you see."), {},
                           [this, title, kind] { (void)services_.art_keep(title, kind); });
                }
            }
            const bool own = art.game_chosen || art.sides[0].source == ArtSide::Source::chosen ||
                             art.sides[0].source == ArtSide::Source::uploaded ||
                             art.sides[1].source == ArtSide::Source::chosen || art.sides[1].source == ArtSide::Source::uploaded;
            PageRow &reset = action(rows, tr("Reset to automatic"),
                                    tr("Removes your uploads and choices. Pictures in the covers folder stay."), {},
                                    [this, title] {
                                        const bool queued = services_.art_reset(title);
                                        if (!queued)
                                        {
                                            say(tr("Still working on the last change."), true);
                                            cue(audio::Cue::error);
                                        }
                                    });
            reset.enabled = own;
            reset.reason = tr("It is automatic now.");
            unchanged = art.needs_choice() ? std::string{tr("Needs your choice")} : source_name(art.sides[1]);
            break;
        }
        case c_delete:
        {
            PageRow &row = action(rows, tr("Delete from this console"),
                                tr("It can be downloaded again from its source."), {}, [this] { delete_selected_game(); });
            row.warning = true;
            unchanged = deletable ? std::string{tr("Downloaded game")} : std::string{tr("Not available")};
            break;
        }
        default:
            break;
        }
        PageCategory &cat = model.categories[static_cast<std::size_t>(id)];
        status_from(cat, rows, unchanged);
        if (id == c_mode || id == c_mods || id == c_versions || id == c_achievements || id == c_save || id == c_home || id == c_art ||
            id == c_report || id == c_storage || id == c_delete)
        {
            cat.changed = false;
            cat.status = unchanged;
        }
        if (id == shown)
            model.rows = std::move(rows);
    }
    if (!game_reports_)
        model.categories.erase(model.categories.begin() + c_report);
    model.reset_category = [this] {
        PageModel again = game_model();
        bool any = false;
        for (PageRow &row : again.rows)
            if (row.changed && row.reset)
                any = row.reset() || any;
        return any;
    };
    model.reset_all = [this] {
        return edit_game([](GameSettings &s) {
            const int memory_auto = s.memory_auto;
            const bool for_mods = s.memory_auto_for_mods;
            s = GameSettings{};
            s.memory_auto = memory_auto;
            s.memory_auto_for_mods = for_mods;
        });
    };
    model.reset_all_label = tr("Use Settings for everything");
    model.reset_all_detail = tr("Removes this game's own settings. Its mode, mods and versions stay.");
    return model;
}

} // namespace pe::ui
