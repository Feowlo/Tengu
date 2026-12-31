// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: MIT

// The tables of host_shaders/astc_decoder_texel.comp, built as Granite builds them for its astc.comp
// (Mesa: src/util/texcompress_astc_luts.cpp), packed into one buffer of 32-bit words.

/* Copyright (c) 2017-2022 Hans-Kristian Arntzen
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include <array>
#include <cstddef>

#include "video_core/textures/astc_luts.h"

namespace Tegra::Texture::ASTC {
namespace {

// The shader's LUT_* offsets
constexpr u32 LutEndpointQuant = 0;
constexpr u32 LutEndpointUnquant = 1152;
constexpr u32 LutWeightQuant = 3200;
constexpr u32 LutWeightUnquant = 3216;
constexpr u32 LutTritQuint = 3472;
constexpr u32 LutPartition = 3856;

struct QuantizationMode {
    u8 bits, trits, quints;
};

// Endpoint quantization modes, from the most bits a value down
constexpr std::array<QuantizationMode, 17> EndpointModes{{
    {8, 0, 0}, {6, 1, 0}, {5, 0, 1}, {7, 0, 0}, {5, 1, 0}, {4, 0, 1}, {6, 0, 0}, {4, 1, 0}, {3, 0, 1},
    {5, 0, 0}, {3, 1, 0}, {2, 0, 1}, {4, 0, 0}, {2, 1, 0}, {1, 0, 1}, {3, 0, 0}, {1, 1, 0},
}};

// Weight quantization modes by the block mode's index (0, 1, 8 and 9 are invalid)
constexpr std::array<QuantizationMode, 16> WeightModes{{
    {0, 0, 0}, {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {2, 0, 0}, {0, 0, 1}, {1, 1, 0}, {3, 0, 0},
    {0, 0, 0}, {0, 0, 0}, {1, 0, 1}, {2, 1, 0}, {4, 0, 0}, {2, 0, 1}, {3, 1, 0}, {5, 0, 0},
}};

// ASTC's 2D block sizes
constexpr std::array<std::array<u32, 2>, 14> BlockSizes{{
    {4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8},
    {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12},
}};

u32 UnquantWeight(u32 i, const QuantizationMode& mode) {
    u32 v = 0;
    if (!mode.quints && !mode.trits) {
        switch (mode.bits) {
        case 1:
            v = i * 63;
            break;
        case 2:
            v = i * 0x15;
            break;
        case 3:
            v = i * 9;
            break;
        case 4:
            v = (i << 2) | (i >> 2);
            break;
        case 5:
            v = (i << 1) | (i >> 4);
            break;
        default:
            v = 0;
            break;
        }
    } else if (mode.bits == 0) {
        v = mode.trits ? 32 * i : 16 * i;
    } else {
        const u32 b = (i >> 1) & 1;
        const u32 c = (i >> 2) & 1;
        const u32 A = 0x7f * (i & 1);
        const u32 D = i >> mode.bits;
        u32 B = 0;
        u32 C = 0;
        if (mode.trits) {
            static constexpr u32 Cs[3] = {50, 23, 11};
            C = Cs[mode.bits - 1];
            if (mode.bits == 2) {
                B = 0x45 * b;
            } else if (mode.bits == 3) {
                B = 0x21 * b + 0x42 * c;
            }
        } else {
            static constexpr u32 Cs[2] = {28, 13};
            C = Cs[mode.bits - 1];
            if (mode.bits == 2) {
                B = 0x42 * b;
            }
        }
        u32 unq = D * C + B;
        unq ^= A;
        unq = (A & 0x20) | (unq >> 2);
        v = unq;
    }
    v &= 0xff;
    // Expand [0, 63] to [0, 64].
    if (mode.bits != 0 && v > 32) {
        v++;
    }
    return v & 0xff;
}

u32 UnquantEndpoint(u32 i, const QuantizationMode& mode) {
    u32 v = 0;
    if (!mode.quints && !mode.trits) {
        // Bit replication
        switch (mode.bits) {
        case 1:
            v = i * 0xff;
            break;
        case 2:
            v = i * 0x55;
            break;
        case 3:
            v = (i << 5) | (i << 2) | (i >> 1);
            break;
        case 4:
            v = i * 0x11;
            break;
        case 5:
            v = (i << 3) | (i >> 2);
            break;
        case 6:
            v = (i << 2) | (i >> 4);
            break;
        case 7:
            v = (i << 1) | (i >> 6);
            break;
        default:
            v = i;
            break;
        }
    } else {
        const u32 b = (i >> 1) & 1;
        const u32 c = (i >> 2) & 1;
        const u32 d = (i >> 3) & 1;
        const u32 e = (i >> 4) & 1;
        const u32 f = (i >> 5) & 1;
        u32 B = 0;
        u32 C = 0;
        const u32 D = i >> mode.bits;
        const u32 A = (i & 1) * 0x1ff;
        if (mode.trits) {
            static constexpr u32 Cs[6] = {204, 93, 44, 22, 11, 5};
            C = Cs[mode.bits - 1];
            switch (mode.bits) {
            case 2:
                B = b * 0x116;
                break;
            case 3:
                B = b * 0x85 + c * 0x10a;
                break;
            case 4:
                B = b * 0x41 + c * 0x82 + d * 0x104;
                break;
            case 5:
                B = b * 0x20 + c * 0x40 + d * 0x81 + e * 0x102;
                break;
            case 6:
                B = b * 0x10 + c * 0x20 + d * 0x40 + e * 0x80 + f * 0x101;
                break;
            default:
                break;
            }
        } else {
            static constexpr u32 Cs[5] = {113, 54, 26, 13, 6};
            C = Cs[mode.bits - 1];
            switch (mode.bits) {
            case 2:
                B = b * 0x10c;
                break;
            case 3:
                B = b * 0x82 + c * 0x105;
                break;
            case 4:
                B = b * 0x40 + c * 0x81 + d * 0x102;
                break;
            case 5:
                B = b * 0x20 + c * 0x40 + d * 0x80 + e * 0x101;
                break;
            default:
                break;
            }
        }
        u32 unq = D * C + B;
        unq ^= A;
        unq = (A & 0x80) | (unq >> 2);
        v = unq;
    }
    return v & 0xff;
}

u32 ValueRange(const QuantizationMode& mode) {
    u32 range = 1U << mode.bits;
    if (mode.trits) {
        range *= 3;
    }
    if (mode.quints) {
        range *= 5;
    }
    return range == 1 ? 0 : range;
}

u32 Hash52(u32 p) {
    p ^= p >> 15;
    p -= p << 17;
    p += p << 7;
    p += p << 4;
    p ^= p >> 5;
    p += p << 16;
    p ^= p >> 7;
    p ^= p >> 3;
    p ^= p << 6;
    p ^= p >> 17;
    return p;
}

// The specification's partition selection, in two dimensions
u32 SelectPartition(u32 seed, u32 x, u32 y, u32 partition_count, bool small_block) {
    if (small_block) {
        x <<= 1;
        y <<= 1;
    }
    seed += (partition_count - 1) * 1024;
    const u32 rnum = Hash52(seed);
    u32 seed1 = rnum & 0xF;
    u32 seed2 = (rnum >> 4) & 0xF;
    u32 seed3 = (rnum >> 8) & 0xF;
    u32 seed4 = (rnum >> 12) & 0xF;
    u32 seed5 = (rnum >> 16) & 0xF;
    u32 seed6 = (rnum >> 20) & 0xF;
    u32 seed7 = (rnum >> 24) & 0xF;
    u32 seed8 = (rnum >> 28) & 0xF;
    seed1 *= seed1;
    seed2 *= seed2;
    seed3 *= seed3;
    seed4 *= seed4;
    seed5 *= seed5;
    seed6 *= seed6;
    seed7 *= seed7;
    seed8 *= seed8;
    u32 sh1, sh2;
    if (seed & 1) {
        sh1 = (seed & 2) ? 4 : 5;
        sh2 = partition_count == 3 ? 6 : 5;
    } else {
        sh1 = partition_count == 3 ? 6 : 5;
        sh2 = (seed & 2) ? 4 : 5;
    }
    seed1 >>= sh1;
    seed2 >>= sh2;
    seed3 >>= sh1;
    seed4 >>= sh2;
    seed5 >>= sh1;
    seed6 >>= sh2;
    seed7 >>= sh1;
    seed8 >>= sh2;
    u32 a = seed1 * x + seed2 * y + (rnum >> 14);
    u32 b = seed3 * x + seed4 * y + (rnum >> 10);
    u32 c = seed5 * x + seed6 * y + (rnum >> 6);
    u32 d = seed7 * x + seed8 * y + (rnum >> 2);
    a &= 0x3f;
    b &= 0x3f;
    c &= 0x3f;
    d &= 0x3f;
    if (partition_count < 4) {
        d = 0;
    }
    if (partition_count < 3) {
        c = 0;
    }
    if (a >= b && a >= c && a >= d) {
        return 0;
    }
    if (b >= c && b >= d) {
        return 1;
    }
    if (c >= d) {
        return 2;
    }
    return 3;
}

/// Words of a block size's partition table: 32 x 32 seeds of width x height texels, a byte each.
constexpr u32 PartitionWords(u32 width, u32 height) {
    return width * height * 1024 / 4;
}

} // Anonymous namespace

u32 DecoderPartitionBase(u32 block_width, u32 block_height) {
    u32 base = LutPartition;
    for (const auto& size : BlockSizes) {
        if (size[0] == block_width && size[1] == block_height) {
            return base;
        }
        base += PartitionWords(size[0], size[1]);
    }
    return 0;
}

std::vector<u32> MakeDecoderLuts() {
    u32 total = LutPartition;
    for (const auto& size : BlockSizes) {
        total += PartitionWords(size[0], size[1]);
    }
    std::vector<u32> lut(total, 0);

    // Endpoints: the unquantized value of each quantized one, mode after mode, and for each number
    // of endpoint pairs and of bits left for them the mode with the most levels that fits.
    std::array<u32, EndpointModes.size()> endpoint_offsets{};
    u32 offset = 0;
    for (std::size_t m = 0; m < EndpointModes.size(); ++m) {
        const u32 range = ValueRange(EndpointModes[m]);
        endpoint_offsets[m] = offset;
        for (u32 i = 0; i < range; ++i) {
            lut[LutEndpointUnquant + offset + i] = UnquantEndpoint(i, EndpointModes[m]);
        }
        offset += range;
    }
    for (u32 pairs_minus_1 = 0; pairs_minus_1 < 9; ++pairs_minus_1) {
        for (u32 remaining = 0; remaining < 128; ++remaining) {
            const u32 num_values = (pairs_minus_1 + 1) * 2;
            for (std::size_t m = 0; m < EndpointModes.size(); ++m) {
                const QuantizationMode& mode = EndpointModes[m];
                const u32 total_bits = mode.bits * num_values + (mode.quints * 7 * num_values + 2) / 3 +
                                       (mode.trits * 8 * num_values + 4) / 5;
                if (total_bits <= remaining) {
                    lut[LutEndpointQuant + pairs_minus_1 * 128 + remaining] =
                        u32{mode.bits} | (u32{mode.trits} << 4) | (u32{mode.quints} << 5) |
                        (endpoint_offsets[m] << 8);
                    break;
                }
            }
        }
    }

    // Weights
    offset = 0;
    for (std::size_t m = 0; m < WeightModes.size(); ++m) {
        const QuantizationMode& mode = WeightModes[m];
        const u32 range = ValueRange(mode);
        lut[LutWeightQuant + m] =
            u32{mode.bits} | (u32{mode.trits} << 8) | (u32{mode.quints} << 16) | (offset << 24);
        for (u32 i = 0; i < range; ++i) {
            lut[LutWeightUnquant + offset + i] = UnquantWeight(i, mode);
        }
        offset += range;
    }

    // Trits and quints, from the specification: five trits of a byte, three quints of seven bits
    for (u32 T = 0; T < 256; ++T) {
        u32 C, t0, t1, t2, t3, t4;
        if (((T >> 2) & 7) == 7) {
            C = (((T >> 5) & 7) << 2) | (T & 3);
            t4 = t3 = 2;
        } else {
            C = T & 0x1f;
            if (((T >> 5) & 3) == 3) {
                t4 = 2;
                t3 = (T >> 7) & 1;
            } else {
                t4 = (T >> 7) & 1;
                t3 = (T >> 5) & 3;
            }
        }
        if ((C & 3) == 3) {
            t2 = 2;
            t1 = (C >> 4) & 1;
            t0 = (((C >> 3) & 1) << 1) | (((C >> 2) & 1) & ~((C >> 3) & 1));
        } else if (((C >> 2) & 3) == 3) {
            t2 = 2;
            t1 = 2;
            t0 = C & 3;
        } else {
            t2 = (C >> 4) & 1;
            t1 = (C >> 2) & 3;
            t0 = (((C >> 1) & 1) << 1) | ((C & 1) & ~((C >> 1) & 1));
        }
        lut[LutTritQuint + T] = t0 | (t1 << 3) | (t2 << 6) | (t3 << 9) | (t4 << 12);
    }
    for (u32 Q = 0; Q < 128; ++Q) {
        u32 q0, q1, q2;
        if (((Q >> 1) & 3) == 3 && ((Q >> 5) & 3) == 0) {
            q2 = ((Q & 1) << 2) | ((((Q >> 4) & 1) & ~(Q & 1)) << 1) | (((Q >> 3) & 1) & ~(Q & 1));
            q1 = q0 = 4;
        } else {
            u32 C;
            if (((Q >> 1) & 3) == 3) {
                q2 = 4;
                C = (((Q >> 3) & 3) << 3) | ((~(Q >> 5) & 3) << 1) | (Q & 1);
            } else {
                q2 = (Q >> 5) & 3;
                C = Q & 0x1f;
            }
            if ((C & 7) == 5) {
                q1 = 4;
                q0 = (C >> 3) & 3;
            } else {
                q1 = (C >> 3) & 3;
                q0 = C & 7;
            }
        }
        lut[LutTritQuint + 256 + Q] = q0 | (q1 << 3) | (q2 << 6);
    }

    // Partitions: for each seed (32 x 32 of them) the block's texels, each with its partition when
    // the block has 2, 3 or 4 of them (two bits each)
    u32 base = LutPartition;
    for (const auto& size : BlockSizes) {
        const u32 width = size[0];
        const u32 height = size[1];
        const bool small_block = width * height < 31;
        const u32 lut_width = width * 32;
        for (u32 seed = 0; seed < 1024; ++seed) {
            for (u32 y = 0; y < height; ++y) {
                for (u32 x = 0; x < width; ++x) {
                    const u32 value = SelectPartition(seed, x, y, 2, small_block) |
                                      (SelectPartition(seed, x, y, 3, small_block) << 2) |
                                      (SelectPartition(seed, x, y, 4, small_block) << 4);
                    const u32 index = ((seed >> 5) * height + y) * lut_width + ((seed & 31) * width + x);
                    lut[base + (index >> 2)] |= value << ((index & 3) * 8);
                }
            }
        }
        base += PartitionWords(width, height);
    }
    return lut;
}

} // namespace Tegra::Texture::ASTC
