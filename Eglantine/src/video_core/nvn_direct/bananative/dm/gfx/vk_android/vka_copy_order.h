// SPDX-FileCopyrightText: Copyright 2026 Tengu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Part of vka_exec.c.
#pragma once

// EglantinePS5: a copy between RGBA8 and BGRA8 (as textures, or as the copy's views say) keeps the colours, not the bytes: the console's
// copy converts between its two sides' formats. A video player's frames came out with red and blue swapped (RGBA8 to a BGRA8 texture).
static int rgba8_order(int f) {
    if (f >= 0x99 && f <= 0x9C) return 2;
    return f == 0x25 || f == 0x6D || f == 0x37 || f == 0x38;
}
static int copy_swaps(const p_copy_t2t *c) {
    const int si = rgba8_order(c->src->d.format), di = rgba8_order(c->dst->d.format);
    const int so = c->has_sv && c->sv.set_format ? rgba8_order(c->sv.format) : si, dn = c->has_dv && c->dv.set_format ? rgba8_order(c->dv.format) : di;
    const int swaps = si && di && si != di && so && dn && so != dn;
    static uint64_t n;
    if (swaps && (++n <= 2 || !(n & (n - 1))))
        VLOG("texture copy between RGBA8 and BGRA8 (%#x to %#x): the colours are kept (%llu so far)", c->src->d.format, c->dst->d.format, (unsigned long long)n);
    return swaps;
}
