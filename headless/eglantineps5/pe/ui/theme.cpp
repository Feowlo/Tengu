// EglantinePS5 - The launcher's built-in themes and accent presets, and which are in use.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Adapted from ProsperoEden's launcher themes (GPL-3.0-or-later; THIRD_PARTY_NOTICES.md).

#include "pe/ui/theme.hpp"

#include "pe/core/strings.hpp"
#include "pe/gfx/paint.hpp"
#include "pe/ui/look_dark.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace pe::ui
{

namespace
{

constexpr Color kBlackInk{0.0f, 0.0f, 0.0f, 1.0f};
constexpr Color kWhiteInk{1.0f, 1.0f, 1.0f, 1.0f};

Color rgb(std::uint32_t hex)
{
    return Color::rgb(hex);
}

// The roles that follow the accent, for a theme that does not set them itself and for every
// accent preset.
void derive_accent_roles(Theme &t)
{
    t.toggle_end = gfx::mix(t.accent, t.accent_deep, 0.45f);
    t.scroll_thumb = t.accent_pale;
    t.hc_focus_edge = gfx::mix(t.accent_pale, kWhiteInk, 0.3f);
}

// The roles a theme leaves to its main ones: every one of them is a mix of colours it set.
void derive_roles(Theme &t)
{
    t.veil = gfx::mix(t.scrim, kBlackInk, 0.4f);
    t.list_row = t.row;
    t.list_row_edge = t.row_edge;
    t.list_row_focus = t.row_focus;
    t.button_fill = t.title;
    t.tile_fill = t.title;
    t.plate_focus = gfx::mix(t.row, t.row_focus, 0.4f);
    t.inset = gfx::mix(t.panel, t.base, 0.3f);
    t.status_panel = t.panel;
    t.cover_top = t.glass;
    t.cover_bottom = t.panel;
    t.divider = t.rule;
    t.toggle_track = gfx::mix(t.row, t.row_edge, 0.15f);
    t.level_track = gfx::mix(t.row, t.row_edge, 0.2f);
    t.scroll_track = t.rule;
    t.controller = t.title;
    t.hc_panel = gfx::mix(t.base, kBlackInk, 0.3f);
    t.hc_panel_edge = t.meta;
    t.hc_row = gfx::mix(t.panel, t.row, 0.4f);
    t.hc_row_edge = t.faint;
    t.hc_focus = t.row_focus;
    t.note = t.copy;
    t.row_name = t.value;
    t.folder = t.body;
    t.kicker = t.body;
    t.caption = t.muted;
    t.clock = t.meta;
    t.detail = t.muted;
    t.nav = t.label;
    t.tile_title = t.body;
    derive_accent_roles(t);
}

// Slate: neutral glass, clean and still.
Theme slate()
{
    Theme t;
    t.id = "slate";
    t.name = "Slate";
    t.summary = TR("Neutral glass, clean and still.");

    t.base = rgb(0x101012);
    t.scrim = rgb(0x080809);
    t.glass = rgb(0x1c1c20);
    t.panel = rgb(0x141416);
    t.panel_edge = rgb(0x3a3a3e);
    t.row = rgb(0x1e1e22);
    t.row_edge = rgb(0x34343a);
    t.row_focus = rgb(0x2c2c32);

    t.accent = rgb(0xe9e9ec);
    t.accent_deep = rgb(0xd3d3d8);
    t.accent_pale = rgb(0xdedbd8);
    t.on_accent = rgb(0x101012);
    t.highlight = rgb(0xe8e4e0);

    t.text = rgb(0xeae8e6);
    t.title = rgb(0xf2f0ee);
    t.value = rgb(0xe6e4e2);
    t.body = rgb(0xd0cecc);
    t.copy = rgb(0xb8b6b4);
    t.meta = rgb(0xaaa8ac);
    t.label = rgb(0x9f9da1);
    t.muted = rgb(0x908e92);
    t.faint = rgb(0x74727c);
    t.warning = rgb(0xe5b35a);
    t.rule = rgb(0x34343a);
    derive_roles(t);
    return t;
}

// ---- accent presets: named colour sets a player can pick for a theme ----
// Words and marks lie on an accent (the main button, a switch that is on). The theme's own is nearly
// white, and they are near-black on it (on_accent_fill); each coloured one is dark enough for white
// (4.5:1 or more) and light enough to show on a panel (3:1 or more).
// The first of each theme's is its own colours, stored as "" in the settings file.

const AccentPreset kSlateAccents[] = {
    {"silver", "Silver", rgb(0xe9e9ec), rgb(0xd3d3d8), rgb(0xdedbd8), rgb(0x101012), rgb(0xe8e4e0)},
    {"ice", "Ice", rgb(0x30708a), rgb(0x2b647c), rgb(0xb8e0f0), rgb(0x0a1418), rgb(0xd0ecf8)},
    {"rose", "Rose", rgb(0x9f4d61), rgb(0x8e4356), rgb(0xf2c0cc), rgb(0x120a0c), rgb(0xf5d4dc)},
    {"amber", "Amber", rgb(0x876222), rgb(0x79571c), rgb(0xf0d090), rgb(0x121008), rgb(0xf5dca0)},
    {"mint", "Mint", rgb(0x307558), rgb(0x2a694e), rgb(0xb0e8cc), rgb(0x0a1410), rgb(0xc8f0d8)},
    {"lilac", "Lilac", rgb(0x7058a2), rgb(0x634e92), rgb(0xd4c4ec), rgb(0x0e0a14), rgb(0xe0d4f0)},
    {"sky", "Sky", rgb(0x336c9f), rgb(0x2d608e), rgb(0xa8d0f0), rgb(0x0a1018), rgb(0xc0dcf5)},
};

// A settings file keeps the accent a player chose, also one of a theme that is gone: it shows as the
// nearest one here ("": the theme's own).
struct KeptAccent
{
    const char *was, *now;
};
constexpr KeptAccent kKeptAccents[] = {
    {"clay", "amber"}, {"plum", "lilac"},  {"steel", "sky"},  {"sage", "mint"},  {"graphite", ""},
    {"gold", "amber"}, {"ember", "amber"}, {"teal", "mint"},  {"sakura", "rose"}, {"ocean", "sky"},
    {"violet", "lilac"},
};

struct Store
{
    // The first is the default: a settings file without a theme, or with one this build has not,
    // shows it. With more than one, Settings offers them (and presets_for() has each one's accents).
    std::array<Theme, 1> all{slate()};
    int index = 0;
    int accent = 0;
    Theme active = all[0];
    Surfaces surfaces = Surfaces::classic;
    int look = 0; // of looks()
    const LookStyle *style = nullptr; // with Surfaces::shaped
    bool darker = false;              // its dark version, where it has one
    float dark = 0.0f;                // how far it is on its way there, 0..1
    LookStyle passing{};              // what is shown on the way
    Color leading{0.30f, 0.33f, 0.36f, 1.0f}; // of the painting, for its lists and its details
    Color details{0.36f, 0.32f, 0.30f, 1.0f};
    Color game{0.0f, 0.0f, 0.0f, 0.0f};
    Marks marks;
    bool marks_set = false;
    Theme lent;                    // OnMark's
    Theme plain;                   // PlainType's
    Lies lies = Lies::panel;
    const Theme *shown = &active;
    bool on_mark = false;
};

Store &store()
{
    static Store value;
    return value;
}

std::span<const AccentPreset> presets_for(int theme)
{
    switch (theme)
    {
    case 0:
        return kSlateAccents;
    default:
        return {};
    }
}

// ---- the looks' colours ----
namespace paint = gfx::paint;

// Text raised toward white until it stands 4.6:1 over a surface of luminance `under` (WCAG asks
// 4.5:1 of body text); what already does stays as it is.
void readable(Color &ink, float under)
{
    const float wanted = 4.6f * (under + 0.05f) - 0.05f;
    const Color from = ink;
    for (int i = 1; i <= 50 && paint::light_of(ink) < wanted; ++i)
        ink = gfx::mix(from, Color{1.0f, 1.0f, 1.0f, from.a}, static_cast<float>(i) / 50.0f);
}

// A muted accent as bright paint.
Color bright(Color accent)
{
    return paint::from_lch(0.70f, std::min(paint::chroma_of(accent) * 2.0f, 0.21f), paint::hue_of(accent));
}

// What the look's bright paint is to be, and the words on it.
void mix_marks(Store &s, Color accent)
{
    Marks &m = s.marks;
    const bool own = s.accent > 0; // the player chose one
    switch (s.surfaces)
    {
    case Surfaces::strokes:
        m.wanted = own ? bright(accent) : paint::bold_accent(s.leading, s.details);
        m.frame = rgb(0xfff6e2);
        break;
    case Surfaces::ink:
        m.wanted = bright(accent);
        m.frame = kWhiteInk;
        break;
    default:
        m.wanted = paint::against(s.game.a > 0.0f ? s.game : accent, kWhiteInk, 5.2f);
        m.frame = kWhiteInk;
        break;
    }
    m.wanted.a = 1.0f;
    if (s.surfaces == Surfaces::ribbon)
        m.ink = kWhiteInk;
    else
    {
        m.ink = paint::from_lch(0.20f, 0.04f, paint::hue_of(m.wanted));
        m.wanted = paint::against(m.wanted, m.ink, 5.9f);
    }
    if (!s.marks_set)
        m.mark = m.wanted;
    s.marks_set = true;
}

// Every ink of the theme: words, and quieter ones.
void ink_all(Theme &t, const Inks &inks, Color warning)
{
    for (Color *c : {&t.text, &t.title, &t.value, &t.body, &t.row_name, &t.tile_title, &t.clock, &t.accent_pale, &t.folder})
        *c = inks.words;
    for (Color *c : {&t.copy, &t.meta, &t.label, &t.muted, &t.faint, &t.note, &t.kicker, &t.caption, &t.detail, &t.nav})
        *c = inks.quiet;
    t.warning = warning;
    t.scroll_thumb = inks.quiet;
}

// The sizes of type of every look but Classic: as large as the Library's rows and details.
void large_type(Theme &t)
{
    t.size_text = 30.0f;
    t.size_small = 24.0f;
    t.size_heading = 44.0f;
    t.size_lead = 48.0f;
    t.size_display = 56.0f;
}

// A character's look gives every colour itself (their contrast is measured: tools/launcher/preview.sh, PE_SHOTS=looks).
void apply_style(Store &s, const LookStyle &look_now)
{
    Theme &t = s.active;
    Marks &m = s.marks;
    m.mark = m.wanted = look_now.mark;
    m.ink = look_now.mark_ink;
    m.frame = look_now.panel_fill;
    s.marks_set = true;
    for (Color *c : {&t.panel, &t.glass, &t.status_panel, &t.cover_bottom, &t.base, &t.scrim, &t.veil})
        *c = look_now.panel_fill;
    for (Color *c : {&t.row, &t.list_row, &t.cover_top, &t.row_focus, &t.list_row_focus, &t.plate_focus})
        *c = look_now.raised;
    for (Color *c : {&t.toggle_track, &t.level_track})
        *c = look_now.sunk;
    t.inset = gfx::mix(look_now.panel_fill, kBlackInk, 0.35f);
    for (Color *line : {&t.panel_edge, &t.row_edge, &t.rule, &t.scroll_track, &t.divider})
        *line = gfx::mix(look_now.panel_fill, look_now.on_panel.quiet, 0.35f);
    ink_all(t, look_now.on_panel, look_now.warning);
    t.accent = look_now.accent;
    t.accent_deep = gfx::mix(look_now.accent, kBlackInk, 0.15f);
    t.highlight = look_now.mark;
    t.on_accent = look_now.mark_ink;
    derive_accent_roles(t);
    t.controller = look_now.on_panel.words;
    // The roles a character's look does not colour: the same under every theme.
    t.list_row_edge = rgb(0x292d34);
    t.button_fill = t.tile_fill = rgb(0xf3f4f6);
    t.hc_panel = rgb(0x08090b);
    t.hc_panel_edge = rgb(0xb4b8c1);
    t.hc_row = rgb(0x16181d);
    t.hc_row_edge = rgb(0x8a8f99);
    t.hc_focus = rgb(0x2c3039);
    if (!look().high_contrast)
        large_type(t);
}

void apply_surfaces(Store &s)
{
    if (s.surfaces == Surfaces::classic)
        return;
    if (s.style != nullptr)
        return apply_style(s, *s.style);
    Theme &t = s.active;
    mix_marks(s, t.accent);
    const Marks &m = s.marks;
    float under = 0.0f; // the lightest that words lie on
    if (s.surfaces == Surfaces::ink)
    {
        // Ink: nearly black, with a breath of violet.
        for (Color *c : {&t.panel, &t.glass, &t.status_panel, &t.cover_bottom})
            *c = rgb(0x17121d);
        for (Color *c : {&t.row, &t.list_row, &t.cover_top})
            *c = rgb(0x261e30);
        for (Color *c : {&t.row_focus, &t.list_row_focus, &t.plate_focus})
            *c = rgb(0x32283f);
        for (Color *c : {&t.toggle_track, &t.level_track})
            *c = rgb(0x3a2d46);
        t.inset = rgb(0x0f0b13);
        under = paint::light_of(t.row_focus);
    }
    else
    {
        // Paint without a picture to pick up: the colour that leads in the painting.
        const float hue = paint::hue_of(s.leading), chroma = std::min(paint::chroma_of(s.leading), 0.06f);
        for (Color *c : {&t.panel, &t.glass, &t.status_panel, &t.cover_bottom})
            *c = paint::from_lch(0.33f, chroma, hue);
        for (Color *c : {&t.row, &t.list_row, &t.cover_top})
            *c = paint::from_lch(0.29f, chroma, hue);
        for (Color *c : {&t.row_focus, &t.list_row_focus, &t.plate_focus})
            *c = paint::from_lch(0.37f, chroma, hue);
        for (Color *c : {&t.toggle_track, &t.level_track, &t.inset})
            *c = paint::from_lch(0.17f, chroma * 0.5f, hue);
        under = paint::kPaintLight * paint::kRidgeLight;
    }
    for (Color *line : {&t.panel_edge, &t.row_edge, &t.rule, &t.scroll_track, &t.divider})
        *line = gfx::mix(t.panel, kWhiteInk, 0.30f);
    // White words lie on the accent (buttons, chips): as dark as they need, whatever the mark is.
    t.accent = paint::against(m.wanted, kWhiteInk, 5.6f); // (4.5:1 still when the focus lightens it)
    t.accent_deep = paint::against(m.wanted, kWhiteInk, 6.4f);
    t.accent_pale = t.highlight = paint::from_lch(0.86f, std::min(paint::chroma_of(m.wanted), 0.085f), paint::hue_of(m.wanted));
    t.on_accent = m.ink;
    derive_accent_roles(t);
    for (Color *ink : {&t.text, &t.title, &t.value, &t.body, &t.copy, &t.meta, &t.label, &t.muted, &t.warning, &t.note,
                       &t.row_name, &t.folder, &t.kicker, &t.caption, &t.clock, &t.detail, &t.nav, &t.tile_title,
                       &t.accent_pale})
    {
        // (On the bold strokes words are a warm white.)
        if (s.surfaces == Surfaces::strokes && ink != &t.warning && ink != &t.accent_pale)
            *ink = {ink->r, ink->g * 0.985f, ink->b * 0.93f, ink->a};
        // Quiet words are less grey than on graphite: there is colour under them.
        if (ink != &t.warning)
            *ink = gfx::mix(*ink, kWhiteInk, 0.30f);
        readable(*ink, under);
    }
    t.clock = t.title;
    // Type as large as the Library's rows and details (what is laid out for less makes it smaller itself).
    if (look().high_contrast)
        return;
    t.body = t.row_name = t.title; // a row's name, as in the Library
    large_type(t);
}

const LookStyle *style_of(std::string_view id)
{
    for (const LookStyle &each : look_styles())
        if (id == each.id)
            return &each;
    return nullptr;
}

// The dark version of one of look_styles(); itself where it has none.
const LookStyle *dark_of(const LookStyle *style)
{
    static const std::vector<LookStyle> all = [] {
        std::vector<LookStyle> out;
        for (const LookStyle &each : look_styles())
            out.push_back(light_ground(each) ? darker_look(each) : each);
        return out;
    }();
    return style != nullptr && light_ground(*style) ? &all[static_cast<std::size_t>(style - look_styles().data())] : style;
}

// looks(): everyone's, and one that only its own character has.
struct Offer
{
    const LookStyle *own = nullptr;
    std::vector<LookChoice> choices;
};
void offer(Offer &now, const LookStyle *own)
{
    now.own = own;
    now.choices.clear();
    for (const LookStyle &each : look_styles())
        if (each.everyone || &each == own)
            now.choices.push_back({each.id, each.name, each.summary});
}
Offer &offered()
{
    static Offer now = [] {
        Offer first;
        offer(first, nullptr);
        return first;
    }();
    return now;
}

// One of looks() put in use.
void set_look(Store &s, int index)
{
    s.look = index;
    s.style = style_of(looks()[static_cast<std::size_t>(index)].id);
    s.dark = s.darker ? 1.0f : 0.0f;
    if (s.darker)
        s.style = dark_of(s.style);
    s.surfaces = Surfaces::shaped;
}

// The theme in use laid out anew, with its accent.
void mix_again(Store &s)
{
    const std::span<const AccentPreset> presets = presets_for(s.index);
    use_accent(s.accent > 0 ? presets[static_cast<std::size_t>(s.accent)].id : "");
}

// The look in use on its way to its dark version, or back from it.
void ease_darker(Store &s, float dt)
{
    constexpr float kSeconds = 0.20f; // (as the ground goes to its new place)
    const float to = s.darker ? 1.0f : 0.0f;
    if (s.dark == to)
        return;
    const LookStyle *const own = style_of(looks()[static_cast<std::size_t>(s.look)].id), *const dark = dark_of(own);
    s.dark = to > s.dark ? std::min(to, s.dark + dt / kSeconds) : std::max(to, s.dark - dt / kSeconds);
    if (own == dark)
        return;
    if (s.dark != to)
        s.passing = between_looks(*own, *dark, s.dark * s.dark * (3.0f - 2.0f * s.dark));
    s.style = s.dark != to ? &s.passing : s.darker ? dark : own;
    mix_again(s);
}
} // namespace

std::span<const LookChoice> looks()
{
    return offered().choices;
}

void offer_looks_of(std::string_view character)
{
    const LookStyle *own = nullptr;
    for (const LookStyle &each : look_styles())
        if (!each.everyone && character == each.character)
            own = &each;
    if (offered().own == own)
        return;
    // (The one in use keeps its place among them.)
    const std::string using_now = looks()[static_cast<std::size_t>(store().look)].id;
    offer(offered(), own);
    store().look = 0;
    for (std::size_t i = 0; i < looks().size(); ++i)
        if (using_now == looks()[i].id)
            store().look = static_cast<int>(i);
}

std::string look_for(std::string_view id, std::string_view character)
{
    // (Earlier versions had two for each character, named after it: "emo-studs", "emo-shadow".)
    if (style_of(id) != nullptr)
        return std::string{id};
    for (const std::string_view wanted : {id.substr(0, id.find('-')), character})
        for (const LookStyle &each : look_styles())
            if (wanted == each.character)
                return each.id;
    return look_styles().front().id;
}

int look_index()
{
    return store().look;
}

const LookStyle *look_style()
{
    return look().high_contrast ? nullptr : store().style;
}

Surfaces surfaces()
{
    return store().surfaces;
}

bool look_is_light()
{
    const LookStyle *const style = style_of(looks()[static_cast<std::size_t>(store().look)].id);
    return style != nullptr && light_ground(*style);
}

void use_surfaces(std::string_view id, bool darker)
{
    static const char *const forced = std::getenv("PE_SURFACES");
    if (forced != nullptr && forced[0] != 0)
        id = forced;
    const std::string own = look_for(id, {});
    const LookStyle *const style = style_of(own);
    if (!style->everyone)
        offer_looks_of(style->character);
    int wanted = 0;
    const std::span<const LookChoice> all = looks();
    for (std::size_t i = 0; i < all.size(); ++i)
        if (own == all[i].id)
            wanted = static_cast<int>(i);
    Store &s = store();
    darker = darker && !look().high_contrast; // (solid panels: there is no ground to darken)
    const bool other = s.darker != darker;
    s.darker = darker;
    if (wanted == s.look && s.style != nullptr && std::string_view{s.style->id} == style->id)
    {
        if (other && (motion() <= 0.0f || look().high_contrast))
        {
            set_look(s, wanted);
            mix_again(s);
        }
        return; // (else ease_marks takes it there)
    }
    set_look(s, wanted);
    s.marks_set = false;
    mix_again(s);
}

void use_leading(Color lists, Color details)
{
    Store &s = store();
    s.leading = lists;
    s.details = details;
    if (s.surfaces != Surfaces::classic && s.style == nullptr)
        mix_again(s);
}

void use_game_colour(Color colour)
{
    Store &s = store();
    if (colour.r == s.game.r && colour.g == s.game.g && colour.b == s.game.b && colour.a == s.game.a)
        return;
    s.game = colour;
    if (s.surfaces == Surfaces::ribbon)
        mix_again(s);
}

LookScope::LookScope(int look, Color leading, Color details, Color game)
{
    Store &s = store();
    before_ = std::make_shared<Store>(s);
    set_look(s, look);
    s.leading = leading;
    s.details = details;
    s.game = game;
    s.marks_set = false;
    mix_again(s);
    s.marks.mark = s.marks.wanted;
}

LookScope::~LookScope()
{
    store() = *static_cast<const Store *>(before_.get()); // (what it points to is in the one store)
}

const Marks &marks()
{
    return store().marks;
}

void ease_marks(float dt)
{
    ease_darker(store(), dt);
    Marks &m = store().marks;
    const float t = look().reduce_motion ? 1.0f : 1.0f - std::exp(-26.0f * dt);
    const auto near = [](float a, float b) { return std::fabs(a - b) < 0.002f; };
    if (near(m.mark.r, m.wanted.r) && near(m.mark.g, m.wanted.g) && near(m.mark.b, m.wanted.b))
        m.mark = m.wanted;
    else
        m.mark = gfx::mix(m.mark, m.wanted, t);
}

Color accent_words()
{
    return crafted() ? th().accent_pale : th().accent;
}

bool crafted()
{
    return store().surfaces != Surfaces::classic;
}

bool painted()
{
    return crafted() && !look().high_contrast;
}

const Shapes &shapes()
{
    static constexpr Shapes kClassic{20.0f, 16.0f};
    static constexpr Shapes kPainted{20.0f, 14.0f};
    return crafted() ? kPainted : kClassic;
}

const Theme &th()
{
    return *store().shown;
}

Color on_accent_fill(Color usual)
{
    if (paint::light_of(th().accent) < 0.4f)
        return usual;
    return Color{0x10 / 255.0f, 0x10 / 255.0f, 0x12 / 255.0f, usual.a};
}

Color on_main_button(Color usual)
{
    // (High contrast and the painted looks do not fill it with the accent.)
    return look().high_contrast || painted() ? usual : on_accent_fill(usual);
}

OnMark::OnMark(float on)
{
    Store &s = store();
    if (!painted() || on <= 0.0f || s.on_mark)
        return;
    on = std::min(on, 1.0f);
    before_ = s.shown;
    s.lent = *s.shown;
    Theme &t = s.lent;
    const Color ink = s.marks.ink;
    for (Color *c : {&t.text, &t.title, &t.value, &t.body, &t.copy, &t.meta, &t.label, &t.muted, &t.faint, &t.warning, &t.note, &t.row_name,
                     &t.folder, &t.kicker, &t.caption, &t.detail, &t.nav, &t.tile_title, &t.accent, &t.accent_pale})
        *c = gfx::mix(*c, ink, on);
    t.on_accent = gfx::mix(t.on_accent, s.marks.mark, on);
    for (Color *c : {&t.toggle_track, &t.level_track, &t.inset})
        *c = gfx::mix(*c, gfx::mix(s.marks.mark, ink, 0.45f), on);
    t.size_text *= 1.0f + 0.13f * on;
    s.shown = &t;
    s.on_mark = lent_ = true;
}

OnMark::~OnMark()
{
    Store &s = store();
    if (!lent_)
        return;
    s.shown = static_cast<const Theme *>(before_);
    s.on_mark = false;
}

OnGround::OnGround(Lies where)
{
    Store &s = store();
    if (look_style() == nullptr || s.on_mark)
        return;
    const LookStyle &l = *s.style;
    before_ = s.shown;
    lay_ = s.lies;
    own_ = *s.shown;
    const bool ground = where == Lies::ground;
    if (where == Lies::panel || where == Lies::open)
        ink_all(own_, l.on_panel, l.warning);
    else
        ink_all(own_, ground ? l.on_ground : l.on_side, l.ground_warning);
    if (where == Lies::open)
        for (Color *c : {&own_.row, &own_.list_row, &own_.cover_top, &own_.row_focus, &own_.list_row_focus, &own_.plate_focus})
            *c = l.panel_fill;
    s.lies = where;
    s.shown = &own_;
}

OnGround::OnGround(const Inks &inks)
{
    Store &s = store();
    if (look_style() == nullptr || s.on_mark)
        return;
    before_ = s.shown;
    lay_ = s.lies;
    own_ = *s.shown;
    ink_all(own_, inks, own_.warning);
    own_.controller = inks.words;
    s.shown = &own_;
}

OnGround::~OnGround()
{
    if (before_ == nullptr)
        return;
    Store &s = store();
    s.shown = static_cast<const Theme *>(before_);
    s.lies = lay_;
}

Lies lies()
{
    return store().lies;
}

bool on_mark()
{
    return store().on_mark;
}

PlainType::PlainType()
{
    Store &s = store();
    if (!crafted())
        return;
    s.plain = s.active;
    const Theme classic;
    s.plain.size_display = classic.size_display;
    s.plain.size_lead = classic.size_lead;
    s.plain.size_heading = classic.size_heading;
    s.plain.size_text = classic.size_text;
    s.plain.size_small = classic.size_small;
    s.shown = &s.plain;
}

PlainType::~PlainType()
{
    store().shown = &store().active;
}

std::span<const Theme> themes()
{
    return store().all;
}

int theme_index()
{
    return store().index;
}

bool use_theme(std::string_view id)
{
    Store &s = store();
    for (std::size_t i = 0; i < s.all.size(); ++i)
    {
        if (id == s.all[i].id)
        {
            s.index = static_cast<int>(i);
            s.active = s.all[i];
            s.accent = 0;
            apply_surfaces(s);
            return true;
        }
    }
    return false;
}

std::span<const AccentPreset> accent_presets()
{
    return presets_for(store().index);
}

int accent_index()
{
    return store().accent;
}

void use_accent(std::string_view id)
{
    Store &s = store();
    s.accent = 0;
    s.active = s.all[static_cast<std::size_t>(s.index)];
    // The first preset is the theme's own colours: nothing is laid over them.
    const std::span<const AccentPreset> presets = presets_for(s.index);
    for (const KeptAccent &kept : kKeptAccents)
        if (id == kept.was)
            id = kept.now;
    for (std::size_t i = 1; i < presets.size(); ++i)
    {
        if (id != presets[i].id)
            continue;
        s.accent = static_cast<int>(i);
        s.active.accent = presets[i].accent;
        s.active.accent_deep = presets[i].accent_deep;
        s.active.accent_pale = presets[i].accent_pale;
        s.active.on_accent = presets[i].on_accent;
        s.active.highlight = presets[i].highlight;
        derive_accent_roles(s.active);
        break; // (a look then takes its own from it)
    }
    apply_surfaces(s);
}

} // namespace pe::ui
