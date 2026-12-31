// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// (EglantinePS5) How much of a picture is static, and where two pictures of the same frame
// differ: the figures the screenshot bursts log (headless/shots.h, EDEN_SHOT_SOURCE), so a test
// run counts corrupted frames without a person at the TV. Pictures are 4 bytes a pixel.
//
// Static (a racing game's broken frames: blue-white stripes and dots over the 3D scene) changes
// from one pixel to the next by a large part of the range everywhere; a rendered scene does so
// only along edges. Per block of pixels, the mean absolute luma step to the right and down
// neighbour: over 40 (of 255) in a block is rare in a good frame (text, foliage) and the rule in a
// broken one. Measured on that game's 480x270 screenshots with 8x8 blocks: good frames 60-110 of
// 1947 blocks over 40, broken ones 300-1800.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace VideoCore::FrameNoise {

struct Noise {
    std::uint32_t blocks{};  ///< blocks measured
    std::uint32_t over24{};  ///< blocks whose mean luma step is over 24
    std::uint32_t over40{};  ///< ... over 40: static
    std::uint32_t flat{};    ///< blocks with no step at all: one colour (a scene not drawn)
    float mean{};            ///< the mean luma step of the whole picture
    /// Static covers a visible part of the picture (8 % of its blocks).
    [[nodiscard]] bool Broken() const {
        return blocks != 0 && std::uint64_t{over40} * 100 >= std::uint64_t{blocks} * 8;
    }
};

inline int Luma(const std::uint8_t* p) {
    return (p[0] + 2 * p[1] + p[2]) >> 2; // (the same for BGRA and RGBA)
}

inline Noise Measure(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height,
                     std::size_t stride, std::uint32_t block) {
    Noise out{};
    if (pixels == nullptr || block < 2 || width <= block || height <= block) {
        return out;
    }
    const std::uint32_t across = (width - 1) / block, down = (height - 1) / block;
    std::uint64_t total = 0;
    for (std::uint32_t by = 0; by < down; ++by) {
        for (std::uint32_t bx = 0; bx < across; ++bx) {
            std::uint32_t sum = 0;
            for (std::uint32_t y = by * block; y < (by + 1) * block; ++y) {
                const std::uint8_t* row = pixels + y * stride + std::size_t{bx} * block * 4;
                const std::uint8_t* below = row + stride;
                int here = Luma(row);
                for (std::uint32_t x = 0; x < block; ++x, row += 4, below += 4) {
                    const int right = Luma(row + 4);
                    sum += static_cast<std::uint32_t>(std::abs(here - right) +
                                                      std::abs(here - Luma(below)));
                    here = right;
                }
            }
            total += sum;
            const std::uint32_t steps = block * block * 2;
            out.over24 += sum > 24 * steps;
            out.over40 += sum > 40 * steps;
            out.flat += sum == 0;
        }
    }
    out.blocks = across * down;
    out.mean = out.blocks != 0
                   ? static_cast<float>(static_cast<double>(total) /
                                        (static_cast<double>(out.blocks) * block * block * 2))
                   : 0.0f;
    return out;
}

struct Difference {
    std::uint64_t pixels{};     ///< pixels compared
    std::uint64_t differing{};  ///< pixels with a channel further apart than the tolerance
    std::uint32_t blocks{};     ///< blocks compared
    std::uint32_t bad_blocks{}; ///< blocks with over a quarter of their pixels differing
    std::uint32_t largest{};    ///< the largest channel difference seen
};

/// Two pictures of one size, channel by channel (red and blue swapped in `b` with swap_rb), alpha
/// left out.
inline Difference Compare(const std::uint8_t* a, std::size_t stride_a, const std::uint8_t* b,
                          std::size_t stride_b, std::uint32_t width, std::uint32_t height,
                          bool swap_rb, int tolerance, std::uint32_t block) {
    Difference out{};
    if (a == nullptr || b == nullptr || block == 0) {
        return out;
    }
    const int r = swap_rb ? 2 : 0;
    for (std::uint32_t by = 0; by * block < height; ++by) {
        const std::uint32_t y_end = (by + 1) * block < height ? (by + 1) * block : height;
        for (std::uint32_t bx = 0; bx * block < width; ++bx) {
            const std::uint32_t x_end = (bx + 1) * block < width ? (bx + 1) * block : width;
            std::uint32_t bad = 0, count = 0;
            for (std::uint32_t y = by * block; y < y_end; ++y) {
                const std::uint8_t* pa = a + y * stride_a + std::size_t{bx} * block * 4;
                const std::uint8_t* pb = b + y * stride_b + std::size_t{bx} * block * 4;
                for (std::uint32_t x = bx * block; x < x_end; ++x, pa += 4, pb += 4) {
                    const int d0 = std::abs(pa[0] - pb[r]), d1 = std::abs(pa[1] - pb[1]),
                              d2 = std::abs(pa[2] - pb[2 - r]);
                    const int d = d0 > d1 ? (d0 > d2 ? d0 : d2) : (d1 > d2 ? d1 : d2);
                    bad += d > tolerance;
                    if (static_cast<std::uint32_t>(d) > out.largest) {
                        out.largest = static_cast<std::uint32_t>(d);
                    }
                    ++count;
                }
            }
            out.pixels += count;
            out.differing += bad;
            ++out.blocks;
            out.bad_blocks += bad * 4 > count;
        }
    }
    return out;
}

/// A picture made smaller by averaging (every source pixel counts once), into BGRA.
inline void Shrink(const std::uint8_t* source, std::uint32_t width, std::uint32_t height,
                   std::size_t stride, bool swap_rb, std::uint8_t* out, std::uint32_t out_width,
                   std::uint32_t out_height) {
    if (source == nullptr || out == nullptr || out_width == 0 || out_height == 0) {
        return;
    }
    const int r = swap_rb ? 2 : 0;
    for (std::uint32_t oy = 0; oy < out_height; ++oy) {
        const std::uint32_t y0 = static_cast<std::uint32_t>(std::uint64_t{oy} * height / out_height);
        std::uint32_t y1 = static_cast<std::uint32_t>(std::uint64_t{oy + 1} * height / out_height);
        y1 = y1 > y0 ? y1 : y0 + 1;
        for (std::uint32_t ox = 0; ox < out_width; ++ox) {
            const std::uint32_t x0 = static_cast<std::uint32_t>(std::uint64_t{ox} * width / out_width);
            std::uint32_t x1 = static_cast<std::uint32_t>(std::uint64_t{ox + 1} * width / out_width);
            x1 = x1 > x0 ? x1 : x0 + 1;
            std::uint32_t sum[3]{};
            for (std::uint32_t y = y0; y < y1 && y < height; ++y) {
                const std::uint8_t* p = source + y * stride + std::size_t{x0} * 4;
                for (std::uint32_t x = x0; x < x1 && x < width; ++x, p += 4) {
                    sum[0] += p[r];
                    sum[1] += p[1];
                    sum[2] += p[2 - r];
                }
            }
            const std::uint32_t count = (y1 - y0) * (x1 - x0);
            std::uint8_t* const o = out + (std::size_t{oy} * out_width + ox) * 4;
            o[0] = static_cast<std::uint8_t>(sum[0] / count);
            o[1] = static_cast<std::uint8_t>(sum[1] / count);
            o[2] = static_cast<std::uint8_t>(sum[2] / count);
            o[3] = 255;
        }
    }
}

} // namespace VideoCore::FrameNoise
