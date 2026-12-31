// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: MIT

// EglantinePS5: BC7 (modes 6 and 5 only), BC4 and BC5 blocks from 16 RGBA8 texels, for ASTC textures re-compressed on
// the GPU (bc7_encoder.comp). The mode 6 / mode 5 block layouts, the endpoint and p-bit
// quantization and the index weights follow Rich Geldreich's bc7enc (bc7enc.c, rgbcx.h; MIT or public domain):
//
//   Copyright (c) 2020 Richard Geldreich, Jr.
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
//   documentation files (the "Software"), to deal in the Software without restriction, including without limitation
//   the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
//   to permit persons to whom the Software is furnished to do so, subject to the following conditions:
//   The above copyright notice and this permission notice shall be included in all copies or substantial portions of
//   the Software.
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
//   THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
//   CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
//   IN THE SOFTWARE.
//
// The cost of a block is fixed: nothing is searched, tried twice or refined. A block's work is
//   - its mean and 4x4 covariance (16 texels), three power iterations for the principal axis;
//   - three more for the colours' own axis, and one pass over the alphas;
//   - one choice of mode from those, not a trial of both: mode 6 (one RGBA line, 7-bit endpoints with a p-bit each,
//     4-bit indices), or mode 5 (a colour line and alpha apart, 2-bit indices each) when what the RGBA line would
//     leave of the alpha outweighs what mode 5's four colour levels cost (alpha not following the colours, as two
//     ASTC weight planes or a cut-out's edge give);
//   - one projection of the texels on the axis for the endpoints, the endpoints quantized (mode 6: each endpoint
//     with p-bit 0 and with p-bit 1, the closer one kept: two candidates an endpoint, four combinations);
//   - one projection of the texels on the quantized endpoints for the indices.
// Texels are in 0..255. Rounding is floor(x + 0.5) throughout.

// The 128 bits of a BC7 block, low word first.
uvec4 EncodeBc7(in vec4 px[16]) {
    vec4 lo = px[0];
    vec4 hi = px[0];
    vec4 mean = px[0];
    for (int i = 1; i < 16; ++i) {
        lo = min(lo, px[i]);
        hi = max(hi, px[i]);
        mean += px[i];
    }
    mean *= 1.0 / 16.0;
    // The covariance matrix's rows (16 x the covariance; symmetric)
    vec4 c0 = vec4(0.0);
    vec4 c1 = vec4(0.0);
    vec4 c2 = vec4(0.0);
    vec4 c3 = vec4(0.0);
    for (int i = 0; i < 16; ++i) {
        const vec4 d = px[i] - mean;
        c0 += d * d.x;
        c1 += d * d.y;
        c2 += d * d.z;
        c3 += d * d.w;
    }
    // Principal axis: power iteration from the row of the channel that varies most (never orthogonal to it)
    const vec4 diag = vec4(c0.x, c1.y, c2.z, c3.w);
    vec4 axis = diag.x >= max(diag.y, max(diag.z, diag.w)) ? c0 : (diag.y >= max(diag.z, diag.w) ? c1 : (diag.z >= diag.w ? c2 : c3));
    for (int k = 0; k < 3; ++k) {
        axis *= inversesqrt(max(dot(axis, axis), 1e-12));
        axis = c0 * axis.x + c1 * axis.y + c2 * axis.z + c3 * axis.w;
    }
    const float axis_length2 = dot(axis, axis);
    axis *= inversesqrt(max(axis_length2, 1e-12));
    // (axis is C v / |C v| for a unit v near the axis: |C v| is the variance along it)
    const float along = sqrt(axis_length2);
    // The colours' own line (their 3x3 covariance), for mode 5 and for the choice
    const vec3 diag3 = diag.rgb;
    vec3 axis3 = diag3.x >= max(diag3.y, diag3.z) ? c0.rgb : (diag3.y >= diag3.z ? c1.rgb : c2.rgb);
    for (int k = 0; k < 3; ++k) {
        axis3 *= inversesqrt(max(dot(axis3, axis3), 1e-12));
        axis3 = c0.rgb * axis3.x + c1.rgb * axis3.y + c2.rgb * axis3.z;
    }
    const float along3 = length(axis3);
    axis3 *= inversesqrt(max(along3 * along3, 1e-12));
    // The mode, from what each is expected to leave (squared error over the block): what lies off the line, plus
    // the line's spread at the indices' levels (a uniform spread at n levels keeps 1 / (n - 1)^2 of its variance:
    // 1/225 for mode 6's 16, 1/9 for mode 5's 4), plus, for mode 5, its alpha at 4 levels between the least and the
    // greatest (summed here: alpha is often two-valued, where that is nothing)
    const float alpha_step = (hi.a - lo.a) * (1.0 / 3.0);
    const float alpha_scale = hi.a > lo.a ? 3.0 / (hi.a - lo.a) : 0.0;
    float alpha_error = 0.0;
    for (int i = 0; i < 16; ++i) {
        const float d = px[i].a - lo.a;
        const float e = d - floor(d * alpha_scale + 0.5) * alpha_step;
        alpha_error += e * e;
    }
    // (alpha's own error counts alpha_weight times in the choice: mode 6 puts alpha on the colours' line, and where
    // it does not follow them (a cut-out's edge) the shape moves)
    const float alpha_weight = 8.0;
    const float alpha_along = dot(c3, axis);
    const float alpha_off = max(c3.w - alpha_along * alpha_along / max(along, 1e-6), 0.0);
    const float trace3 = c0.x + c1.y + c2.z;
    const float error6 = trace3 + c3.w - along * (224.0 / 225.0) + (alpha_weight - 1.0) * alpha_off;
    const float error5 = trace3 - along3 * (8.0 / 9.0) + alpha_weight * alpha_error;
    const bool mode5 = error5 < error6;

    if (!mode5) {
        float t_min = 0.0;
        float t_max = 0.0;
        for (int i = 0; i < 16; ++i) {
            const float t = dot(px[i] - mean, axis);
            t_min = min(t_min, t);
            t_max = max(t_max, t);
        }
        const vec4 e0 = clamp(mean + axis * t_min, 0.0, 255.0);
        const vec4 e1 = clamp(mean + axis * t_max, 0.0, 255.0);
        // 7 bits and a p-bit shared by the endpoint's four channels: 2 q + p. Opaque blocks keep alpha 255 (p = 1),
        // transparent ones alpha 0 (p = 0).
        const vec4 q00 = clamp(floor(e0 * 0.5 + 0.5), 0.0, 127.0);
        const vec4 q01 = clamp(floor(e0 * 0.5), 0.0, 127.0);
        const vec4 q10 = clamp(floor(e1 * 0.5 + 0.5), 0.0, 127.0);
        const vec4 q11 = clamp(floor(e1 * 0.5), 0.0, 127.0);
        const vec4 d00 = q00 * 2.0 - e0;
        const vec4 d01 = q01 * 2.0 + 1.0 - e0;
        const vec4 d10 = q10 * 2.0 - e1;
        const vec4 d11 = q11 * 2.0 + 1.0 - e1;
        const bool opaque = lo.a >= 255.0;
        const bool clear = hi.a <= 0.0;
        bool p0 = opaque || (!clear && dot(d01, d01) < dot(d00, d00));
        bool p1 = opaque || (!clear && dot(d11, d11) < dot(d10, d10));
        vec4 q0 = p0 ? q01 : q00;
        vec4 q1 = p1 ? q11 : q10;
        const vec4 base = q0 * 2.0 + (p0 ? 1.0 : 0.0);
        const vec4 span = q1 * 2.0 + (p1 ? 1.0 : 0.0) - base;
        const float span2 = dot(span, span);
        const float scale = span2 > 0.0 ? 15.0 / span2 : 0.0;
        // The first index's top bit is not stored (0): the endpoints trade places when it would be set
        const bool flip = clamp(floor(dot(px[0] - base, span) * scale + 0.5), 0.0, 15.0) >= 8.0;
        uint index_lo = 0u;
        uint index_hi = 0u;
        for (int i = 0; i < 8; ++i) {
            const uint a = uint(clamp(floor(dot(px[i] - base, span) * scale + 0.5), 0.0, 15.0));
            const uint b = uint(clamp(floor(dot(px[i + 8] - base, span) * scale + 0.5), 0.0, 15.0));
            index_lo |= (flip ? 15u - a : a) << (4 * i);
            index_hi |= (flip ? 15u - b : b) << (4 * i);
        }
        if (flip) {
            const vec4 q = q0;
            q0 = q1;
            q1 = q;
            const bool p = p0;
            p0 = p1;
            p1 = p;
        }
        const uvec4 a = uvec4(q0);
        const uvec4 b = uvec4(q1);
        // Mode 6: bit 6; R0 R1 G0 G1 B0 B1 A0 A1 (7 bits each) from bit 7; P0 at 63, P1 at 64; the indices from 65
        // (3 bits, then 15 x 4): in the third word P1 is bit 0, the first index bits 1..3, the others stay at 4 i
        return uvec4(0x40u | (a.r << 7) | (b.r << 14) | (a.g << 21) | (b.g << 28),
                     (b.g >> 4) | (a.b << 3) | (b.b << 10) | (a.a << 17) | (b.a << 24) | (p0 ? 0x80000000u : 0u),
                     (index_lo & ~15u) | ((index_lo & 7u) << 1) | (p1 ? 1u : 0u),
                     index_hi);
    }

    // Mode 5: the colours on their line, alpha between its least and its greatest value
    float t_min = 0.0;
    float t_max = 0.0;
    for (int i = 0; i < 16; ++i) {
        const float t = dot(px[i].rgb - mean.rgb, axis3);
        t_min = min(t_min, t);
        t_max = max(t_max, t);
    }
    // 7 bits a channel, the top bit repeated below
    vec3 q0 = clamp(floor(clamp(mean.rgb + axis3 * t_min, 0.0, 255.0) * (127.0 / 255.0) + 0.5), 0.0, 127.0);
    vec3 q1 = clamp(floor(clamp(mean.rgb + axis3 * t_max, 0.0, 255.0) * (127.0 / 255.0) + 0.5), 0.0, 127.0);
    const vec3 base = q0 * 2.0 + floor(q0 * (1.0 / 64.0));
    const vec3 span = q1 * 2.0 + floor(q1 * (1.0 / 64.0)) - base;
    const float span2 = dot(span, span);
    const float scale = span2 > 0.0 ? 3.0 / span2 : 0.0;
    float a0 = lo.a;
    float a1 = hi.a;
    const bool flip = clamp(floor(dot(px[0].rgb - base, span) * scale + 0.5), 0.0, 3.0) >= 2.0;
    const bool alpha_flip = clamp(floor((px[0].a - a0) * alpha_scale + 0.5), 0.0, 3.0) >= 2.0;
    uint colour_bits = 0u;
    uint alpha_bits = 0u;
    for (int i = 0; i < 16; ++i) {
        const uint c = uint(clamp(floor(dot(px[i].rgb - base, span) * scale + 0.5), 0.0, 3.0));
        const uint a = uint(clamp(floor((px[i].a - a0) * alpha_scale + 0.5), 0.0, 3.0));
        colour_bits |= (flip ? 3u - c : c) << (2 * i);
        alpha_bits |= (alpha_flip ? 3u - a : a) << (2 * i);
    }
    if (flip) {
        const vec3 q = q0;
        q0 = q1;
        q1 = q;
    }
    if (alpha_flip) {
        const float a = a0;
        a0 = a1;
        a1 = a;
    }
    // (each index string: the first index's one bit, then 15 x 2)
    colour_bits = ((colour_bits & ~3u) >> 1) | (colour_bits & 1u);
    alpha_bits = ((alpha_bits & ~3u) >> 1) | (alpha_bits & 1u);
    const uvec3 a = uvec3(q0);
    const uvec3 b = uvec3(q1);
    const uint alpha0 = uint(a0);
    const uint alpha1 = uint(a1);
    // Mode 5: bit 5; rotation (0) at 6; R0 R1 G0 G1 B0 B1 (7 bits each) from bit 8; A0 at 50, A1 at 58 (8 bits each);
    // the colour indices from 66 (31 bits), the alpha indices from 97 (31 bits)
    return uvec4(0x20u | (a.r << 8) | (b.r << 15) | (a.g << 22) | (b.g << 29),
                 (b.g >> 3) | (a.b << 4) | (b.b << 11) | (alpha0 << 18) | (alpha1 << 26),
                 (alpha1 >> 6) | (colour_bits << 2),
                 (colour_bits >> 30) | (alpha_bits << 1));
}

// A BC4 block (one of BC5's two) of one channel's 16 values: the eight-value mode (the first endpoint the greater),
// indices 0 and 1 the endpoints, 2..7 the ramp from the first to the second.
uvec2 EncodeBc4(in float v[16]) {
    float lo = v[0];
    float hi = v[0];
    for (int i = 1; i < 16; ++i) {
        lo = min(lo, v[i]);
        hi = max(hi, v[i]);
    }
    const float scale = hi > lo ? 7.0 / (hi - lo) : 0.0;
    uint first = 0u;
    uint second = 0u;
    for (int i = 0; i < 8; ++i) {
        // (how far from the least value, 0..7: 7 is the first endpoint, 0 the second)
        const uint a = uint(clamp(floor((v[i] - lo) * scale + 0.5), 0.0, 7.0));
        const uint b = uint(clamp(floor((v[i + 8] - lo) * scale + 0.5), 0.0, 7.0));
        first |= (a == 7u ? 0u : (a == 0u ? 1u : 8u - a)) << (3 * i);
        second |= (b == 7u ? 0u : (b == 0u ? 1u : 8u - b)) << (3 * i);
    }
    if (hi <= lo) {
        first = 0u;
        second = 0u;
    }
    return uvec2(uint(hi) | (uint(lo) << 8) | (first << 16), (first >> 16) | (second << 8));
}
