// Tengu - A downloaded wide picture made ready for behind Home (16:9).
//
// A hero is three times as wide as high. Cut to 16:9 it would show little more than half of it, much enlarged: it fills the
// page behind the squares and buttons instead, and towards the screen's upper and lower edge it goes out of focus little by little
// (for the PS5's home screen, which has no words there: Whole). Of its width a quarter still has to go. That is the right
// one: Home's card covers the left of the page, so what stands left of the middle comes out from behind it, and at the right
// a character stands. Only a picture whose figures are right of its middle keeps its middle.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

#include "pe/gfx/image.hpp"

namespace Eden::BehindHome {

// Where across the picture (0..1) most of what stands out from its mean colour is.
inline float Standing(const pe::gfx::Image& picture) {
    constexpr int kColumns = 96, kReach = 9;
    const int rows = std::max(8, kColumns * picture.height / std::max(1, picture.width));
    const pe::gfx::Image small = pe::gfx::fill_resize(picture, kColumns, rows);
    if (small.rgba.size() < static_cast<std::size_t>(kColumns) * rows * 4) return 0.5f;
    std::array<double, 3> mean{};
    const double count = static_cast<double>(kColumns) * rows;
    for (std::size_t i = 0; i < small.rgba.size(); ++i)
        if (i % 4 < 3) mean[i % 4] += small.rgba[i] / count;
    const auto off = [&](int x, int y) {
        double sum = 0.0;
        for (std::size_t k = 0; k < 3; ++k) {
            const double d = small.rgba[(static_cast<std::size_t>(y) * kColumns + x) * 4 + k] - mean[k];
            sum += d * d;
        }
        return std::sqrt(sum);
    };
    double usual = 0.0;
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < kColumns; ++x) usual += off(x, y) / count;
    std::array<double, kColumns> columns{};
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < kColumns; ++x) columns[static_cast<std::size_t>(x)] += std::max(0.0, off(x, y) - usual);
    double most = -1.0;
    int at = kColumns / 2;
    for (int x = 0; x < kColumns; ++x) {
        double sum = 0.0;
        for (int i = std::max(0, x - kReach); i <= std::min(kColumns - 1, x + kReach); ++i) sum += columns[static_cast<std::size_t>(i)];
        if (sum > most) most = sum, at = x;
    }
    return static_cast<float>(at) / kColumns;
}

inline pe::gfx::Image Part(const pe::gfx::Image& picture, int left, int width) {
    pe::gfx::Image part;
    part.width = width;
    part.height = picture.height;
    const std::size_t row = static_cast<std::size_t>(width) * 4;
    part.rgba.resize(row * static_cast<std::size_t>(picture.height));
    for (int y = 0; y < picture.height; ++y)
        std::copy_n(picture.rgba.begin() + (static_cast<std::ptrdiff_t>(y) * picture.width + left) * 4, row,
                    part.rgba.begin() + static_cast<std::ptrdiff_t>(row * static_cast<std::size_t>(y)));
    return part;
}

inline bool Hero(const pe::gfx::Image& picture) { return picture.width * 10 >= picture.height * 22; }

// Cut to 16:9 round what stands out in it. That may be a bright corner and no figure: the piece goes from the picture's middle
// a little to the right at the most, where most have theirs (at the left the PS5's home screen has its words).
inline pe::gfx::Image Whole(const pe::gfx::Image& picture) {
    const int kept = std::min(picture.width, picture.height * 16 / 9);
    const float centre = std::clamp(Standing(picture), 0.52f, 0.68f) * static_cast<float>(picture.width);
    const int left = std::clamp(static_cast<int>(centre) - kept / 2, 0, picture.width - kept);
    return Part(picture, left, kept);
}

// A little softer than a copy: each point with its neighbours.
inline void Spread(pe::gfx::Image* image) {
    const int w = image->width, h = image->height;
    const std::vector<std::uint8_t> was = image->rgba;
    const auto at = [&](int x, int y, int i) {
        return static_cast<int>(was[(static_cast<std::size_t>(std::clamp(y, 0, h - 1)) * static_cast<std::size_t>(w) + static_cast<std::size_t>(std::clamp(x, 0, w - 1))) * 4 + static_cast<std::size_t>(i)]);
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int i = 0; i < 3; ++i) {
                int sum = 0;
                for (int k = -1; k <= 1; ++k) sum += (at(x - 1, y + k, i) + 2 * at(x, y + k, i) + at(x + 1, y + k, i)) * (k == 0 ? 2 : 1);
                image->rgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((sum + 8) / 16);
            }
}

// Towards the screen's upper and lower edge the picture goes out of focus, little by little: sharp where that begins (inside the
// page, which is `top` to `foot`), and most at the edge. Beyond the page a little darker too, as the words are there.
inline void Soften(pe::gfx::Image* picture, int top, int foot) {
    const int width = picture->width, height = picture->height;
    const float scale = static_cast<float>(height) / 1080.0f, most = 26.0f * scale, from_top = 230.0f * scale, from_foot = 870.0f * scale;
    // Smaller and smaller copies, each about twice as soft as the one before; read smoothly, and mixed.
    struct Copy {
        pe::gfx::Image image;
        float soft; // how far a point is spread, in the picture's own points
    };
    std::vector<Copy> copies;
    float share = 1.0f;
    for (pe::gfx::Image small = pe::gfx::halve(*picture); small.width >= 8 && small.height >= 8; small = pe::gfx::halve(small)) {
        share *= 2.0f;
        Copy copy{small, 1.5f * share};
        for (int i = 0; i < 4; ++i) Spread(&copy.image);
        copies.push_back(std::move(copy));
        if (copies.back().soft >= most) break;
    }
    if (copies.empty()) return;
    const auto read = [&](const Copy& copy, float x, float y, int channel) {
        const pe::gfx::Image& image = copy.image;
        const float u = std::clamp(x * static_cast<float>(image.width) - 0.5f, 0.0f, static_cast<float>(image.width) - 1.001f);
        const float v = std::clamp(y * static_cast<float>(image.height) - 0.5f, 0.0f, static_cast<float>(image.height) - 1.001f);
        const int i = static_cast<int>(u), k = static_cast<int>(v);
        const auto at = [&](int a, int b) { return static_cast<float>(image.rgba[(static_cast<std::size_t>(b) * static_cast<std::size_t>(image.width) + static_cast<std::size_t>(a)) * 4 + static_cast<std::size_t>(channel)]); };
        const float s = u - static_cast<float>(i), t = v - static_cast<float>(k);
        return (at(i, k) * (1.0f - s) + at(i + 1, k) * s) * (1.0f - t) + (at(i, k + 1) * (1.0f - s) + at(i + 1, k + 1) * s) * t;
    };
    for (int y = 0; y < height; ++y) {
        const float line = static_cast<float>(y), way = std::max({(from_top - line) / from_top, (line - from_foot) / (static_cast<float>(height) - from_foot), 0.0f});
        if (way <= 0.0f) continue;
        const float want = std::min(most, copies.back().soft) * way * way * (3.0f - 2.0f * way);
        std::size_t next = 0;
        while (next + 1 < copies.size() && copies[next].soft < want) ++next;
        const float before = next == 0 ? 0.0f : copies[next - 1].soft, part = std::clamp((want - before) / (copies[next].soft - before), 0.0f, 1.0f);
        const float out = std::max({static_cast<float>(top - y) / static_cast<float>(std::max(1, top)), static_cast<float>(y - foot) / static_cast<float>(std::max(1, height - foot)), 0.0f});
        const float light = 1.0f - 0.35f * std::min(1.0f, out), down = (line + 0.5f) / static_cast<float>(height);
        std::uint8_t* to = picture->rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4;
        for (int x = 0; x < width; ++x)
            for (int i = 0; i < 3; ++i) {
                const float across = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
                const float less = next == 0 ? static_cast<float>(to[x * 4 + i]) : read(copies[next - 1], across, down, i);
                to[x * 4 + i] = static_cast<std::uint8_t>(std::clamp((less + (read(copies[next], across, down, i) - less) * part) * light + 0.5f, 0.0f, 255.0f));
            }
    }
}

// `width`, `height`: for a picture that is no hero. `widest`: the output's width.
inline pe::gfx::Image Make(const pe::gfx::Image& picture, int width, int height, int widest) {
    if (!Hero(picture)) return pe::gfx::fill_resize(picture, width, height);
    width = std::max(16, std::min(picture.width, widest)); // (its whole width counts, not that of a 16:9 piece)
    height = std::max(9, width * 9 / 16);
    const int top = height * 133 / 1080, band = height * 960 / 1080 - top;
    const int kept = std::min(picture.width, static_cast<int>(static_cast<long long>(picture.height) * width / band));
    const float standing = Standing(picture);
    const int left = standing > 0.62f && standing < 0.85f ? (picture.width - kept) / 2 : 0; // (further right it is mostly a dark edge)
    const pe::gfx::Image page = pe::gfx::fill_resize(Part(picture, left, kept), width, band);
    if (page.rgba.size() < static_cast<std::size_t>(width) * 4 * static_cast<std::size_t>(band)) return page;
    pe::gfx::Image out;
    out.width = width;
    out.height = height;
    const std::size_t row = static_cast<std::size_t>(width) * 4;
    out.rgba.resize(row * static_cast<std::size_t>(height));
    // Beyond the page the picture goes on mirrored; what is seen of it is out of focus (below).
    for (int y = 0; y < height; ++y) {
        int in = y - top;
        if (in < 0) in = -in;
        if (in >= band) in = 2 * (band - 1) - in;
        std::copy_n(page.rgba.begin() + static_cast<std::ptrdiff_t>(row * static_cast<std::size_t>(std::clamp(in, 0, band - 1))), row,
                    out.rgba.begin() + static_cast<std::ptrdiff_t>(row * static_cast<std::size_t>(y)));
    }
    Soften(&out, top, top + band);
    return out;
}

// Whether Make() put these rows there: across them a colour goes over into the next so slowly that no pixel differs
// from its neighbour by more than a little.
inline bool OutOfFocus(const pe::gfx::Image& picture, int from, int to) {
    for (int y = from; y < to; ++y) {
        const std::uint8_t* row = picture.rgba.data() + static_cast<std::size_t>(y) * picture.width * 4;
        for (int x = 1; x < picture.width; ++x)
            for (int i = 0; i < 3; ++i)
                if (std::abs(row[x * 4 + i] - row[(x - 1) * 4 + i]) > 4) return false;
    }
    return true;
}

// A picture as Make() left it, for where it is seen whole (the PS5's home screen): of a hero the sharp page alone
// (Whole). Any other as it is.
inline pe::gfx::Image Sharp(pe::gfx::Image picture) {
    const int width = picture.width, height = picture.height;
    if (width < 64 || height < 64 || picture.rgba.size() < static_cast<std::size_t>(width) * height * 4) return picture;
    const int top = height * 133 / 1080, foot = height * 960 / 1080, seam = height * 54 / 1080;
    if (!OutOfFocus(picture, 0, top - 1) || !OutOfFocus(picture, foot + 1, height)) return picture;
    pe::gfx::Image page;
    page.width = width;
    page.height = foot - top - 2 * seam;
    const auto row = static_cast<std::ptrdiff_t>(width) * 4;
    page.rgba.assign(picture.rgba.begin() + row * (top + seam), picture.rgba.begin() + row * (foot - seam));
    return Whole(page);
}

} // namespace Eden::BehindHome
