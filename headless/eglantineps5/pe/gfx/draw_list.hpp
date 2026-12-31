// EglantinePS5 - 2D draw list: instanced shapes, glyphs and images.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/font.hpp"

#include <cstdint>
#include <string>
#include <span>
#include <string_view>
#include <vector>

namespace pe::gfx
{

struct Color
{
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;

    static Color rgb(std::uint32_t hex, float alpha = 1.0f)
    {
        return {static_cast<float>((hex >> 16) & 0xff) / 255.0f,
                static_cast<float>((hex >> 8) & 0xff) / 255.0f,
                static_cast<float>(hex & 0xff) / 255.0f, alpha};
    }
    Color with_alpha(float alpha) const
    {
        return {r, g, b, a * alpha};
    }
};

inline Color mix(Color a, Color b, float t)
{
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t,
            a.a + (b.a - a.a) * t};
}

struct Rect
{
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

// Shape modes understood by the batch shader (keep in sync with gl_batch.cpp).
enum class Shape : std::uint8_t
{
    rounded_rect = 0,   // fill (vertical gradient) plus optional border
    glyph = 1,          // SDF text from the run's texture
    shadow = 2,         // soft rounded-rect falloff (border > 0: outside the rect only, a halo)
    image = 3,          // texture sampled over the rect, tinted
    capsule = 4,        // line segment with round caps
    triangle = 5,       // isosceles triangle pointing up inside the rect
    rounded_rect_h = 7, // rounded_rect with a left-to-right gradient
    rounded_image = 8,  // image clipped to a rounded rect
    shine = 9,          // a CSS linear-gradient band sliding over a rounded rect (the focus glint's light)
    halo_ring = 10,     // a ring of a turning three-stop linear gradient (the focus glint's ring)
    stroke = 11,        // paint laid on with a wide brush (StrokeLook)
    cut = 12,           // a shape cut by hand from ink-dark paper (CutLook)
    splat = 13,         // a splash of paint (paint.hpp splats)
    painted_stroke = 14, // a stroke whose paint is a picture (PictureLook)
    painted_cut = 15,    // a cut shape whose paint is a picture
    // ---- a character's look (ui/look_style.hpp): flat shapes, one quad each ----
    thorn = 16,  // a point with hollow sides (ThornLook)
    zip = 17,    // a bar as a zip: closed teeth, the slider, the open teeth (ZipLook)
    beats = 18,  // a bar as a row of beats, every fourth one tall
    stitch = 19, // a dashed line along the edge of a rounded or cut rect
    facet = 20,  // a triangle of a polygon: smooth at the polygon's edge, exact where it meets the next one
    splash = 21, // a splash with round fingers
    fan = 22,    // an open fan, its ribs in two colours
};

// Corners cut off straight instead of rounded, for every `radius` below: `size` px of each corner in `which`.
enum CutCorner : int
{
    kCutUpperLeft = 1,
    kCutUpperRight = 2,
    kCutLowerRight = 4,
    kCutLowerLeft = 8,
};
constexpr float cut_corners(float size, int which)
{
    return which == 0 || size <= 0.0f ? 0.0f : -(static_cast<float>(which) * 1024.0f + (size < 1000.0f ? size : 1000.0f));
}
struct Point
{
    float x = 0.0f;
    float y = 0.0f;
};
// Four corners that are not alike, for every `radius` below: `size` px each (3 px steps, 93 at most), clockwise from the
// upper left; how all of them are made is `kind`.
enum class CornerKind : int
{
    round = 0,
    cut = 1,      // straight, as far along as down
    cut_down = 2, // steeper: 7 along to 10 down
    cut_along = 3, // flatter: 7 along to 3 down (`size` is its mean)
    scoop = 4,    // hollow
};
inline constexpr float kCornerStep = 3.0f;
constexpr float kFourCorners = 16384.0f; // (below -this: one of these)
constexpr float four_corners(CornerKind kind, float upper_left, float upper_right, float lower_right, float lower_left)
{
    float packed = static_cast<float>(kind);
    for (const float size : {upper_left, upper_right, lower_right, lower_left})
    {
        const int step = static_cast<int>(size / kCornerStep + 0.5f);
        packed = packed * 32.0f + static_cast<float>(step < 0 ? 0 : step > 31 ? 31 : step);
    }
    return -(kFourCorners + packed);
}
// A point from the middle of its foot: `half` px either side there, `height` px long, its hollow sides pulled to
// (`waist` px off its middle, `rise` px up).
struct ThornLook
{
    float half = 20.0f, height = 40.0f;
    float waist = 4.0f, rise = 6.0f;
    bool up = false; // else to the right
};
struct ZipLook
{
    Color closed, tooth, open, slider;
};

// Paint laid on with a wide brush, from left to right (Shape::stroke): it starts round and a
// little ragged, its long sides waver, its bristles run dry one after another, their ridges catch
// the light and it throws a small shadow. One quad for each stroke; all that is uneven comes from
// one small sheet (paint.hpp), so a stroke is the same every frame.
struct StrokeLook
{
    float tilt = 0.0f;     // px down for each px along
    float dry = 100.0f;    // px between the bristles that end first and last (it ends at length)
    float cap = 40.0f;     // px the start is round over
    int ends = 0;          // which ends: a row of paint.hpp's sheet
    float seed = 0.0f;     // which stroke this is
    float edge = 0.08f;    // how far the long sides waver, of its half width (140 px at most)
    float ridge = 0.05f;   // the bristles' ridges: how much lighter and darker
    float rim = 0.10f;     // the light on the upper edges, the shade on the lower ones
    float shadow = 0.40f;  // under it
    // The colour: its own (`paint`), or the painting's. `coats`: that picture (paint.hpp Coats),
    // `coat` 0 the lists', 1 the details' or 2 a whole page's.
    std::uint32_t coats = 0;
    int coat = 0;
    // A colour flowing along it: `before` still lies beyond `flow` px (before.a 0: nothing flows).
    Color before{0.0f, 0.0f, 0.0f, 0.0f};
    float flow = 0.0f;
    bool down = false; // from top to bottom: (x, y) is then the middle of its top
    // The one stroke (kRibbon): a row wide at its start, it climbs by `rise` px (down when over 0)
    // and opens up to its whole width.
    bool ribbon = false;
    float rise = 0.0f;
    float neck = 0.0f; // its width before it opens, of the whole, when that is not kRibbonWidth (it bends where it always does)
};
// Where the ribbon bends and opens, px from its start when it is kRibbonWidth wide (all of it grows
// with the width); keep in step with the shader.
inline constexpr float kRibbonWidth = 342.0f;
inline constexpr float kRibbonBend = 674.0f, kRibbonBendLength = 330.0f;
inline constexpr float kRibbonOpen = 784.0f, kRibbonOpenLength = 260.0f;
inline constexpr float kRibbonNeck = 0.37f; // its width before it opens, of the whole

// A shape with four corners cut by hand (Shape::cut): long straight cuts, each a little wrong.
struct CutLook
{
    float amp = 6.5f;     // px a cut is off
    float seed = 0.0f;    // which cuts
    float shadow = 0.45f; // under it
};

// A picture as the paint of a stroke or a cut shape (Shape::painted_stroke, painted_cut): one quad still. In the
// middle it is as it was; towards the two ends the brush drags its colours along.
struct PictureLook
{
    std::uint32_t art = 0;  // the picture
    std::uint32_t blur = 0; // image.hpp blur_pair() of it, for `soft` (0: none)
    Rect place;             // where the whole picture lies (it may be larger than the paint; beyond it, it is mirrored)
    float soft = 0.0f;      // 0: sharp to the edges; 1: the two sides run together and thin out
    float rim = 0.0f;       // px (64 at most) of the bright paint seen round the picture
    float rake = 0.0f;      // px (400 at most) the lower part of a stroke ends before its upper part
};
// The splash a painted cut bursts into: its size and how far down the right side its middle is, of that side's height
// (keep in step with the shader).
inline constexpr float kSplash = 0.95f, kSplashDown = 0.40f;
// Where `width` / `height` = aspect covers `box`: cropped, never stretched; `focus` (0..1 each way) says which part of
// what is too much stays.
Rect cover_place(const Rect &box, float aspect, Point focus);

// One instanced quad; field order matches the vertex attributes.
struct Instance
{
    float rect[4];         // x, y, w, h in virtual pixels
    float color_top[4];    // rgba, straight alpha (top, or left for rounded_rect_h)
    float color_bottom[4]; // rgba (bottom, or right)
    float border_color[4]; // rgba
    float params[4];       // radius|range, border|thickness|weight, softness, shape
    float extra[4];        // uv rect (image/glyph), segment endpoints (capsule), a shadow's turn
};
static_assert(sizeof(Instance) == 96);

// Consecutive instances sharing a texture and clip rectangle.
struct Run
{
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::uint32_t texture = 0; // opaque GL texture name, 0 for none
    std::uint32_t second = 0;  // a second one (PictureLook::blur)
    bool clipped = false;
    Rect clip; // virtual pixels
};

Rect common_part(const Rect &a, const Rect &b);
// All an instance can touch when a virtual pixel is `scale` output pixels: the quad of gl_batch.cpp's vertex shader, and
// the pixel round it, inside its run's clip.
Rect instance_reach(const Instance &i, const Run &run, float scale);

// How one line of text is drawn.
struct TextStyle
{
    float size = 24.0f;
    Color color;
    Align align = Align::left;
    float tracking = 0.0f; // extra advance after every glyph, in pixels at `size`
    float weight = 0.0f;   // grows (or shrinks) the glyph outline, in pixels
};

// A line of text as it was laid out, for the PC preview's layout check (host/preview_main.cpp):
// the box from its cap height to its descenders over its advance, in virtual pixels after the
// transforms, the alpha it was drawn with, where it fell among the instances, and the clip.
// What a stretch of drawing is, for the layout check: set by the widgets that draw it.
enum class Role : std::uint8_t
{
    none,
    row,       // a row's surface (a list's, a dialog's)
    focus,     // a highlight's outline
    scrollbar, // a list's scroll bar
    hint,      // a button hint (icon and label)
    block,     // the lines of one wrapped block of text
    outline,   // letters under the same letters, as their outline and side: no line of its own
};

struct TextBox
{
    Rect box;
    float alpha = 1.0f;
    std::uint32_t instance = 0; // instances drawn before it
    bool clipped = false;
    Rect clip;
    std::string text;
    float size = 0.0f;     // the size it was drawn at (virtual pixels, after transforms)
    float baseline = 0.0f; // after transforms
    Role role = Role::none;
    std::uint32_t group = 0; // the lines of one block share it (Role::block)
};
// What the layout check looks at besides the text: a highlight, the arrow under a list that goes on, and a row's switch.
enum class Noted : std::uint8_t
{
    highlight,
    more,
    control,
};
struct Note
{
    Noted what = Noted::highlight;
    Rect r;
    std::uint32_t instance = 0; // instances drawn before it
};
// A stretch of instances drawn under one role.
struct RoleSpan
{
    std::uint32_t first = 0;
    std::uint32_t end = 0;
    Role role = Role::none;
};

// Records a frame of 2D drawing in a virtual coordinate space (1920x1080 by
// default). Transforms (for transitions) apply on the CPU; clip rectangles and
// texture changes start new runs. The GL backend uploads once per frame.
class DrawList
{
  public:
    void clear();

    // ---- shapes ----
    // The corners of all that is drawn with a radius from here on (a look's; ui/look_style.hpp): `which` cut off straight
    // (0: rounded), each `grow` times its radius. A circle and a bar with round ends stay as they are.
    void corners(int which, float grow)
    {
        corners_cut_ = which;
        corners_grow_ = grow;
    }
    int corners_cut() const
    {
        return corners_cut_;
    }
    float corners_grow() const
    {
        return corners_grow_;
    }
    // Any outline that does not cross itself, filled; either way round.
    void polygon(std::span<const Point> outline, Color fill);
    // A smooth splash about (x, y) with so many fingers, `seed` which one.
    void splash(float x, float y, float radius, int fingers, float seed, Color fill);
    // An open fan: from one angle to the other (radians, clockwise from the right), its ribs in turn in both colours.
    void fan(float x, float y, float radius, float from, float to, int ribs, Color first, Color second);
    void thorn(float x, float y, const ThornLook &look, Color fill);
    // Bars `part` (0..1) of the way.
    void zip(const Rect &r, float part, const ZipLook &look);
    void beats(const Rect &r, float part, Color on, Color off);
    void stitch(const Rect &r, float radius, float thick, float dash, float gap, Color color);
    void rounded_rect(const Rect &r, float radius, Color fill);
    void gradient_rect(const Rect &r, float radius, Color top, Color bottom);
    // Left-to-right gradient, with an optional border.
    void hgradient_rect(const Rect &r, float radius, Color left, Color right, float border = 0.0f,
                        Color border_color = {});
    void bordered_rect(const Rect &r, float radius, Color fill, float border, Color border_color);
    // A stroke of paint (StrokeLook) whose middle starts at (x, y), `length` long and `width` wide.
    // `still`: where and as strong as it says, not moved or faded by the transforms and opacities
    // in use (a page painted in while its words slide).
    void stroke(float x, float y, float length, float width, Color paint, const StrokeLook &look, bool still = false);
    // A cut shape with these corners: upper left, upper right, lower right, lower left.
    void cut(const Point (&corners)[4], Color fill, const CutLook &look, bool still = false);
    // The same two with a picture for their paint; `rim`: the bright paint round it (its alpha: the whole shape's).
    void painted_stroke(float x, float y, float length, float width, Color rim, const StrokeLook &look, const PictureLook &picture);
    void painted_cut(const Point (&corners)[4], Color rim, const CutLook &look, const PictureLook &picture);
    // One of paint.hpp's splats, `size` px across, turned by `turn` radians.
    void splat(int which, float cx, float cy, float size, float turn, Color paint);
    // Whether anything painted or cut was drawn (their sheets are made the first time).
    bool brushed() const
    {
        return brushed_;
    }
    // `turn`: turned about its middle, in radians (a tilted picture's).
    void shadow(const Rect &r, float radius, float softness, Color color, float turn = 0.0f);
    // The same falloff outside r only (nothing inside it): a glow round an item that leaves the
    // item's own colours alone. Half `color` at r's edge, gone `softness` px out.
    void halo(const Rect &r, float radius, float softness, Color color);
    // CSS's linear-gradient(-45deg, transparent s0, white peak at s1, transparent s2) at
    // background-size `size` x 100 % of r, at background-position `position` (1 .. 0) % across r,
    // clipped to the rounded rect r. Dithered.
    void shine(const Rect &r, float radius, float position, float size, float peak, const float stops[3]);
    // A `width` px ring inside r's edge, coloured by a linear gradient from r's top-left corner to
    // its bottom-right (in r's unit square, as WPF's RelativeToBoundingBox) turned `angle` radians
    // clockwise about r's centre: `first` at 0, `middle` at `at`, `last` at 1.
    void halo_ring(const Rect &r, float radius, float width, float angle, Color first, Color middle, float at,
                   Color last);
    void circle(float cx, float cy, float radius, Color fill);
    void ring(float cx, float cy, float radius, float thickness, Color color);
    void line(float x1, float y1, float x2, float y2, float thickness, Color color);
    // Upward triangle filling r; outline > 0 draws only a stroke of that width.
    void triangle(const Rect &r, Color fill, float outline = 0.0f);
    void image(std::uint32_t texture, const Rect &r, const Rect &uv, Color tint);
    // The image clipped to a rounded rectangle (covers, frosted panels).
    void rounded_image(std::uint32_t texture, const Rect &r, const Rect &uv, float radius,
                       Color tint);
    // The same turned about its middle by `turn` radians, in a frame `border` px wide outside r.
    void framed_image(std::uint32_t texture, const Rect &r, const Rect &uv, float radius, float turn, float border,
                      Color frame, Color tint);

    // ---- text ----
    // font_texture is the GL texture holding font's atlas. Returns the advance.
    float text(const Font &font, std::uint32_t font_texture, std::string_view text, float x,
               float baseline, const TextStyle &style);
    float text(const Font &font, std::uint32_t font_texture, std::string_view text, float x,
               float baseline, float size, Color color, Align align = Align::left);

    // ---- state ----
    void push_clip(const Rect &r); // intersected with the current clip
    void pop_clip();
    // Scales about (origin_x, origin_y), then translates; composes with the
    // current transform. Used for zooms, slides and fades.
    void push_transform(float scale, float origin_x, float origin_y, float dx, float dy);
    void pop_transform();
    void push_opacity(float opacity); // multiplies every colour's alpha
    void pop_opacity();
    float opacity() const
    {
        return opacity_;
    }

    const std::vector<Instance> &instances() const
    {
        return instances_;
    }
    const std::vector<Run> &runs() const
    {
        return runs_;
    }
    // The layout check's record of every line of text (off unless asked for: the console never
    // turns it on).
    void record_text(bool on)
    {
        record_text_ = on;
    }
    const std::vector<TextBox> &text_boxes() const
    {
        return text_boxes_;
    }
    // What is drawn from here on is `role` (Role::none ends it); a new block of lines with
    // Role::block. Only kept while recording.
    void set_role(Role role);
    const std::vector<RoleSpan> &role_spans() const
    {
        return role_spans_;
    }
    // Where a highlight or a list's arrow was drawn (what is seen of it). Only kept while recording.
    void note(Noted what, const Rect &r);
    const std::vector<Note> &notes() const
    {
        return notes_;
    }

  private:
    struct Transform
    {
        float scale = 1.0f;
        float dx = 0.0f;
        float dy = 0.0f;
    };

    Instance &append(std::uint32_t texture, std::uint32_t second = 0);
    Instance &box(Shape shape, const Rect &r, float radius, Color first, Color second);
    void facet(const Point &a, const Point &b, const Point &c, int outer, Color fill);
    std::vector<int> left_; // polygon(): the corners not cut off yet
    Rect apply(const Rect &r) const;
    float apply_x(float x) const
    {
        return x * transform_.scale + transform_.dx;
    }
    float apply_y(float y) const
    {
        return y * transform_.scale + transform_.dy;
    }
    void set_color(float *out, Color c) const;
    float corner(float radius, const Rect &r) const; // as it is drawn: `corners`, and the scale

    std::vector<Instance> instances_;
    std::vector<Run> runs_;
    std::vector<Rect> clips_;
    std::vector<Transform> transforms_;
    std::vector<float> opacities_;
    Transform transform_;
    float opacity_ = 1.0f;
    std::vector<GlyphQuad> glyph_scratch_;
    int corners_cut_ = 0;
    float corners_grow_ = 1.0f;
    bool brushed_ = false;
    bool record_text_ = false;
    std::vector<TextBox> text_boxes_;
    std::vector<RoleSpan> role_spans_;
    std::vector<Note> notes_;
    Role role_ = Role::none;
    std::uint32_t role_first_ = 0;
    std::uint32_t group_ = 0;
};

// Letterboxes a virtual canvas into a surface: surface = virtual * scale + offset.
struct Viewport
{
    float scale = 1.0f;
    float offset_x = 0.0f;
    float offset_y = 0.0f;
};
Viewport fit_viewport(int surface_width, int surface_height, float virtual_width = 1920.0f,
                      float virtual_height = 1080.0f);

} // namespace pe::gfx
