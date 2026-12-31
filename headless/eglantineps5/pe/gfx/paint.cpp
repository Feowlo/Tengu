// EglantinePS5 - Paint: what the painted looks' strokes, cut shapes and splats are made of.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/paint.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <vector>

namespace pe::gfx::paint
{

namespace
{

constexpr float kPi = 3.14159265f;

// A small generator of our own: the same strokes on every machine.
class Dice
{
  public:
    explicit Dice(std::uint32_t seed) : state_((seed * 2654435761u + 0x9e3779b9u) | 1u)
    {
        next();
        next();
    }
    float next() // 0 .. 1
    {
        state_ ^= state_ << 13;
        state_ ^= state_ >> 17;
        state_ ^= state_ << 5;
        return static_cast<float>(state_ >> 8) / 16777216.0f;
    }
    float between(float a, float b)
    {
        return a + (b - a) * next();
    }

  private:
    std::uint32_t state_;
};

float hash(int i, std::uint32_t seed)
{
    std::uint32_t h = static_cast<std::uint32_t>(i) * 374761393u + seed * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return static_cast<float>((h ^ (h >> 16)) >> 8) / 8388608.0f - 1.0f;
}

int wrapped(int i, int period)
{
    return period > 0 ? ((i % period) + period) % period : i;
}

// Smooth noise, -1 .. 1, one knot for each whole x; repeats after `period` knots (0: never).
float noise(float x, std::uint32_t seed, int period = 0)
{
    const float whole = std::floor(x);
    const int i = static_cast<int>(whole);
    float f = x - whole;
    f = f * f * (3.0f - 2.0f * f);
    return hash(wrapped(i, period), seed) * (1.0f - f) + hash(wrapped(i + 1, period), seed) * f;
}

std::uint8_t byte(float v)
{
    return static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// ---- the brush's ends ----

struct Ends
{
    std::uint32_t seed = 1;
    int fingers = 5;     // groups of bristles in 2.6 half widths
    float slant = 0.5f;  // the lower side runs further
    int gaps = 3;        // long gaps where the brush ran out
    float gap = 0.035f;  // their half width, of the brush's
    int passes = 1;      // a page is laid on in several
    float cap = 0.70f;   // how round the start is, of the brush's half width
    float rough = 0.10f; // and how ragged
};

void write_ends(std::uint8_t *row, const Ends &how)
{
    constexpr int kFine = 8; // made finer than it is kept, so a thin gap keeps its place
    constexpr int n = kSheetWidth * kFine;
    const auto at_of = [](int i) { return static_cast<std::size_t>(i); };
    const auto place = [](int i) { return ((static_cast<float>(i) + 0.5f) / static_cast<float>(n) - 0.5f) * 2.6f; };
    Dice dice(how.seed);
    std::vector<float> end(at_of(n), 0.0f), soft(at_of(n), 0.0f);
    // Lanes: groups of bristles that end together, no two neighbours alike.
    const auto lanes = [&](int count, float sharp, float weight) {
        std::vector<float> at, value;
        const float each = 2.6f / static_cast<float>(count);
        for (int i = 1; i < count; ++i)
            at.push_back(-1.3f + each * (static_cast<float>(i) + dice.between(-0.36f, 0.36f)));
        for (int i = 0; i < count; ++i)
        {
            float v = dice.next();
            if (i > 0 && std::fabs(v - value.back()) < 0.25f)
                v = std::fmod(v + 0.5f, 1.0f);
            value.push_back(v);
        }
        for (int i = 0; i < n; ++i)
        {
            const float s = place(i);
            float v = value[0], w = value[0];
            for (std::size_t k = 0; k < at.size(); ++k)
            {
                v += (value[k + 1] - value[k]) * 0.5f * (1.0f + std::tanh((s - at[k]) * sharp));
                w += (value[k + 1] - value[k]) * 0.5f * (1.0f + std::tanh((s - at[k]) * sharp * 0.3f));
            }
            end[at_of(i)] += weight * v;
            soft[at_of(i)] += weight * w;
        }
    };
    // More of them on a wider brush: as sharp in px.
    const float per = static_cast<float>(how.fingers) / 5.0f;
    lanes(how.fingers, 46.0f * per, 0.60f);
    lanes(how.fingers * 3, 60.0f * per, 0.26f);
    float least = 10.0f;
    for (int i = 0; i < n; ++i)
    {
        const float s = place(i);
        float more = 0.10f * noise(s * static_cast<float>(how.fingers) * 5.0f + 9.0f, how.seed + 42u) - 0.28f * how.slant * s +
                     0.30f * s * s * s * s;
        if (how.passes > 1)
        {
            // Each pass has a length of its own, and its long sides run dry first.
            const float at = (s + 1.0f) * 0.5f * static_cast<float>(how.passes);
            const int pass = std::clamp(static_cast<int>(std::floor(at)), 0, how.passes - 1);
            const float in = std::clamp(at - static_cast<float>(pass), 0.0f, 1.0f) * 2.0f - 1.0f;
            more += 0.10f * hash(pass, how.seed + 90u) + 0.25f * in * in * in * in;
        }
        end[at_of(i)] += more;
        soft[at_of(i)] += more;
        if (std::fabs(s) < 1.0f)
            least = std::min(least, end[at_of(i)]);
    }
    for (int i = 0; i < n; ++i)
    {
        end[at_of(i)] = std::max(0.0f, end[at_of(i)] - least);
        soft[at_of(i)] = std::max(0.0f, soft[at_of(i)] - least);
    }
    // The gaps: pointed where they start, as wide as they get at the end.
    for (int g = 0; g < how.gaps; ++g)
    {
        const float at = dice.between(-0.80f, 0.80f), half = how.gap * dice.between(0.6f, 1.5f), deep = dice.between(0.35f, 0.80f);
        for (int i = 0; i < n; ++i)
            if (const float off = std::fabs(place(i) - at) / half; off < 1.0f)
                end[at_of(i)] += deep * (1.0f - std::pow(off, 1.4f));
    }
    // Words may lie up to 1.12 dry lengths before the end: no gap starts earlier (but at the brush's edges).
    for (int i = 0; i < n; ++i)
        if (float &e = end[at_of(i)]; std::fabs(place(i)) < 0.86f && e > 0.75f)
            e = 0.75f + 0.37f * std::tanh((e - 0.75f) / 0.37f);
    for (int x = 0; x < kSheetWidth; ++x)
    {
        float e = 0.0f, w = 0.0f;
        for (int k = 0; k < kFine; ++k)
        {
            e += end[at_of(x * kFine + k)] / static_cast<float>(kFine);
            w += soft[at_of(x * kFine + k)] / static_cast<float>(kFine);
        }
        const int before = std::max(0, x * kFine - kFine / 2), after = std::min(n - 1, x * kFine + kFine + kFine / 2);
        const float slope = (end[at_of(after)] - end[at_of(before)]) / (place(after) - place(before));
        // The start: round and ragged, one bump for each pass.
        const float s = place(x * kFine + kFine / 2);
        float round = 10.0f;
        for (int p = 0; p < how.passes; ++p)
        {
            const float wide = how.passes > 1 ? 1.22f / static_cast<float>(how.passes) : 1.0f;
            const float mid = -1.0f + 2.0f * (static_cast<float>(p) + 0.5f) / static_cast<float>(how.passes);
            const float off = std::min(1.0f, std::fabs(s - mid) / wide);
            float bump = how.cap * (1.0f - std::pow(std::max(0.0f, 1.0f - std::pow(off, 2.4f)), 1.0f / 2.4f));
            if (how.passes > 1)
                bump += 0.3f * how.rough * (1.0f + hash(p, how.seed + 7u));
            round = std::min(round, bump);
        }
        const float many = static_cast<float>(how.passes) * (how.fingers > 7 ? 1.8f : 1.0f);
        round += how.rough * (noise(s * 2.3f * many + 5.0f, how.seed + 5u) + 0.5f * noise(s * 6.0f * many + 5.0f, how.seed + 6u) + 1.5f);
        std::uint8_t *out = row + at_of(x) * 4;
        out[0] = byte(e / 1.5f);
        out[1] = byte(w / 1.5f);
        out[2] = byte(round / (how.cap + how.rough * 3.6f));
        out[3] = byte(0.5f + slope / 80.0f);
    }
}

// Noise that repeats over the sheet's width with `knots` knots.
float round_noise(int x, int knots, std::uint32_t seed)
{
    return noise(static_cast<float>(x) * static_cast<float>(knots) / static_cast<float>(kSheetWidth), seed, knots);
}

// A polyline cut by hand: long pieces, each a little wrong, some started again a little off.
void write_cut(std::uint8_t *row, int channel, std::uint32_t seed)
{
    struct Knot
    {
        float at, value;
    };
    Dice dice(seed);
    std::vector<Knot> knots;
    float side = 1.0f;
    constexpr int kPieces = 8; // about 256 px each
    constexpr float kWidth = static_cast<float>(kSheetWidth);
    for (int i = 0; i < kPieces; ++i)
    {
        const float at = (static_cast<float>(i) + 0.5f + dice.between(-0.3f, 0.3f)) * kWidth / static_cast<float>(kPieces);
        side = -side;
        const float value = side * dice.between(0.5f, 1.2f);
        knots.push_back({at, value});
        if (dice.next() < 0.4f)
            knots.push_back({at + 2.6f, value - side * 1.3f});
    }
    for (int x = 0; x < kSheetWidth; ++x)
    {
        const float at = static_cast<float>(x) + 0.5f;
        // The knots before and after it, round the sheet's end.
        Knot from{knots.back().at - kWidth, knots.back().value}, to = knots.front();
        for (std::size_t k = 0; k < knots.size() && knots[k].at <= at; ++k)
        {
            from = knots[k];
            to = k + 1 < knots.size() ? knots[k + 1] : Knot{knots.front().at + kWidth, knots.front().value};
        }
        const float part = std::clamp((at - from.at) / std::max(0.01f, to.at - from.at), 0.0f, 1.0f);
        row[static_cast<std::size_t>(x) * 4 + static_cast<std::size_t>(channel)] =
            byte(0.5f + (from.value + (to.value - from.value) * part) * 0.25f);
    }
}

} // namespace

Image sheet()
{
    Image out;
    out.width = kSheetWidth;
    out.height = kSheetRows;
    out.rgba.assign(static_cast<std::size_t>(kSheetWidth) * kSheetRows * 4, 128);
    const auto row = [&](int y) { return out.rgba.data() + static_cast<std::size_t>(y) * kSheetWidth * 4; };
    const auto seed = [](int base, int i) { return static_cast<std::uint32_t>(base + 37 * i); };
    const auto ends = [&](int first, int count, int base, Ends how, int fingers) {
        for (int i = 0; i < count; ++i)
        {
            how.seed = seed(base, i);
            how.fingers = fingers + i % 2;
            write_ends(row(first + i), how);
        }
    };
    Ends how;
    ends(kEndsSmall, kEndsSmallCount, 90, how, 5);
    how.slant = 0.3f, how.gaps = 4, how.gap = 0.02f, how.cap = 0.35f;
    ends(kEndsWide, kEndsWideCount, 24, how, 9);
    how.slant = 0.2f, how.gaps = 7, how.gap = 0.012f, how.cap = 0.20f, how.rough = 0.028f, how.passes = 3;
    ends(kEndsTall, kEndsTallCount, 411, how, 17);
    how = Ends{};
    how.gaps = 1, how.gap = 0.08f;
    ends(kEndsThin, kEndsThinCount, 71, how, 3);
    for (int i = 0; i < kSidesCount; ++i)
    {
        std::uint8_t *p = row(kSides + i);
        const std::uint32_t s = seed(700, i);
        for (int x = 0; x < kSheetWidth; ++x, p += 4)
        {
            // Knots 2.6, 0.7 and 0.22 half widths apart.
            const auto side = [&](std::uint32_t k) {
                return round_noise(x, 16, s + k) * 0.65f + round_noise(x, 58, s + k + 1u) * 0.25f + round_noise(x, 186, s + k + 2u) * 0.10f;
            };
            p[0] = byte(0.5f + 0.5f * side(1u));
            p[1] = byte(0.5f + 0.5f * side(5u));
            p[2] = byte(0.5f + 0.5f * round_noise(x, 13, s + 9u));
            p[3] = byte(0.5f + 0.5f * round_noise(x, 24, s + 10u));
        }
    }
    std::uint8_t *p = row(kRidges);
    for (int x = 0; x < kSheetWidth; ++x, p += 4)
    {
        // A ridge, and the light on its side.
        const auto lit = [x](const auto &ridge) {
            const float side = ridge(wrapped(x + 2, kSheetWidth)) - ridge(wrapped(x - 2, kSheetWidth));
            return ridge(x) + 0.9f * std::clamp(side * 1.6f, -1.0f, 1.0f);
        };
        p[0] = byte(0.5f + 0.5f * lit([](int i) { return round_noise(i, 38, 21u) * 0.4f + round_noise(i, 205, 23u) * 0.3f; }));
        p[3] = byte(0.5f + 0.5f * lit([](int i) { return round_noise(i, 97, 22u) * 0.4f; }));
        p[1] = byte(0.5f + 0.5f * (round_noise(x, 15, 25u) * 0.5f + round_noise(x, 43, 26u) * 0.33f + round_noise(x, 107, 27u) * 0.17f));
        p[2] = byte(0.5f + 0.5f * (round_noise(x, 12, 28u) * 0.5f + round_noise(x, 36, 29u) * 0.3f + round_noise(x, 102, 30u) * 0.2f));
    }
    for (int i = 0; i < kCutsCount; ++i)
        for (int channel = 0; channel < 4; ++channel)
            write_cut(row(kCuts + i), channel, seed(300 + 11 * channel, i));
    return out;
}

Image splats()
{
    constexpr int n = 192;
    Image out;
    out.width = out.height = n;
    out.rgba.resize(static_cast<std::size_t>(n) * n * 4);
    struct Drop
    {
        float x, y, r;
    };
    struct Arm
    {
        float angle = 0.0f, length = 0.0f, width = 0.1f;
    };
    for (int which = 0; which < kSplats; ++which)
    {
        static constexpr float kWay[kSplats] = {2.75f, -0.7f, 1.0f, 100.0f}; // (100: all round)
        static constexpr int kArms[kSplats] = {12, 11, 10, 10};
        const float way = kWay[which];
        const bool thrown = way < 10.0f;
        Dice dice(static_cast<std::uint32_t>(23 + which * 6));
        constexpr float r = 0.24f; // of the picture's width
        const int arms = kArms[which];
        std::array<float, 7> wobble{};
        for (float &w : wobble)
            w = dice.between(-1.0f, 1.0f);
        std::array<Arm, 12> arm{};
        std::vector<Drop> drops;
        for (int i = 0; i < arms; ++i)
        {
            Arm &a = arm[static_cast<std::size_t>(i)];
            a.angle = (static_cast<float>(i) + dice.between(-0.3f, 0.3f)) / static_cast<float>(arms) * 2.0f * kPi;
            a.length = r * dice.between(0.12f, 0.62f);
            if (thrown)
                a.length *= 0.45f + 0.9f * std::max(0.0f, std::cos(a.angle - way));
            a.width = dice.between(0.085f, 0.15f);
            const float tip = r * 0.62f + a.length, q = r * dice.between(0.05f, 0.10f);
            drops.push_back({std::cos(a.angle) * (tip - q * 0.3f), std::sin(a.angle) * (tip - q * 0.3f), q});
        }
        for (int i = 0; i < 7; ++i)
        {
            static constexpr float kSizes[4] = {0.05f, 0.07f, 0.09f, 0.13f};
            const float spread = (dice.next() + dice.next() + dice.next() - 1.5f) * 1.2f;
            const float angle = thrown ? way + spread : arm[static_cast<std::size_t>(i % arms)].angle + dice.between(-0.1f, 0.1f);
            const float q = r * kSizes[static_cast<std::size_t>(std::min(3.0f, dice.next() * 4.0f))], far = r * dice.between(1.2f, 1.75f);
            drops.push_back({std::cos(angle) * far, std::sin(angle) * far, q});
        }
        const auto reach = [&](float at) {
            const float turn = (at + kPi) / (2.0f * kPi) * 7.0f;
            const int k = static_cast<int>(std::floor(turn));
            const float f = turn - static_cast<float>(k);
            float far = r * 0.62f + r * 0.07f * (wobble[static_cast<std::size_t>(wrapped(k, 7))] * (1.0f - f) +
                                                wobble[static_cast<std::size_t>(wrapped(k + 1, 7))] * f);
            for (int i = 0; i < arms; ++i)
            {
                const Arm &a = arm[static_cast<std::size_t>(i)];
                const float off = std::fabs(std::remainder(at - a.angle, 2.0f * kPi)) / a.width;
                if (off < 5.0f)
                    far += a.length * std::exp(-std::pow(off, 1.6f));
            }
            return far;
        };
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
            {
                const float px = (static_cast<float>(x) + 0.5f) / n - 0.5f, py = (static_cast<float>(y) + 0.5f) / n - 0.5f;
                const float away = std::hypot(px, py), angle = std::atan2(py, px);
                const float steep = (reach(angle + 0.02f) - reach(angle - 0.02f)) / 0.04f / std::max(away, 0.02f);
                float d = (reach(angle) - away) / std::sqrt(1.0f + steep * steep);
                for (const Drop &drop : drops)
                {
                    // Where two meet they run together, as wet paint does.
                    constexpr float kMelt = 0.012f;
                    const float e = drop.r - std::hypot(px - drop.x, py - drop.y);
                    const float h = std::clamp(0.5f + 0.5f * (d - e) / kMelt, 0.0f, 1.0f);
                    d = e + (d - e) * h + kMelt * h * (1.0f - h);
                }
                out.rgba[(static_cast<std::size_t>(y) * n + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(which)] =
                    byte(0.5f + 0.5f * d / kSplatRange);
            }
    }
    return out;
}

// ---------------------------------------------------------------- colours

namespace
{

float linear(float v)
{
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}
float encoded(float v)
{
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}
float degrees_of(float a, float b)
{
    const float h = std::atan2(b, a) * 180.0f / kPi;
    return h < 0.0f ? h + 360.0f : h;
}
float hue_apart(float a, float b)
{
    const float d = std::fmod(std::fabs(a - b), 360.0f);
    return d > 180.0f ? 360.0f - d : d;
}

// Linear light of an OKLab colour, not clipped.
void lab_to_linear(const Lab &c, float rgb[3])
{
    const auto cube = [](float v) { return v * v * v; };
    const float l = cube(c.l + 0.3963377774f * c.a + 0.2158037573f * c.b);
    const float m = cube(c.l - 0.1055613458f * c.a - 0.0638541728f * c.b);
    const float s = cube(c.l - 0.0894841775f * c.a - 1.2914855480f * c.b);
    rgb[0] = 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    rgb[1] = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    rgb[2] = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
}

} // namespace

Lab to_lab(Color c)
{
    const float r = linear(c.r), g = linear(c.g), b = linear(c.b);
    const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    return {0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s, 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
            0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s};
}

Color from_lab(Lab c)
{
    float rgb[3];
    lab_to_linear(c, rgb);
    const auto shown = [&rgb] {
        return std::min({rgb[0], rgb[1], rgb[2]}) >= -0.0005f && std::max({rgb[0], rgb[1], rgb[2]}) <= 1.0005f;
    };
    if (!shown())
    {
        const Lab full = c;
        float low = 0.0f, high = 1.0f;
        for (int i = 0; i < 12; ++i)
        {
            const float mid = (low + high) * 0.5f;
            c.a = full.a * mid;
            c.b = full.b * mid;
            lab_to_linear(c, rgb);
            (shown() ? low : high) = mid;
        }
        c.a = full.a * low;
        c.b = full.b * low;
        lab_to_linear(c, rgb);
    }
    const auto out = [](float v) { return std::clamp(encoded(std::clamp(v, 0.0f, 1.0f)), 0.0f, 1.0f); };
    return {out(rgb[0]), out(rgb[1]), out(rgb[2]), 1.0f};
}

Color from_lch(float lightness, float chroma, float degrees)
{
    const float h = degrees * kPi / 180.0f;
    return from_lab({lightness, chroma * std::cos(h), chroma * std::sin(h)});
}

float hue_of(Color c)
{
    const Lab q = to_lab(c);
    return degrees_of(q.a, q.b);
}

float chroma_of(Color c)
{
    const Lab q = to_lab(c);
    return std::hypot(q.a, q.b);
}

float light_of(Color c)
{
    return 0.2126f * linear(c.r) + 0.7152f * linear(c.g) + 0.0722f * linear(c.b);
}

float contrast(Color a, Color b)
{
    const float x = light_of(a), y = light_of(b);
    return (std::max(x, y) + 0.05f) / (std::min(x, y) + 0.05f);
}

Color against(Color c, Color ink, float ratio)
{
    const Lab from = to_lab(c);
    const bool darker = light_of(ink) > 0.18f;
    Color out = c;
    for (int i = 1; i <= 60 && contrast(out, ink) < ratio; ++i)
    {
        const float t = static_cast<float>(i) / 60.0f;
        Lab q = from;
        q.l = darker ? from.l * (1.0f - t) : from.l + (1.0f - from.l) * t;
        out = from_lab(q);
    }
    out.a = c.a;
    return out;
}

// ---------------------------------------------------------------- the colour rule

namespace
{

constexpr int kWide = 160, kTall = 90;
constexpr float kPixel = 1920.0f / static_cast<float>(kWide); // of the screen

using Field = std::vector<float>;

// A Gaussian of `sigma` screen px, the edges held.
void blur(Field &field, float sigma)
{
    sigma /= kPixel;
    const int reach = std::max(1, static_cast<int>(sigma * 3.0f + 0.5f));
    std::vector<float> weight(static_cast<std::size_t>(reach) + 1);
    float sum = 0.0f;
    for (int i = 0; i <= reach; ++i)
    {
        const float w = std::exp(-0.5f * static_cast<float>(i * i) / (sigma * sigma));
        weight[static_cast<std::size_t>(i)] = w;
        sum += i == 0 ? w : 2.0f * w;
    }
    for (float &w : weight)
        w /= sum;
    Field line(static_cast<std::size_t>(std::max(kWide, kTall)));
    const auto pass = [&](int lines, int length, int step, int next) {
        for (int l = 0; l < lines; ++l)
        {
            float *p = field.data() + l * next;
            for (int i = 0; i < length; ++i)
                line[static_cast<std::size_t>(i)] = p[i * step];
            for (int i = 0; i < length; ++i)
            {
                float v = line[static_cast<std::size_t>(i)] * weight[0];
                for (int k = 1; k <= reach; ++k)
                    v += weight[static_cast<std::size_t>(k)] * (line[static_cast<std::size_t>(std::max(0, i - k))] +
                                                               line[static_cast<std::size_t>(std::min(length - 1, i + k))]);
                p[i * step] = v;
            }
        }
    };
    pass(kTall, kWide, 1, kWide);
    pass(kWide, kTall, kWide, 1);
}

// Dark yellow and dark orange read as mud: leaves lean to green, wood leans to red.
float leaned(float hue)
{
    static constexpr float kFrom[] = {0.0f, 30.0f, 60.0f, 80.0f, 96.0f, 112.0f, 135.0f, 200.0f, 360.0f};
    static constexpr float kTo[] = {0.0f, 20.0f, 38.0f, 56.0f, 116.0f, 135.0f, 148.0f, 208.0f, 360.0f};
    for (std::size_t i = 1; i < std::size(kFrom); ++i)
        if (hue <= kFrom[i])
            return kTo[i - 1] + (kTo[i] - kTo[i - 1]) * (hue - kFrom[i - 1]) / (kFrom[i] - kFrom[i - 1]);
    return hue;
}

// The hue a colour leads with: never the olive between brown and green, which is mud on a whole
// panel. `other`: the hue beside it, which it stays away from (-1: none).
float led_hue(float hue, float other)
{
    const float h = leaned(hue);
    if (h < 66.0f || h > 128.0f)
        return h;
    constexpr float kBrown = 60.0f, kGreen = 138.0f;
    const float wanted = h < 104.0f ? kBrown : kGreen, instead = h < 104.0f ? kGreen : kBrown;
    return other >= 0.0f && hue_apart(wanted, other) < 25.0f ? instead : wanted;
}

struct Melted
{
    Field l, a, b;
};

// The picture's colours run together, the colourful ones counting more.
Melted melted(const std::vector<Lab> &q, float first, float second)
{
    const std::size_t count = q.size();
    Field weight(count);
    Melted m{Field(count), Field(count), Field(count)};
    for (std::size_t i = 0; i < count; ++i)
    {
        weight[i] = 0.012f + std::hypot(q[i].a, q[i].b);
        m.l[i] = q[i].l * weight[i];
        m.a[i] = q[i].a * weight[i];
        m.b[i] = q[i].b * weight[i];
    }
    for (Field *f : {&weight, &m.l, &m.a, &m.b})
        blur(*f, first);
    for (std::size_t i = 0; i < count; ++i)
    {
        const float a = m.a[i] / weight[i], b = m.b[i] / weight[i];
        const float h = leaned(degrees_of(a, b)) * kPi / 180.0f;
        // (A grey place stays quiet: no colour is made up for it.)
        const float own = std::hypot(a, b), c = own < 0.02f ? own : std::clamp(own, 0.05f, 0.13f);
        m.l[i] /= weight[i];
        m.a[i] = c * std::cos(h);
        m.b[i] = c * std::sin(h);
    }
    for (Field *f : {&m.l, &m.a, &m.b})
        blur(*f, second);
    return m;
}

struct Limits
{
    float dark, light; // OKLab lightness
    float gain;        // of the chroma
    float least, most; // which is kept between
    float fall;        // lighter at the top, darker at the foot
};

// Writes one coat: the upper or the lower half of Coats::picture.
void write_coat(Image &out, int part, const Melted &m, const Limits &how)
{
    for (int y = 0; y < kTall; ++y)
        for (int x = 0; x < kWide; ++x)
        {
            const std::size_t i = static_cast<std::size_t>(y * kWide + x);
            const float c = std::hypot(m.a[i], m.b[i]);
            const float k = c < 0.012f ? 1.0f : std::clamp(c * how.gain, how.least, how.most) / c;
            Lab q{how.dark + (how.light - how.dark) * std::clamp((m.l[i] - 0.45f) / 0.5f, 0.0f, 1.0f) +
                      how.fall * (1.0f - 2.0f * static_cast<float>(y) / static_cast<float>(kTall - 1)),
                  m.a[i] * k, m.b[i] * k};
            Color shown = from_lab(q);
            // Words come first: never lighter than they can stand on.
            for (int step = 0; step < 40 && light_of(shown) > kPaintLight; ++step)
            {
                q.l -= 0.006f;
                shown = from_lab(q);
            }
            std::uint8_t *p = out.rgba.data() + static_cast<std::size_t>((y + part * kTall) * kWide + x) * 4;
            p[0] = byte(shown.r);
            p[1] = byte(shown.g);
            p[2] = byte(shown.b);
            p[3] = 255;
        }
}

struct Group
{
    float a = 0.0f, b = 0.0f;
    float share = 0.0f; // of the pixels looked at, that are near its hue
    float score = 0.0f; // large and colourful
};

// The colours of some pixels in six groups (k-means over a and b, the same every time).
std::array<Group, 6> groups(const std::vector<Lab> &pixels)
{
    std::array<Group, 6> g{};
    if (pixels.empty())
        return g;
    const float all = static_cast<float>(pixels.size());
    // Where they start: the mean, then always the pixel farthest from those there are.
    for (const Lab &q : pixels)
    {
        g[0].a += q.a / all;
        g[0].b += q.b / all;
    }
    const auto apart = [](const Lab &q, const Group &c) { return (q.a - c.a) * (q.a - c.a) + (q.b - c.b) * (q.b - c.b); };
    for (std::size_t k = 1; k < g.size(); ++k)
    {
        float most = -1.0f;
        for (std::size_t i = 0; i < pixels.size(); i += 7)
        {
            float least = 100.0f;
            for (std::size_t j = 0; j < k; ++j)
                least = std::min(least, apart(pixels[i], g[j]));
            if (least > most)
            {
                most = least;
                g[k].a = pixels[i].a;
                g[k].b = pixels[i].b;
            }
        }
    }
    for (int round = 0; round < 12; ++round)
    {
        std::array<float, 6> a{}, b{}, n{};
        for (const Lab &q : pixels)
        {
            std::size_t best = 0;
            for (std::size_t k = 1; k < g.size(); ++k)
                if (apart(q, g[k]) < apart(q, g[best]))
                    best = k;
            a[best] += q.a;
            b[best] += q.b;
            n[best] += 1.0f;
        }
        for (std::size_t k = 0; k < g.size(); ++k)
            if (n[k] > 0.0f)
            {
                g[k].a = a[k] / n[k];
                g[k].b = b[k] / n[k];
            }
    }
    // A colour's share is everything of about its hue: three greens are one green.
    for (Group &c : g)
    {
        const float hue = degrees_of(c.a, c.b);
        float near = 0.0f;
        for (const Lab &q : pixels)
            if (std::hypot(q.a, q.b) > 0.03f && hue_apart(degrees_of(q.a, q.b), hue) < 25.0f)
                near += 1.0f;
        c.share = near / all;
        c.score = std::pow(c.share, 0.6f) * std::hypot(c.a, c.b);
    }
    return g;
}

// The colour that leads in a part of the screen: large and colourful, at least 15 % of it, and away
// from `other` (that of the panel beside it).
Group leading_in(const std::vector<Lab> &q, const Rect &part, const Group *other)
{
    std::vector<Lab> pixels;
    const int x0 = static_cast<int>(part.x / kPixel), x1 = static_cast<int>((part.x + part.w) / kPixel);
    const int y0 = static_cast<int>(part.y / kPixel), y1 = static_cast<int>((part.y + part.h) / kPixel);
    for (int y = y0; y < std::min(y1, kTall); ++y)
        for (int x = x0; x < std::min(x1, kWide); ++x)
            pixels.push_back(q[static_cast<std::size_t>(y * kWide + x)]);
    const std::array<Group, 6> all = groups(pixels);
    Group best;
    for (const float least : {0.15f, 0.0f}) // (nothing that large: whatever there is)
    {
        float most = 0.0f;
        for (const Group &g : all)
        {
            const float score = g.score * (other != nullptr ? std::hypot(g.a - other->a, g.b - other->b) : 1.0f);
            if (g.share >= least && score > most)
            {
                most = score;
                best = g;
            }
        }
        if (most > 0.0f)
            break;
    }
    return best;
}

// The coat of one leading colour (its hue `hue`), `local` of it still the painting's where it is.
Melted led(const Melted &m, const Group &lead, float hue, float local)
{
    Melted out = m;
    const float own = std::hypot(lead.a, lead.b);
    const float h = hue * kPi / 180.0f, c = own < 0.02f ? own : std::clamp(own, 0.08f, 0.12f);
    for (std::size_t i = 0; i < out.a.size(); ++i)
    {
        out.a[i] = m.a[i] * local + (1.0f - local) * c * std::cos(h);
        out.b[i] = m.b[i] * local + (1.0f - local) * c * std::sin(h);
    }
    return out;
}

Color as_paint(const Group &g, float hue)
{
    return from_lch(0.40f, std::min(std::hypot(g.a, g.b), 0.10f), hue);
}

} // namespace

Coats coats(const Image &picture, Rule rule)
{
    Coats out;
    if (picture.empty())
        return out;
    const Image small = fill_resize(picture, kWide, kTall);
    std::vector<Lab> q(static_cast<std::size_t>(kWide * kTall));
    for (std::size_t i = 0; i < q.size(); ++i)
    {
        const std::uint8_t *p = small.rgba.data() + i * 4;
        const float r = static_cast<float>(p[0]) / 255.0f, g = static_cast<float>(p[1]) / 255.0f, b = static_cast<float>(p[2]) / 255.0f;
        // A little more colour than the painting has.
        const float grey = 0.3f * r + 0.59f * g + 0.11f * b;
        const auto more = [grey](float v) { return std::clamp(grey + (v - grey) * 1.05f, 0.0f, 1.0f); };
        q[i] = to_lab({more(r), more(g), more(b), 1.0f});
    }
    const Group list = leading_in(q, {0.0f, 170.0f, 860.0f, 780.0f}, nullptr);
    const Group details =
        leading_in(q, rule == Rule::led ? Rect{900.0f, 170.0f, 1000.0f, 780.0f} : Rect{900.0f, 560.0f, 1000.0f, 390.0f}, &list);
    const float list_hue = led_hue(degrees_of(list.a, list.b), -1.0f), details_hue = led_hue(degrees_of(details.a, details.b), list_hue);
    out.leading = as_paint(list, list_hue);
    out.details = as_paint(details, details_hue);
    out.picture.width = kWide;
    out.picture.height = 3 * kTall;
    out.picture.rgba.resize(static_cast<std::size_t>(kWide) * 3 * kTall * 4);
    const Melted soft = melted(q, 40.0f, 120.0f);
    if (rule == Rule::led)
    {
        const Limits how{0.325f, 0.41f, 1.3f, 0.05f, 0.095f, 0.022f};
        write_coat(out.picture, 0, led(soft, list, list_hue, 0.32f), how);
        write_coat(out.picture, 1, led(soft, details, details_hue, 0.32f), how);
        write_coat(out.picture, 2, led(soft, list, list_hue, 0.32f), how);
    }
    else
    {
        write_coat(out.picture, 0, melted(q, 30.0f, 110.0f), {0.33f, 0.41f, 1.5f, 0.03f, 0.105f, 0.0f});
        write_coat(out.picture, 1, led(soft, details, details_hue, 0.38f), {0.33f, 0.41f, 1.35f, 0.045f, 0.10f, 0.0f});
        write_coat(out.picture, 2, led(soft, list, list_hue, 0.40f), {0.33f, 0.41f, 1.35f, 0.045f, 0.10f, 0.0f});
    }
    return out;
}

Spread spread(const Image &cover)
{
    Spread out;
    if (cover.empty())
        return out;
    const Image small = fill_resize(cover, 48, 48);
    std::vector<Lab> pixels(48 * 48);
    for (std::size_t i = 0; i < pixels.size(); ++i)
    {
        const std::uint8_t *p = small.rgba.data() + i * 4;
        pixels[i] = to_lab({static_cast<float>(p[0]) / 255.0f, static_cast<float>(p[1]) / 255.0f, static_cast<float>(p[2]) / 255.0f, 1.0f});
    }
    const std::array<Group, 6> all = groups(pixels);
    // The one that leads; the one that is most of a colour of its own beside it.
    const auto best = [&](const Group *other) {
        Group found;
        float most = -1.0f;
        for (const Group &g : all)
        {
            const float chroma = std::hypot(g.a, g.b);
            float score = g.score + 0.001f;
            if (other != nullptr)
                score *= hue_apart(degrees_of(g.a, g.b), degrees_of(other->a, other->b)) < 30.0f || g.share < 0.03f ? 0.01f : 1.0f;
            else if (const float h = degrees_of(g.a, g.b); h > 80.0f && h < 125.0f)
                score *= 0.5f; // (a dark yellow is mud: it is better as the bright one)
            if (chroma >= 0.02f && score > most)
            {
                most = score;
                found = g;
            }
        }
        return found;
    };
    const Group lead = best(nullptr), other = best(&lead);
    const float lead_chroma = std::hypot(lead.a, lead.b), lead_hue = led_hue(degrees_of(lead.a, lead.b), -1.0f);
    const float other_chroma = std::hypot(other.a, other.b), other_hue = degrees_of(other.a, other.b);
    const float strong = lead_chroma < 0.03f ? lead_chroma : std::clamp(lead_chroma * 1.25f, 0.08f, 0.17f);
    out.deep = from_lch(0.24f, strong * 0.62f, lead_hue);
    out.second = from_lch(0.36f, strong * 0.90f, lead_hue);
    // As bright as it is on the cover (yellow stays yellow).
    float light = 0.0f, near = 0.0f;
    for (const Lab &q : pixels)
        if (std::hypot(q.a, q.b) > 0.04f && hue_apart(degrees_of(q.a, q.b), other_hue) < 25.0f)
            light += q.l, near += 1.0f;
    light = near > 0.0f ? std::clamp(light / near, 0.42f, 0.80f) : 0.42f;
    out.bright = from_lch(light, other_chroma < 0.03f ? other_chroma : std::clamp(other_chroma * 1.2f, 0.07f, 0.18f), other_hue);
    // The backdrop: the leading colour, lighter and darker as the cover is, and its own hues where they are strong.
    std::vector<Lab> q(static_cast<std::size_t>(kWide * kTall));
    const Image large = fill_resize(cover, kWide, kTall);
    for (std::size_t i = 0; i < q.size(); ++i)
    {
        const std::uint8_t *p = large.rgba.data() + i * 4;
        q[i] = to_lab({static_cast<float>(p[0]) / 255.0f, static_cast<float>(p[1]) / 255.0f, static_cast<float>(p[2]) / 255.0f, 1.0f});
    }
    const Melted own = melted(q, 60.0f, 60.0f);
    out.wide.width = kWide;
    out.wide.height = kTall;
    out.wide.rgba.assign(q.size() * 4, 255);
    const float h = lead_hue * kPi / 180.0f;
    for (std::size_t i = 0; i < q.size(); ++i)
    {
        constexpr float kLocal = 0.13f;
        Lab c{0.37f + 0.22f * std::clamp(own.l[i] - 0.45f, -0.25f, 0.35f), (1.0f - kLocal) * strong * std::cos(h) + kLocal * own.a[i] * 1.3f,
              (1.0f - kLocal) * strong * std::sin(h) + kLocal * own.b[i] * 1.3f};
        Color shown = from_lab(c);
        for (int step = 0; step < 60 && light_of(shown) > 0.115f; ++step)
        {
            c.l -= 0.006f;
            shown = from_lab(c);
        }
        std::uint8_t *p = out.wide.rgba.data() + i * 4;
        p[0] = byte(shown.r), p[1] = byte(shown.g), p[2] = byte(shown.b);
    }
    return out;
}

Color bold_accent(Color leading, Color details)
{
    // In the order they are liked: the first that stands apart from the lists' colour and is not
    // the details' own.
    struct Pigment
    {
        float light, chroma, hue;
    };
    static constexpr Pigment kPigments[] = {
        {0.75f, 0.175f, 55.0f}, // orange
        {0.83f, 0.165f, 88.0f}, // yellow
        {0.80f, 0.130f, 195.0f}, // turquoise
        {0.71f, 0.190f, 5.0f},  // pink
    };
    const float a = hue_of(leading), b = hue_of(details);
    const Pigment *best = &kPigments[0];
    float most = -1.0f;
    for (const Pigment &p : kPigments)
    {
        const float from_list = chroma_of(leading) < 0.03f ? 180.0f : hue_apart(p.hue, a);
        const float from_details = chroma_of(details) < 0.03f ? 180.0f : hue_apart(p.hue, b);
        if (from_list >= 50.0f && from_details >= 15.0f)
        {
            best = &p;
            break;
        }
        if (const float score = from_list + 0.5f * from_details; score > most)
        {
            most = score;
            best = &p;
        }
    }
    return from_lch(best->light, best->chroma, best->hue);
}

Color cover_accent(const Image &cover)
{
    constexpr int n = 48;
    if (cover.empty())
        return {0.0f, 0.0f, 0.0f, 0.0f};
    const Image small = fill_resize(cover, n, n);
    std::vector<Lab> pixels(static_cast<std::size_t>(n * n));
    for (std::size_t i = 0; i < pixels.size(); ++i)
    {
        const std::uint8_t *p = small.rgba.data() + i * 4;
        pixels[i] = to_lab({static_cast<float>(p[0]) / 255.0f, static_cast<float>(p[1]) / 255.0f, static_cast<float>(p[2]) / 255.0f, 1.0f});
    }
    Group best;
    for (const Group &g : groups(pixels))
        if (g.share >= 0.08f && g.score > best.score)
            best = g;
    const float chroma = std::hypot(best.a, best.b);
    if (chroma < 0.035f)
        return {0.0f, 0.0f, 0.0f, 0.0f};
    // As strong as the screen has it, then only as dark as white words need. (A strong violet looks
    // pinker than the pale one it comes from: a little back to blue.)
    float hue = degrees_of(best.a, best.b);
    hue -= 12.0f * std::clamp(1.0f - std::fabs(hue - 306.0f) / 24.0f, 0.0f, 1.0f);
    return against(from_lch(0.60f, std::clamp(chroma * 1.8f, 0.11f, 0.25f), hue), {1.0f, 1.0f, 1.0f, 1.0f},
                   hue > 80.0f && hue < 125.0f ? 5.8f : 5.4f); // (the light on a yellow's ridges is lighter)
}

} // namespace pe::gfx::paint
