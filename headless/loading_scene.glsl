// SPDX-License-Identifier: GPL-3.0-or-later
// The screen shown while a game loads: the step the start is at and a progress bar under it, drawn
// in this shader. Shared by both graphics backends, which add their own #version line, a
// definition of
//
//   uint loading_word(int index)  // kLoadingWords[index] (loading_glyphs.h)
//
// (the lettering: its lines, glyph boxes and distance-field atlas, handed to the shader at run
// time rather than baked into it, so the console compiles no tables), loading_text.glsl before this
// file, and a main().
//
//   vec3 loading_scene(vec2 pixel, vec2 size, float seconds, uint state[24])
//
// pixel has its origin at the bottom left; seconds counts from the start of loading. With 1000
// added to it nothing on the screen moves (Settings > Accessibility, reduced motion).
// state comes from hud.h (Loading::State): the step the start is at (1 to 4, 0 before the first),
// the progress in thousandths, the shaders built and their total, and the seconds the step has
// lasted. The bar is an estimate for most of the start, so it carries no percentage; the figures
// that are known are said in words under it: what the step is doing right now, the shaders built
// of their total while they are counted, and how long the step has lasted ("1,204 of 3,018
// shaders - 9 s"). While the game waits for a large file to be prepared (state[11]: the thousandths
// ready plus one) that line says so, with the percentage. A slow step gets a plain line under that.
//
// Layout, in design pixels of a picture 1080 rows high: one block at the bottom left, 120 in from
// the left edge: the four steps in a small row (capitals 13 high: a dim dot for those done, the
// accent's for the current one, a faint ring for those to come), the step's name (capitals 22),
// the bar (8 high, 720 long) 38 under its baseline, the line of what the step is doing (capitals
// 15, muted) under the bar, and the slow line under that; the app's name small at the top left.
// Near black and neutral, one accent (the bar's fill and the current step's dot), no glow.
//
// A start that failed or seems stuck (state[5], headless/boot_monitor.h) takes the steps' place in
// the same block: a short accent mark, what happened in the step name's place with why after it
// on the same baseline, smaller and lighter ("The game couldn't start because it ran out of
// memory", "The game seems stuck - no progress for 95 s"), the error code under it in the doing
// line's style ("Error code 2001-0103", when there is one), and lower, one quiet row of hints,
// each a button's drawn symbol and a word or two ("X Library - 57 s   [] Try again   ^ PS5 Home
// O Stay").
//
// A game that asks for more controllers than there are (state[5] 3, headless/pad_screen.h) has the
// same block over its own picture, which shows darkened around the block's panel (loading_cover):
// "This game needs 4 controllers", under it how many are connected (state[6] needed, state[7]
// connected) and how to add one, then the hints (Cross once there are enough, Circle).
//
// A game being closed (state[0] 5, hud.h Loading::Step::closing; state[4] the seconds since the
// press) takes the same place again: "Closing the game" in the step name's place with a turning
// accent arc before it, from the press until the launcher's first picture. No bar: how long the
// teardown takes is not known.

const vec3 kAccent = vec3(0.89, 0.23, 0.38); // the rose's petal-tip pink: the bar's fill, the current step
// The inks of the lettering: how strongly white each is laid over the backdrop (kInkStrength).
const int kInkBrand = 0, kInkStep = 1, kInkSlow = 2, kInkDoing = 3, kInkFigure = 4, kInkDone = 5, kInkNow = 6,
          kInkNext = 7;

float ink_strength(int ink)
{
    return ink == kInkBrand ? 0.36 : ink == kInkStep ? 0.94 : ink == kInkSlow ? 0.40 : ink == kInkDoing ? 0.52 :
           ink == kInkFigure ? 0.70 : ink == kInkDone ? 0.42 : ink == kInkNow ? 0.86 : 0.24;
}

float hash21(vec2 p)
{
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

// One texel of the atlas (loading_text.glsl), 0 to 1: 0.5 on a glyph's outline.
float atlas_texel(int x, int y)
{
    int at = y * kAtlasWidth + x;
    return float((loading_word(kAtlasAt + (at >> 2)) >> uint((at & 3) * 8)) & 0xffu) / 255.0;
}

// The atlas is read in one place only, at the end of loading_scene. The text is laid out first,
// which only decides which glyph, if any, this pixel falls in (a Pick), and what ink it gets.
struct Pick
{
    int glyph;   // -1: no text here
    int ink;
    vec2 st;     // where from the glyph's pen on the baseline, in texels (up positive)
    float texel; // pixels per texel
};

// How far a glyph moves the pen (advance: in texels), in pixels.
float pen_step(float advance, float cap, float tracking)
{
    return advance * cap / kGlyphCap + tracking * cap;
}

// A line's glyph `i`: its index (-1: a space) and advance in texels.
uint line_word(int line, int i)
{
    return loading_word(kTextAt + int(loading_word(kLineAt + line) & 0xffffu) + i);
}
int line_length(int line)
{
    return int(loading_word(kLineAt + line) >> 16);
}
int word_glyph(uint word)
{
    uint glyph = word & 0xffu;
    return glyph == 0xffu ? -1 : int(glyph);
}
float word_advance(uint word)
{
    return float(word >> 8) / 256.0;
}

// Takes the pixel for this glyph when it lies between the glyph's pen and the next one.
// at is where the pen stands (left end of the baseline), cap the height of a capital in pixels.
void pick_glyph(inout Pick pick, int glyph, float advance, int ink, vec2 pixel, vec2 at, float cap, float tracking)
{
    float texel = cap / kGlyphCap;
    float step = pen_step(advance, cap, tracking);
    if (pixel.x < at.x - 0.5 * tracking * cap || pixel.x >= at.x + step - 0.5 * tracking * cap)
        return;
    pick.glyph = glyph;
    pick.ink = ink;
    pick.st = (pixel - at) / texel;
    pick.texel = texel;
}

// A line of text with the left end of its baseline at `at`.
void pick_line(inout Pick pick, int line, int ink, vec2 pixel, vec2 at, float cap, float tracking)
{
    if (pixel.y < at.y - 0.6 * cap || pixel.y > at.y + 1.4 * cap || pixel.x < at.x - cap)
        return;
    float pen = at.x;
    int count = line_length(line);
    for (int i = 0; i < count; ++i)
    {
        uint word = line_word(line, i);
        int glyph = word_glyph(word);
        if (glyph >= 0)
            pick_glyph(pick, glyph, word_advance(word), ink, pixel, vec2(pen, at.y), cap, tracking);
        pen += pen_step(word_advance(word), cap, tracking);
    }
}

// A line of text from the pen on; the pen then stands after it.
void pick_text(inout Pick pick, int line, int ink, vec2 pixel, inout float pen, float y, float cap, float tracking)
{
    int count = line_length(line);
    for (int i = 0; i < count; ++i)
    {
        uint word = line_word(line, i);
        int glyph = word_glyph(word);
        if (glyph >= 0)
            pick_glyph(pick, glyph, word_advance(word), ink, pixel, vec2(pen, y), cap, tracking);
        pen += pen_step(word_advance(word), cap, tracking);
    }
}

// A count from the pen on, its thousands parted by commas ("12,345"); the pen then stands after it.
// The digits are tabular (loading_text.glsl), so a count that grows does not shift what follows.
void pick_count(inout Pick pick, uint value, int ink, vec2 pixel, inout float pen, float y, float cap, float tracking)
{
    uint scale = 1u;
    int digits = 1;
    while (digits < 9 && value / scale >= 10u)
    {
        scale *= 10u;
        ++digits;
    }
    for (int i = digits - 1; i >= 0; --i)
    {
        int glyph = kDigit + int((value / scale) % 10u);
        pick_glyph(pick, glyph, kDigitAdvance, ink, pixel, vec2(pen, y), cap, tracking);
        pen += pen_step(kDigitAdvance, cap, tracking);
        if (i > 0 && i % 3 == 0)
        {
            pick_glyph(pick, kComma, kCommaAdvance, ink, pixel, vec2(pen, y), cap, tracking);
            pen += pen_step(kCommaAdvance, cap, tracking);
        }
        scale /= 10u;
    }
}

// The dot between a line's parts (" - "), drawn rather than baked: how much of the pixel it
// covers goes into `dot`; the pen then stands after it.
void pick_separator(inout float dot_cover, vec2 pixel, inout float pen, float y, float cap)
{
    pen += 0.60 * cap;
    float away = length(pixel - vec2(pen, y + 0.38 * cap));
    dot_cover = max(dot_cover, clamp(0.12 * cap - away + 0.5, 0.0, 1.0));
    pen += 0.60 * cap;
}

// A box with round ends: how much of a pixel it covers.
float pill(vec2 pixel, vec2 from, vec2 to, float radius)
{
    vec2 a = vec2(from.x + radius, 0.5 * (from.y + to.y));
    vec2 b = vec2(max(to.x - radius, a.x), a.y);
    float along = clamp(pixel.x, a.x, b.x);
    return clamp(radius - length(pixel - vec2(along, a.y)) + 0.5, 0.0, 1.0);
}

// A number of `digits` figures, zeros in front and no commas (an error code's halves); the pen
// then stands after it.
void pick_digits(inout Pick pick, uint value, int digits, int ink, vec2 pixel, inout float pen, float y, float cap,
                 float tracking)
{
    uint scale = 1u;
    for (int i = 1; i < digits; ++i)
        scale *= 10u;
    for (int i = 0; i < digits; ++i)
    {
        int glyph = kDigit + int((value / scale) % 10u);
        pick_glyph(pick, glyph, kDigitAdvance, ink, pixel, vec2(pen, y), cap, tracking);
        pen += pen_step(kDigitAdvance, cap, tracking);
        scale /= 10u;
    }
}

// The dash between an error code's halves ("2001-0103"), drawn: how much of the pixel it covers
// goes into `cover`; the pen then stands after it.
void pick_dash(inout float cover, vec2 pixel, inout float pen, float y, float cap)
{
    pen += 0.10 * cap;
    cover = max(cover, pill(pixel, vec2(pen, y + 0.30 * cap), vec2(pen + 0.46 * cap, y + 0.42 * cap), 0.06 * cap));
    pen += 0.56 * cap;
}

// A DualSense face button as the launcher's button hints draw it (widgets.cpp draw_pad): a thin,
// dim ring `size` across around `centre`, and inside it the button's symbol with a firmer stroke:
// the cross (0, Cross), the ring (1, Circle), the triangle (2, Triangle) or the square (3,
// Square). How much of the pixel the symbol covers goes into `cover`, the ring into `ring`.
void pick_button(inout float cover, inout float ring, vec2 pixel, vec2 centre, float size, int shape)
{
    vec2 d = pixel - centre;
    float r = 0.5 * size;
    float edge = 0.0286 * size; // half the ring's stroke (1.6 of 28 in the launcher)
    ring = max(ring, clamp(0.5 - (abs(length(d) - (r - edge)) - edge), 0.0, 1.0));
    float w = 0.0425 * size; // half the symbol's stroke (0.085 of the glyph in the launcher)
    float away;
    if (shape == 0)
    {
        // Two strokes from corner to corner of a box 0.34 of the glyph across.
        float half_length = 0.17 * size * 1.41421356;
        vec2 q = abs(vec2(d.x + d.y, d.x - d.y)) * 0.70710678;
        away = min(length(vec2(max(q.x - half_length, 0.0), q.y)), length(vec2(max(q.y - half_length, 0.0), q.x))) - w;
    }
    else if (shape == 1)
    {
        away = abs(length(d) - 0.21 * size) - w;
    }
    else if (shape == 3)
    {
        vec2 a = abs(d);
        away = abs(max(a.x, a.y) - 0.18 * size) - w;
    }
    else
    {
        // An equilateral triangle's outline, point up, its centroid on the ring's centre.
        float half_side = 0.23 * size;
        float k = 1.7320508;
        vec2 q = vec2(abs(d.x) - half_side, d.y + half_side / k);
        if (q.x + k * q.y > 0.0)
            q = vec2(q.x - k * q.y, -k * q.x - q.y) / 2.0;
        q.x -= clamp(q.x, -2.0 * half_side, 0.0);
        away = abs(length(q)) - w;
    }
    cover = max(cover, clamp(0.5 - away, 0.0, 1.0));
}

// One hint of the row under a notice, from the pen on, laid out as the launcher's hint bar is
// (a 28 glyph by 22 text there): the button, 1.8 capitals across and centred on the capitals'
// middle, then a gap of about four fifths of a capital, then what it does; the pen then stands
// after it.
void pick_hint(inout Pick pick, inout float cover, inout float ring, vec2 pixel, inout float pen, float y, float cap,
               int shape, int line)
{
    float size = 1.8 * cap;
    pick_button(cover, ring, pixel, vec2(pen + 0.5 * size, y + 0.5 * cap), size, shape);
    pen += size + 0.78 * cap;
    pick_text(pick, line, kInkDoing, pixel, pen, y, cap, 0.01);
}

// How much of the game's picture the scene covers: all of it, except for the screen that asks for
// controllers, a panel around its block with the rest of the picture darkened.
float loading_cover(vec2 pixel, vec2 size, float seconds, uint notice)
{
    if (notice != 3u)
        return 1.0;
    float unit = size.y / 1080.0;
    vec2 centre = vec2(560.0, 182.0) * unit;
    vec2 away = abs(pixel - centre) - vec2(484.0, 142.0) * unit + 16.0 * unit;
    float edge = length(max(away, vec2(0.0))) + min(max(away.x, away.y), 0.0) - 16.0 * unit;
    return mix(0.50, 0.94, clamp(0.5 - edge, 0.0, 1.0)) * smoothstep(0.0, 0.2, seconds);
}

vec3 loading_scene(vec2 pixel, vec2 size, float seconds, uint state[24])
{
    bool calm = seconds >= 1000.0;
    if (calm)
        seconds -= 1000.0;
    uint notice = state[5]; // 1: the start failed, 2: it seems stuck (the steps then give way)
    bool closing = state[0] == 5u; // the game is being closed (the steps and the bar give way)
    int step = notice != 0u || closing ? 0 : int(min(state[0], 4u));
    float progress = clamp(float(state[1]) / 1000.0, 0.0, 1.0);
    float unit = size.y / 1080.0; // one design pixel
    float left = 120.0 * unit;
    vec2 uv = pixel / size;
    Pick pick = Pick(-1, 0, vec2(0.0), 1.0);

    // ---- the backdrop: near black and neutral, a little lighter towards the top ----
    vec3 color = mix(vec3(0.012, 0.013, 0.016), vec3(0.030, 0.032, 0.038), smoothstep(0.0, 1.0, uv.y));
    color *= 1.0 - 0.30 * smoothstep(0.45, 1.05, length((uv - 0.5) * vec2(1.0, 1.15)));

    // ---- the name, small, top left ----
    if (notice != 3u)
        pick_line(pick, kLineBrand, kInkBrand, pixel, vec2(left, size.y - 132.0 * unit), 15.0 * unit, 0.02);

    // ---- above the step's name: the four steps in a small row, done, now and to come ----
    float list_y = 256.0 * unit;
    float list_cap = 13.0 * unit;
    if (step >= 1 && pixel.y > list_y - 0.6 * list_cap && pixel.y < list_y + 1.4 * list_cap)
    {
        float pen = left;
        for (int i = 1; i <= 4; ++i)
        {
            float away = length(pixel - vec2(pen + 3.5 * unit, list_y + 0.5 * list_cap));
            if (i < step)
                color = mix(color, vec3(1.0), 0.42 * clamp(3.5 * unit - away + 0.5, 0.0, 1.0));
            else if (i == step)
                color = mix(color, kAccent, clamp(3.5 * unit - away + 0.5, 0.0, 1.0));
            else
                color = mix(color, vec3(1.0), 0.26 * clamp(0.6 * unit - abs(away - 3.0 * unit) + 0.5, 0.0, 1.0));
            pen += 15.0 * unit;
            pick_text(pick, kLineListGame + i - 1, i < step ? kInkDone : i == step ? kInkNow : kInkNext, pixel, pen,
                      list_y, list_cap, 0.01);
            pen += 34.0 * unit;
        }
    }

    // ---- the step the start is at, over the bar ----
    if (step >= 1)
        pick_line(pick, step, kInkStep, pixel, vec2(left, 196.0 * unit), 22.0 * unit, 0.0);

    // ---- under the bar: what the step is doing right now, with its figures ----
    // "Loading code and files - 3 s", "1,204 of 3,018 shaders - 9 s", "Running the game to its first
    // picture - 214 shaders - 14 s": the shaders' count while they are counted, else the step's work in words,
    // then the seconds the step has lasted. "Preparing a large file - 37% - 12 s" while the game
    // waits for one.
    float doing_y = 112.0 * unit;
    float doing_cap = 15.0 * unit;
    float dot_cover = 0.0;
    if (step >= 1 && pixel.y > doing_y - 0.6 * doing_cap && pixel.y < doing_y + 1.4 * doing_cap)
    {
        float pen = left;
        float space = pen_step(kSpaceAdvance, doing_cap, 0.01);
        if (state[11] > 0u)
        {
            pick_text(pick, kLineDoingPrepare, kInkDoing, pixel, pen, doing_y, doing_cap, 0.01);
            pick_separator(dot_cover, pixel, pen, doing_y, doing_cap);
            pick_count(pick, min(state[11] - 1u, 1000u) / 10u, kInkFigure, pixel, pen, doing_y, doing_cap, 0.01);
            pick_text(pick, kLinePercent, kInkDoing, pixel, pen, doing_y, doing_cap, 0.01);
        }
        else if (step == 3 && state[3] > 0u)
        {
            pick_count(pick, state[2], kInkFigure, pixel, pen, doing_y, doing_cap, 0.01);
            pen += space;
            pick_text(pick, kLineOf, kInkDoing, pixel, pen, doing_y, doing_cap, 0.01);
            pen += space;
            pick_count(pick, state[3], kInkFigure, pixel, pen, doing_y, doing_cap, 0.01);
            pen += space;
            pick_text(pick, kLineShaders, kInkDoing, pixel, pen, doing_y, doing_cap, 0.01);
        }
        else
        {
            int doing = step == 1 ? kLineDoingGame : step == 2 ? kLineDoingGraphics : step == 3 ? kLineDoingCache
                                                                                              : kLineDoingStarting;
            pick_text(pick, doing, kInkDoing, pixel, pen, doing_y, doing_cap, 0.01);
            if (step == 4 && state[2] > 0u) // the shaders the running game has had made so far
            {
                pick_separator(dot_cover, pixel, pen, doing_y, doing_cap);
                pick_count(pick, state[2], kInkFigure, pixel, pen, doing_y, doing_cap, 0.01);
                pen += space;
                pick_text(pick, kLineShaders, kInkDoing, pixel, pen, doing_y, doing_cap, 0.01);
            }
        }
        pick_separator(dot_cover, pixel, pen, doing_y, doing_cap);
        pick_count(pick, state[4], kInkFigure, pixel, pen, doing_y, doing_cap, 0.01);
        pen += 0.22 * doing_cap;
        pick_text(pick, kLineSeconds, kInkDoing, pixel, pen, doing_y, doing_cap, 0.01);
    }

    // ---- a start that failed or seems stuck (state[5]): what happened, why, and what to do ----
    // state[6] the reason (1 svcBreak, 2 out of memory, 3 the game ended itself, 4 a fatal error,
    // 5 a crash), state[7] the error code's halves (2001 << 16 | 103), state[8] the seconds without
    // progress (stuck), state[9] where Cross goes (0 the launcher's home screen, 1 its library, 2
    // the PS5's home screen), state[10] the countdown's seconds plus one (0: no countdown).
    // Laid out as the steps are: the accent mark where their row is, the title in the step's
    // name's place and the reason after it (smaller, lighter, on its baseline), the error code in
    // the doing line's style where the bar is; then, lower and apart,
    // one row of hints (smaller and dimmer): Cross (where it goes, with the countdown's seconds
    // when there is one), Square (try again), Triangle (unless Cross goes to the PS5's home screen
    // already), Circle (keep waiting, or stay: stop the countdown).
    if (notice == 3u)
    {
        bool enough = state[7] >= state[6];
        float button_cover = 0.0;
        float button_ring = 0.0;
        color = mix(color, kAccent, pill(pixel, vec2(left, 288.0 * unit), vec2(left + 44.0 * unit, 294.0 * unit),
                                         3.0 * unit));
        float title_cap = 22.0 * unit;
        float cap = 15.0 * unit;
        float space = pen_step(kSpaceAdvance, cap, 0.01);
        float y = 234.0 * unit;
        if (pixel.y > y - 0.6 * title_cap && pixel.y < y + 1.4 * title_cap)
        {
            float pen = left;
            float title_space = pen_step(kSpaceAdvance, title_cap, 0.0);
            pick_text(pick, kLinePadsNeeds, kInkStep, pixel, pen, y, title_cap, 0.0);
            pen += title_space;
            pick_count(pick, state[6], kInkStep, pixel, pen, y, title_cap, 0.0);
            pen += title_space;
            pick_text(pick, kLinePadsControllers, kInkStep, pixel, pen, y, title_cap, 0.0);
        }
        y = 190.0 * unit;
        if (pixel.y > y - 0.6 * cap && pixel.y < y + 1.4 * cap)
        {
            float pen = left;
            pick_text(pick, kLinePadsConnected, kInkFigure, pixel, pen, y, cap, 0.01);
            pen += space;
            pick_count(pick, state[7], kInkStep, pixel, pen, y, cap, 0.01);
            pen += space;
            pick_text(pick, kLineOf, kInkFigure, pixel, pen, y, cap, 0.01);
            pen += space;
            pick_count(pick, state[6], kInkStep, pixel, pen, y, cap, 0.01);
        }
        if (enough)
        {
            pick_line(pick, kLinePadsEnough, kInkFigure, pixel, vec2(left, 150.0 * unit), cap, 0.01);
        }
        else
        {
            pick_line(pick, kLinePadsHow, kInkFigure, pixel, vec2(left, 150.0 * unit), cap, 0.01);
            pick_line(pick, kLinePadsUser, kInkDoing, pixel, vec2(left, 120.0 * unit), cap, 0.01);
        }
        float hint_cap = 13.0 * unit;
        y = 72.0 * unit;
        if (pixel.y > y - 0.6 * hint_cap && pixel.y < y + 1.4 * hint_cap)
        {
            float pen = left;
            if (enough)
            {
                pick_hint(pick, button_cover, button_ring, pixel, pen, y, hint_cap, 0, kLineHintContinue);
                pen += 2.6 * hint_cap;
            }
            pick_hint(pick, button_cover, button_ring, pixel, pen, y, hint_cap, 1, kLineHintBack);
        }
        color = mix(color, vec3(1.0), 0.30 * button_ring);
        color = mix(color, vec3(1.0), ink_strength(kInkFigure) * button_cover);
    }
    else if (notice != 0u)
    {
        uint place = state[9];
        bool counting = state[10] != 0u;
        float dash_cover = 0.0;
        float button_cover = 0.0;
        float button_ring = 0.0;
        color = mix(color, kAccent, pill(pixel, vec2(left, 254.0 * unit), vec2(left + 44.0 * unit, 260.0 * unit),
                                         3.0 * unit));
        float cap = 15.0 * unit;
        float space = pen_step(kSpaceAdvance, cap, 0.01);
        float title_cap = 22.0 * unit;
        float y = 196.0 * unit;
        if (pixel.y > y - 0.6 * title_cap && pixel.y < y + 1.4 * title_cap)
        {
            float pen = left;
            pick_text(pick, notice == 1u ? kLineFailTitle : kLineStuckTitle, kInkStep, pixel, pen, y, title_cap, 0.0);
            if (notice == 1u)
            {
                // "... because it ran out of memory": the sentence goes on, in the reason's size.
                uint why = state[6];
                int reason = why == 2u ? kLineReasonMemory : why == 3u ? kLineReasonExit : why == 4u ? kLineReasonFatal
                           : why == 5u ? kLineReasonCrash : kLineReasonBreak;
                pen += pen_step(kSpaceAdvance, title_cap, 0.0);
                pick_text(pick, reason, kInkDoing, pixel, pen, y, cap, 0.01);
            }
            else
            {
                pick_separator(dot_cover, pixel, pen, y, cap);
                pick_text(pick, kLineNoProgress, kInkDoing, pixel, pen, y, cap, 0.01);
                pen += space;
                pick_count(pick, state[8], kInkFigure, pixel, pen, y, cap, 0.01);
                pen += 0.22 * cap;
                pick_text(pick, kLineSeconds, kInkDoing, pixel, pen, y, cap, 0.01);
            }
        }
        y = 150.0 * unit;
        if (notice == 1u && state[7] != 0u && pixel.y > y - 0.6 * cap && pixel.y < y + 1.4 * cap)
        {
            float pen = left;
            pick_text(pick, kLineErrorCode, kInkDoing, pixel, pen, y, cap, 0.01);
            pen += space;
            pick_digits(pick, state[7] >> 16, 4, kInkFigure, pixel, pen, y, cap, 0.01);
            pick_dash(dash_cover, pixel, pen, y, cap);
            pick_digits(pick, state[7] & 0xffffu, 4, kInkFigure, pixel, pen, y, cap, 0.01);
        }
        float hint_cap = 13.0 * unit;
        float hint_gap = 2.6 * hint_cap; // between hints: several times the gap inside one
        y = 76.0 * unit;
        if (pixel.y > y - 0.6 * hint_cap && pixel.y < y + 1.4 * hint_cap)
        {
            float pen = left;
            pick_hint(pick, button_cover, button_ring, pixel, pen, y, hint_cap, 0,
                      place == 1u ? kLineHintLibrary : place == 2u ? kLineHintPs5Home : kLineHintHome);
            if (counting)
            {
                // The countdown, in the Cross hint: where the screen goes by itself, and when.
                pick_separator(dot_cover, pixel, pen, y, hint_cap);
                pick_count(pick, state[10] - 1u, kInkSlow, pixel, pen, y, hint_cap, 0.01);
                pen += 0.22 * hint_cap;
                pick_text(pick, kLineSeconds, kInkSlow, pixel, pen, y, hint_cap, 0.01);
            }
            pen += hint_gap;
            pick_hint(pick, button_cover, button_ring, pixel, pen, y, hint_cap, 3, kLineHintTryAgain);
            if (place != 2u)
            {
                pen += hint_gap;
                pick_hint(pick, button_cover, button_ring, pixel, pen, y, hint_cap, 2, kLineHintPs5Home);
            }
            if (notice == 2u || counting)
            {
                pen += hint_gap;
                pick_hint(pick, button_cover, button_ring, pixel, pen, y, hint_cap, 1, notice == 2u ? kLineHintKeepWaiting : kLineHintStay);
            }
        }
        color = mix(color, vec3(1.0), ink_strength(kInkFigure) * dash_cover);
        // The ring as dim as the launcher draws it (0.40 of its text against 0.92 for the symbol).
        color = mix(color, vec3(1.0), 0.30 * button_ring);
        color = mix(color, vec3(1.0), ink_strength(kInkFigure) * button_cover);
    }
    color = mix(color, vec3(1.0), ink_strength(kInkDoing) * dot_cover);

    // ---- a game being closed: a turning arc, then "Closing the game" ----
    if (closing && notice == 0u)
    {
        float title_cap = 22.0 * unit;
        float y = 196.0 * unit;
        float radius = 10.0 * unit;
        vec2 centre = vec2(left + radius, y + 0.5 * title_cap);
        vec2 d = pixel - centre;
        float ring = clamp(1.6 * unit - abs(length(d) - radius) + 0.5, 0.0, 1.0);
        if (ring > 0.0)
        {
            // A three-quarter arc whose head goes round once a second and a bit, fading to its
            // tail; a faint full ring under it. Reduced motion: the arc stands still.
            float turn = calm ? 0.0 : fract(seconds * 0.85);
            float angle = fract(atan(d.y, d.x) / 6.2831853);   // in turns, anticlockwise (rows count up)
            float behind = fract(turn + angle);                        // 0 at the head (going clockwise), 1 a turn behind it
            float arc = behind < 0.75 ? 1.0 - behind / 0.75 : 0.0;
            color = mix(color, vec3(1.0), 0.10 * ring);
            color = mix(color, kAccent, ring * arc);
        }
        pick_line(pick, kLineClosingTitle, kInkStep, pixel, vec2(left + 2.0 * radius + 16.0 * unit, y), title_cap, 0.0);
    }
    // Under that, once a step has lasted 20 seconds: that the start is still going, in words.
    if (step >= 1 && state[4] >= 20u)
        pick_line(pick, kLineSlow, kInkSlow, pixel, vec2(left, 76.0 * unit), 15.0 * unit, 0.01);

    // ---- the bar: a faint track and a flat accent fill with round ends (not with a notice) ----
    if (notice == 0u && !closing)
    {
        vec2 bar_from = vec2(left, 150.0 * unit);
        vec2 bar_to = vec2(left + 720.0 * unit, 158.0 * unit);
        float radius = 4.0 * unit;
        color = mix(color, vec3(1.0), 0.10 * pill(pixel, bar_from, bar_to, radius));
        float filled_to = mix(left + 2.0 * radius, bar_to.x, progress);
        float fill = pill(pixel, bar_from, vec2(filled_to, bar_to.y), radius);
        vec3 fill_color = kAccent;
        if (!calm)
        {
            // A soft light passing along the filled part now and then: the start has not stopped.
            float along = clamp((pixel.x - left) / max(filled_to - left, 1.0), 0.0, 1.0);
            float sweep = fract(seconds * 0.30) * 1.6 - 0.3;
            fill_color += vec3(0.14) * exp(-pow((along - sweep) * 6.0, 2.0));
        }
        color = mix(color, fill_color, fill);
    }

    // ---- the lettering: the one place the atlas is read ----
    if (pick.glyph >= 0)
    {
        // The glyph's box in the atlas (x, y: its top left; w, h) and where its left and bottom
        // edges lie from the pen (loading_text.glsl).
        uint place = loading_word(kGlyphAt + 2 * pick.glyph);
        uint shape = loading_word(kGlyphAt + 2 * pick.glyph + 1);
        ivec2 box = ivec2(place & 0xffffu, place >> 16);
        ivec2 extent = ivec2(shape & 0xffu, (shape >> 8) & 0xffu);
        vec2 st = pick.st - vec2(float(int((shape >> 16) & 0xffu) - 128), float(int(shape >> 24) - 128));
        if (st.x > 0.0 && st.y > 0.0 && st.x < float(extent.x) && st.y < float(extent.y))
        {
            // Bilinear between texel centres, rows counted from the box's top; the edges clamp
            // to the box (its border texels are all outside the ink).
            vec2 at = vec2(st.x, float(extent.y) - st.y) - 0.5;
            ivec2 i = ivec2(floor(at));
            vec2 f = at - vec2(i);
            ivec2 i0 = box + clamp(i, ivec2(0), extent - 1);
            ivec2 i1 = box + clamp(i + 1, ivec2(0), extent - 1);
            float value = mix(mix(atlas_texel(i0.x, i0.y), atlas_texel(i1.x, i0.y), f.x),
                              mix(atlas_texel(i0.x, i1.y), atlas_texel(i1.x, i1.y), f.x), f.y);
            // The distance in pixels decides the cover: one pixel of soft edge at any size.
            float cover = clamp((value - 0.5) * 2.0 * kGlyphSpread * pick.texel + 0.5, 0.0, 1.0);
            color = mix(color, vec3(1.0), ink_strength(pick.ink) * cover);
        }
    }

    // Arrive out of the dark; a little noise keeps the gradients from banding.
    color *= smoothstep(0.0, 0.5, seconds);
    color += (hash21(pixel + fract(seconds) * 61.0) - 0.5) / 255.0 * 1.4;
    return clamp(color, 0.0, 1.0);
}
