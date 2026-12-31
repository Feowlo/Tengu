// BC7 in mode 6 only (one subset, RGBA endpoints of 7 bits and a shared bit each, 4-bit indexes),
// and the DDS header of the PS5 home screen's pictures: what tools/launcher/bc7.py writes, for the
// pictures the app makes on the console (home_art.h).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Eden::Bc7 {

inline constexpr std::size_t kHeaderSize = 148;
inline constexpr int kWeights[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

// DDS_HEADER with a DX10 extension: BC7_UNORM, one mip, a 2D texture, opaque.
inline void Header(std::uint32_t width, std::uint32_t height, std::uint8_t* out) {
    std::memset(out, 0, kHeaderSize);
    const auto put = [out](std::size_t at, std::uint32_t value) {
        for (int i = 0; i < 4; ++i) out[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
    };
    std::memcpy(out, "DDS ", 4);
    put(4, 124);
    put(8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000); // caps, height, width, format, mips, size
    put(12, height);
    put(16, width);
    put(20, width * height);
    put(24, 1); // depth
    put(28, 1); // mips
    put(76, 32);  // the pixel format: its size,
    put(80, 0x4); // a four-character code
    std::memcpy(out + 84, "DX10", 4);
    put(108, 0x1000); // a texture
    put(128, 98);     // BC7_UNORM
    put(132, 3);      // 2D
    put(140, 1);      // one
    put(144, 3);      // opaque
}

// One block: 16 RGBA pixels, row by row, into 16 bytes.
inline void Block(const std::uint8_t (&pixels)[16][4], std::uint8_t* out) {
    float mean[4] = {0, 0, 0, 0};
    for (const auto& p : pixels)
        for (int c = 0; c < 4; ++c) mean[c] += p[c] / 16.0f;
    float cov[4][4] = {};
    for (const auto& p : pixels)
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) cov[i][j] += (p[i] - mean[i]) * (p[j] - mean[j]);
    // The principal axis, by power iteration.
    float axis[4] = {0.5f, 0.5f, 0.5f, 0.5f};
    for (int step = 0; step < 8; ++step) {
        float next[4] = {0, 0, 0, 0};
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) next[i] += cov[i][j] * axis[j];
        const float length = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2] + next[3] * next[3]);
        for (int i = 0; i < 4; ++i) axis[i] = length > 1e-6f ? next[i] / length : 0.5f;
    }
    float low = 1e9f, high = -1e9f;
    for (const auto& p : pixels) {
        float t = 0;
        for (int c = 0; c < 4; ++c) t += (p[c] - mean[c]) * axis[c];
        low = std::min(low, t);
        high = std::max(high, t);
    }
    // Each end as seven bits a channel and a shared bit; alpha counts most, so it stays 255.
    int code[2][4], bit[2], value[2][4];
    for (int end = 0; end < 2; ++end) {
        float wanted[4];
        for (int c = 0; c < 4; ++c) wanted[c] = std::clamp(mean[c] + (end == 0 ? low : high) * axis[c], 0.0f, 255.0f);
        float best = 1e18f;
        for (int b = 0; b < 2; ++b) {
            int tried[4];
            float error = 0;
            for (int c = 0; c < 4; ++c) {
                tried[c] = std::clamp(static_cast<int>(std::lround((wanted[c] - b) / 2.0f)), 0, 127);
                const float off = static_cast<float>(tried[c] * 2 + b) - wanted[c];
                error += off * off * (c == 3 ? 64.0f : 1.0f);
            }
            if (error < best) {
                best = error;
                bit[end] = b;
                std::copy_n(tried, 4, code[end]);
            }
        }
        for (int c = 0; c < 4; ++c) value[end][c] = code[end][c] * 2 + bit[end];
    }
    int palette[16][4];
    for (int i = 0; i < 16; ++i)
        for (int c = 0; c < 4; ++c)
            palette[i][c] = ((64 - kWeights[i]) * value[0][c] + kWeights[i] * value[1][c] + 32) >> 6;
    int index[16];
    for (int n = 0; n < 16; ++n) {
        int best = 1 << 30;
        for (int i = 0; i < 16; ++i) {
            int error = 0;
            for (int c = 0; c < 4; ++c) {
                const int off = pixels[n][c] - palette[i][c];
                error += off * off;
            }
            if (error < best) {
                best = error;
                index[n] = i;
            }
        }
    }
    // The first pixel's index has no top bit: where it would, swap the ends and turn the indexes.
    if (index[0] >= 8) {
        for (int c = 0; c < 4; ++c) std::swap(code[0][c], code[1][c]);
        std::swap(bit[0], bit[1]);
        for (int& i : index) i = 15 - i;
    }
    std::memset(out, 0, 16);
    int at = 0;
    const auto put = [&](int field, int bits) {
        for (int b = 0; b < bits; ++b, ++at)
            out[at / 8] = static_cast<std::uint8_t>(out[at / 8] | (((field >> b) & 1) << (at % 8)));
    };
    put(1 << 6, 7); // mode 6
    for (int c = 0; c < 4; ++c) {
        put(code[0][c], 7);
        put(code[1][c], 7);
    }
    put(bit[0], 1);
    put(bit[1], 1);
    put(index[0], 3);
    for (int n = 1; n < 16; ++n) put(index[n], 4);
}

// A DDS file of an RGBA picture whose sides are multiples of four. `gentle` is called now and
// then (a row of blocks), for a caller that wants to stay out of the way.
template <class Gentle>
std::vector<std::uint8_t> Dds(const std::uint8_t* rgba, std::uint32_t width, std::uint32_t height, Gentle gentle) {
    std::vector<std::uint8_t> out(kHeaderSize + static_cast<std::size_t>(width / 4) * (height / 4) * 16);
    Header(width, height, out.data());
    std::uint8_t* at = out.data() + kHeaderSize;
    for (std::uint32_t y = 0; y + 4 <= height; y += 4) {
        for (std::uint32_t x = 0; x + 4 <= width; x += 4, at += 16) {
            std::uint8_t pixels[16][4];
            for (int row = 0; row < 4; ++row)
                std::memcpy(pixels[row * 4], rgba + (static_cast<std::size_t>(y + row) * width + x) * 4, 16);
            Block(pixels, at);
        }
        gentle();
    }
    return out;
}

} // namespace Eden::Bc7
