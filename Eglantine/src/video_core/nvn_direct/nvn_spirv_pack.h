// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (first-view; DM_VK_SPEC_PACK): a SPIR-V module rearranged so that zstd makes it smaller, and back; no loss, for any words (a module or not).
// The instructions' first words (length and opcode) go into a stream of their own, every other word becomes its distance to one past the highest ID met so far
// (most operands are IDs made a few instructions before), and each stream is stored by byte plane. Ten modules of 0.4-1.0 MB: zstd 1 of the words 3.8 times
// smaller, zstd 3 of this 6.6; thirty of 3-250 KB: 3.9 and 4.9. nvn_recompile_ahead.inc gsm_pack; host check: tools/check-spirv-pack.sh
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline size_t spk_bound(size_t words) { return words * 4 + 4; }   // the bytes spk_put writes
static inline void spk_planes(uint8_t* to, size_t n, size_t i, uint32_t v) { to[i] = (uint8_t)v; to[n + i] = (uint8_t)(v >> 8); to[2 * n + i] = (uint8_t)(v >> 16); to[3 * n + i] = (uint8_t)(v >> 24); }
static inline uint32_t spk_word(const uint8_t* p, size_t n, size_t i) { return p[i] | (uint32_t)p[n + i] << 8 | (uint32_t)p[2 * n + i] << 16 | (uint32_t)p[3 * n + i] << 24; }
enum { SPK_HEAD = 5 };   // the module's header words, kept as they are (word 3: the ID bound)
static inline void spk_put(const uint32_t* w, size_t words, uint8_t* out) {
    size_t ni = 0;
    for (size_t i = SPK_HEAD; i < words; ni++) { const size_t n = w[i] >> 16; i += n ? n : 1; }
    const uint32_t count = (uint32_t)ni; memcpy(out, &count, 4); out += 4;
    const size_t head = words < SPK_HEAD ? words : SPK_HEAD;
    memcpy(out, w, head * 4); out += head * 4;
    if (words <= SPK_HEAD) return;
    const size_t no = words - SPK_HEAD - ni; const uint32_t bound = w[3];
    uint8_t *const a = out, *const b = out + ni * 4;
    uint32_t top = 0; size_t k = 0, o = 0;
    for (size_t i = SPK_HEAD; i < words; k++) {
        size_t n = w[i] >> 16; if (!n) n = 1;
        spk_planes(a, ni, k, w[i]);
        for (size_t j = 1; j < n && i + j < words; j++) { const uint32_t v = w[i + j]; spk_planes(b, no, o++, top + 1 - v); if (v > top && v < bound) top = v; }
        i += n;
    }
}
static inline int spk_get(const uint8_t* in, size_t bytes, uint32_t* w, size_t words) {   // 1 = the module's words; 0 = not what spk_put wrote for that many
    if (bytes != spk_bound(words)) return 0;
    uint32_t count; memcpy(&count, in, 4); in += 4;
    const size_t head = words < SPK_HEAD ? words : SPK_HEAD;
    memcpy(w, in, head * 4); in += head * 4;
    if (words <= SPK_HEAD) return count == 0;
    const size_t ni = count; if (ni > words - SPK_HEAD) return 0;
    const size_t no = words - SPK_HEAD - ni; const uint32_t bound = w[3];
    const uint8_t *const a = in, *const b = in + ni * 4;
    uint32_t top = 0; size_t i = SPK_HEAD, o = 0;
    for (size_t k = 0; k < ni; k++) {
        if (i >= words) return 0;
        const uint32_t h = spk_word(a, ni, k); size_t n = h >> 16; if (!n) n = 1;
        w[i] = h;
        for (size_t j = 1; j < n && i + j < words; j++) { if (o >= no) return 0; const uint32_t v = top + 1 - spk_word(b, no, o++); w[i + j] = v; if (v > top && v < bound) top = v; }
        i += n;
    }
    return i >= words && o == no;
}
// 128 bits over the bytes (a code area compared by them instead of kept)
static inline void spk_hash(const uint8_t* p, size_t n, uint64_t h[2]) {
    uint64_t a = 0x9E3779B97F4A7C15ull ^ n, b = 0xC2B2AE3D27D4EB4Full + n;
    for (size_t i = 0; i < n; i += 8) {
        uint64_t v = 0; memcpy(&v, p + i, n - i < 8 ? n - i : 8);
        a = (a ^ v) * 0xff51afd7ed558ccdull; a ^= a >> 32;
        b = (b + v) * 0xc4ceb9fe1a85ec53ull; b ^= b >> 29; b += a;
    }
    h[0] = a; h[1] = b;
}
