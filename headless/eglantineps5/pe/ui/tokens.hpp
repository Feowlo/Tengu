// EglantinePS5 - Design tokens: spacing, radii, durations, easing and the sound of each interaction.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// One place for the numbers every component (components.hpp) is built from, so the same kind of
// element looks, moves and sounds the same on every screen. Colours stay in the theme (theme.hpp):
// these are the launcher's own and do not change with the theme. layout.hpp keeps the screen grid
// (margins, panes); the spacing scale below is the 8 px grid those are made of.

#pragma once

#include "pe/audio/sounds.hpp"
#include "pe/core/strings.hpp"
#include "pe/core/tween.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace pe::ui::tok
{

// ---- spacing: 4 px steps up to 16, then the 8 px grid ----
constexpr float kSpace1 = 4.0f;
constexpr float kSpace2 = 8.0f;
constexpr float kSpace3 = 12.0f;
constexpr float kSpace4 = 16.0f;
constexpr float kSpace5 = 24.0f;
constexpr float kSpace6 = 32.0f;
constexpr float kSpace7 = 40.0f;
constexpr float kSpace8 = 48.0f;
constexpr float kSpace9 = 64.0f;

// ---- sizes ----
constexpr float kRowHeight = 64.0f;        // a one-line row (layout::kRowHeight)
constexpr float kRowHeightTwo = 88.0f;     // a row with a line of help under its label
constexpr float kSettingGap = 7.0f;        // between a settings page's rows, which are lower (setting_row_height)
constexpr float kRowGap = 12.0f;           // between rows: room for the focus ring (3 + 3 px)
constexpr float kCardHeight = 168.0f;      // a choice card
constexpr float kPictureCardHeight = 228.0f; // one with a thumbnail
constexpr float kCardGap = 24.0f;
constexpr float kCategoryHeight = 70.0f;   // a category with its status line
constexpr float kCategoryWidth = 520.0f;   // the category column
constexpr float kSwitchWidth = 60.0f;
constexpr float kSwitchHeight = 32.0f;
constexpr float kChangedDot = 8.0f;        // the "changed from the default" mark
constexpr float kCheckBadge = 34.0f;       // the selected card's check
constexpr float kHintBarY = 982.0f;        // the centre line of the button hints
constexpr float kHintRuleY = 952.0f;       // the line above them

// ---- radii ----
constexpr float kRadiusSmall = 8.0f;   // tags, badges' insets
constexpr float kRadiusControl = 12.0f; // buttons, rows
constexpr float kRadiusCard = 16.0f;   // cards, tiles
constexpr float kRadiusPanel = 20.0f;  // panels, dialogs
// The focus ring sits kRingGap outside its item and is kRingWidth thick; its radius grows by both.
constexpr float kRingGap = 3.0f;
constexpr float kRingWidth = 3.0f;

// ---- durations (seconds) ----
// The focus snap: a fixed short move, a little longer for a long jump (a wrap, a far tile).
constexpr float kSnapShort = 0.12f;
constexpr float kSnapLong = 0.16f;
constexpr float kSnapFar = 600.0f;    // px: a move this long or longer takes kSnapLong
constexpr float kFocusFade = 0.10f;   // an item's own fill fading in and out under the ring
constexpr float kSwitch = 0.16f;      // a switch's knob crossing
constexpr float kCheck = 0.22f;       // a selected card's wash coming in (and a choice showing)
constexpr float kBadgeIn = 0.25f;     // a check badge popping in (CheckBadge) ...
constexpr float kBadgeOut = 0.12f;    // ... and going away
constexpr float kPress = 0.10f;       // the dip of a pressed item
constexpr float kSlide = 0.20f;       // a column sliding away / back (category column)
constexpr float kDialog = 0.18f;      // a dialog rising / falling
constexpr float kScreen = 0.20f;      // a screen replacing another (theme screen_seconds)
constexpr float kFadeQuick = 0.12f;   // text changing in place (a value, a status line)

// ---- easing ----
enum class Ease : std::uint8_t
{
    linear,
    out_cubic,
    out_quart,
    out_quint,
    in_out_cubic,
};
inline float ease(Ease curve, float t)
{
    switch (curve)
    {
    case Ease::out_cubic:
        return tween::cubic_out(t);
    case Ease::out_quart:
        return tween::quart_out(t);
    case Ease::out_quint:
        return tween::quint_out(t);
    case Ease::in_out_cubic:
        return tween::cubic_in_out(t);
    default:
        return tween::clamp01(t);
    }
}
// Which curve each kind of motion uses.
constexpr Ease kEaseSnap = Ease::out_quint;   // focus: decisive start, short soft landing
constexpr Ease kEaseSlide = Ease::out_quart;  // things that travel across the screen
constexpr Ease kEaseSwap = Ease::in_out_cubic; // a screen giving way to another
constexpr Ease kEaseFade = Ease::out_cubic;    // fades, checks, switches

// Home's row sliding to the next game (s; tween::Slide::fly: on its way at once, then an ease-out), and what changes with it.
constexpr float kHomeRowSlide = 0.18f;
// The picture behind Home waits until the row has rested this long, then changes over: it never flickers while the row is
// run through (a held direction steps every 110 ms).
constexpr float kHomeArtWait = 0.14f;
constexpr float kHomeArtFade = 0.30f;

// ---- the focus at rest with FocusRest::breathe (motion.hpp; the default, still, has none of it):
// the ring's brightness breathes very slowly. Reduce motion and high contrast: none of it. ----
constexpr float kRestDelay = 1.2f;         // s after the focus arrives before it starts to breathe
constexpr float kBreathePeriod = 4.8f;     // s for one breath (a cosine: eased both ways)
constexpr float kBreatheRing = 0.22f;      // the ring's brightness dips by this much at the breath's low

// ---- the focus glint (motion.hpp, FocusGlint; Lift's "moment", Settings > Appearance > Focus
// glint): the focused game's art (Home's card, a tile) has a ring a few px outside it whose gradient
// turns slowly, growing out and fading in as the focus arrives, and (Ring and light) a soft band of
// light that crosses it every 7 s. Ported from two MIT-licensed PS5 recreations
// (THIRD_PARTY_NOTICES.md); the numbers are theirs. Reduce motion: the ring at rest. ----
// davidkgriggs/PS5ish, Constants.xaml AnimatedCoverBrush: a 3 px ring whose LinearGradientBrush
// (0,0 -> 1,1 of its box; #802a3039 at 0, #a2899d at 0.8, #dbbda1 at 1) turns about its centre
// 0 -> 359 degrees every 4 s; on focus the ring grows out (Margin 0 -> -6 over 0.3 s) and fades in
// (0 -> 1 over 0.3 s after 0.1 s; here quicker and at once, below).
constexpr float kHaloWidth = 3.0f;         // px: the ring
constexpr float kHaloOut = 6.0f;           // px: its outer edge outside the item once grown
constexpr float kHaloGrow = 0.15f;         // s (theirs: 0.3 s, after 0.1 s of nothing: no ring where the press went)
constexpr float kHaloFade = 0.10f;         // s
constexpr float kHaloTurn = 4.0f;          // s for a whole turn of its gradient
constexpr std::uint32_t kHaloStops[3] = {0x802a3039u, 0xffa2899du, 0xffdbbda1u}; // ARGB at 0, 0.8, 1
constexpr float kHaloStopMid = 0.8f;
// edalgrin/playstation-5-online-simulator, src/index.scss .ps5-shine: its ::after background,
// linear-gradient(-45deg, transparent 30%, rgba(white, .4), transparent 70%) at background-size
// 600%, slides from background-position 100% to 0% over the first 30 % of a 7 s linear cycle,
// then holds (the band crosses once every 7 s from the focus), over the ring and the art.
constexpr float kShineCycle = 7.0f;        // s: one cycle of the band
constexpr float kShineMove = 0.3f;         // of it, the band moving (the rest it holds, gone)
constexpr float kShineSize = 6.0f;         // background-size 600 %
constexpr float kShinePeak = 0.4f;         // rgba(white, .4) at the band's middle
constexpr float kShineStops[3] = {0.3f, 0.5f, 0.7f}; // transparent 30 %, white 50 %, transparent 70 %

// ---- sound: one cue per kind of interaction ----
enum class Interaction : std::uint8_t
{
    none,         // nothing happened: no sound
    move,         // the highlight moved
    select,       // Cross chose something (a card, a list option, a row that opens)
    back,         // Circle went back (out of a column, a page)
    toggle,       // a switch flipped
    adjust,       // a value stepped (Left/Right on a level or chooser)
    page,         // L1/R1, or a page of a list
    open,         // a screen or a category's options opened
    dialog_open,  // a dialog rose
    dialog_close, // a dialog closed without choosing
    refuse,       // the item is disabled or the edge was reached with a press that does something
    reset,        // a setting went back to its default
    saved,        // something was stored
    count,
};
struct CueEntry
{
    Interaction what;
    audio::Cue cue;
};
// The table every screen plays from (components return an Interaction; the screen plays
// cue_for() of it), so "select" sounds the same in a card chooser, a list and a dialog.
constexpr std::array<CueEntry, static_cast<std::size_t>(Interaction::count) - 1> kCues{{
    {Interaction::move, audio::Cue::focus},
    {Interaction::select, audio::Cue::select},
    {Interaction::back, audio::Cue::back},
    {Interaction::toggle, audio::Cue::toggle},
    {Interaction::adjust, audio::Cue::slider},
    {Interaction::page, audio::Cue::page},
    {Interaction::open, audio::Cue::open},
    {Interaction::dialog_open, audio::Cue::modal_open},
    {Interaction::dialog_close, audio::Cue::modal_close},
    {Interaction::refuse, audio::Cue::error},
    {Interaction::reset, audio::Cue::toggle},
    {Interaction::saved, audio::Cue::saved},
}};
// false for Interaction::none (play nothing).
inline bool cue_for(Interaction what, audio::Cue *cue)
{
    for (const CueEntry &entry : kCues)
        if (entry.what == what)
        {
            *cue = entry.cue;
            return true;
        }
    return false;
}

// ---- the sound sets: Settings > Audio > Interface sounds ----
// Each is a folder of the app with a recording per cue (sounds.hpp); the frontend plays the
// launcher's cues from the one in use. The first is the default.
struct SoundSet
{
    const char *id;      // stored in the preferences (launcher/interface_sounds)
    const char *name;    // TR() marked
    const char *summary; // what it sounds like, TR() marked
    const char *folder;  // in the app (Eden::AppFile)
};
inline constexpr std::array<SoundSet, 3> kSoundSets{{
    {"soft", TR("Soft"), TR("Quiet wooden ticks, airy swells."), "ui/sounds/soft"},
    {"classic", TR("Classic"), TR("Crisp clicks and bright chimes."), "ui/sounds"},
    {"retro", TR("Retro"), TR("Old keys and switches."), "ui/sounds/retro"},
}};
// The set an id names: the first for "" or an id this build has not (a settings file from another
// version).
inline std::size_t sound_set_index(std::string_view id)
{
    for (std::size_t i = 0; i < kSoundSets.size(); ++i)
        if (id == kSoundSets[i].id)
            return i;
    return 0;
}

// ---- the launcher's music: Settings > Audio ----
// The app's own pieces are in ui/music: 48 kHz stereo OGG Vorbis, all mastered to -20 LUFS, each
// with its SETLENGTH and the tail that lies over what follows it (pe/audio/music.hpp). One that is
// missing is replaced by what the launcher played before it had them: the PS5's Settings music in
// the menus, its tile's music on Home.
inline constexpr float kBundledMusicGain = 1.0f;
// The PS5's own music, the console's system files (it is never part of the app): its Settings
// music, which either place can play, and the music of its first setup. Each is
// ATRAC9 5.1 with a loop of its own (pe/audio/at9.hpp), mastered far below full scale: the gain
// brings it to about -20 LUFS, under the interface sounds.
inline constexpr const char *kPs5SettingsMusic = "bgm_home.at9";
inline constexpr float kPs5SettingsMusicGain = 7.7f; // +17.7 dB (the file folded to stereo: -37.7 LUFS)
inline constexpr const char *kPs5SetupMusic = "bgm_onboarding.at9";
inline constexpr float kPs5SetupMusicGain = 10.3f; // +20.3 dB (-40.3 LUFS)
// Where they are looked for, in turn. The console keeps them in /system_ex/vsh_asset, which the
// app's sandbox does not show (build 355: ENOENT; the sandbox holds app0, data, download0, dev,
// mnt, av_contents, preinst/common/font and a common/ of system libraries and fonts: no
// vsh_asset). A copy of the player's own console's files in the data folder is read instead.
inline constexpr std::array<const char *, 2> kPs5MusicFolders{"/system_ex/vsh_asset",
                                                              "music/system"};
// The app's tile music: the one the PS5's home screen plays while its tile is chosen
// (sce_sys/snd0.at9: Happy Dance, ATRAC9 stereo, a 72 s whole loop at -28 LUFS as param.json's loudnessSnd0
// says), Home's when a bundled piece is missing. Looked for where the console mounts the app, then in the app's folder
// as the launcher finds it (Eden::AppFile).
inline constexpr const char *kThemeMusic = "/app0/sce_sys/snd0.at9";
inline constexpr const char *kThemeMusicInApp = "sce_sys/snd0.at9";
inline constexpr float kThemeMusicGain = 2.43f; // +7.7 dB (-27.7 LUFS: the menus' level)
// The player's own Home music, in the data folder: the first of these that is there, played as it is.
inline constexpr std::array<const char *, 2> kOwnHomeMusic{"music/home.ogg",
                                                           "music/home.at9"};
// ---- the app's background (Settings > Appearance, the setup guide) ----
// David Revoy's paintings (sce_sys/art/CREDITS.md): ui/art/bg/<id>.jpg, <id>-card.jpg and
// <id>-icon.png (tools/launcher/render-art.py). One line here (and in art_source.py) is a new one.
struct AppBackground
{
    const char *id;
    const char *name; // TR() marked
};
inline constexpr std::array<AppBackground, 4> kBackgrounds{{
    {"tree-house", TR("Tree house")},
    {"village-in-the-air", TR("Village in the air")},
    {"low-tide-island", TR("Low-tide island")},
    {"fantasy-landscape", TR("Fantasy landscape")},
}};
// Which of them `id` names: the first for one this build has not.
constexpr int background_index(std::string_view id)
{
    for (int i = 0; i < static_cast<int>(kBackgrounds.size()); ++i)
        if (id == kBackgrounds[static_cast<std::size_t>(i)].id)
            return i;
    return 0;
}

// Settings > Audio > Home music and Menu music, in the order of settings_store.h's kHomeMusicKeys
// and kMenuMusicKeys. The first kMusicPieces of each are the app's own, of which any may be ticked:
// they play one after another, one alone after itself. The rest are each a choice alone.
enum class MusicFrom : std::uint8_t
{
    bundled, // the app's own file
    ps5_settings,
    ps5_setup,
    own, // the player's (kOwnHomeMusic)
};
struct MusicPiece
{
    const char *id;      // the settings file's (settings_store.h kHomeMusicKeys, kMenuMusicKeys)
    const char *name;    // TR() marked
    const char *summary; // TR() marked
    MusicFrom from;
    const char *file = nullptr; // bundled: in the app (Eden::AppFile)
};
inline constexpr int kMusicPieces = 3;
inline constexpr std::array<MusicPiece, 6> kHomeMusic{{
    {"happy-dance", TR("Happy Dance"), TR("Bright and bouncy."), MusicFrom::bundled, "ui/music/happy-dance.ogg"},
    {"rhythm-garden", TR("Rhythm Garden"), TR("Playful, with a beat."), MusicFrom::bundled, "ui/music/rhythm-garden.ogg"},
    {"hi-tech-smile", TR("Hi-Tech Smile"), TR("Lively and electronic."), MusicFrom::bundled, "ui/music/hi-tech-smile.ogg"},
    {"ps5", TR("PS5 Settings"), TR("The console's Settings music."), MusicFrom::ps5_settings},
    {"ps5-setup", TR("PS5 setup"), TR("Music from the PS5's first setup."), MusicFrom::ps5_setup},
    {"file", TR("Your own"), TR("A file of yours."), MusicFrom::own},
}};
inline constexpr std::array<MusicPiece, 4> kMenuMusic{{
    {"cylinders", TR("Cylinders"), TR("Calm and steady."), MusicFrom::bundled, "ui/music/cylinders.ogg"},
    {"up-in-the-sky", TR("Up in the Sky"), TR("Light and airy."), MusicFrom::bundled, "ui/music/up-in-the-sky.ogg"},
    {"hi-tech-settings", TR("Calm Hi-Tech Smile"), TR("A gentler version."), MusicFrom::bundled, "ui/music/hi-tech-settings.ogg"},
    {"ps5", TR("PS5 Settings"), TR("The console's Settings music."), MusicFrom::ps5_settings},
}};

} // namespace pe::ui::tok
