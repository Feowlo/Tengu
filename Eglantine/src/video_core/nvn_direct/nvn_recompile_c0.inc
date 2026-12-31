// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Included by nvn_recompile.c: the driver constants of a native (NVN2) compute program, laid out as its control section says
// ---------- NVN2 compute's c[0] ----------
// The handles are four tables one behind the other: combined textures (hb), separate textures (tb), separate samplers (pb), images (ib). Only the first
// and the last were known
// here, and a separate texture or sampler was taken for an image: a racing game's compute programs that light its course and its characters from probes
// read an image's
// handle as their sampler's (sampler 0) and wrote to image slot 1, which is empty: no light but the sun's
typedef struct { unsigned ub, sb, hb, tb, pb, ib, size, push; } cs_layout;
static cs_layout cs_layout_of(const uint8_t* c) {
    cs_layout l; l.push = c[0xa9] * 4u;
    unsigned ubos = c[0xb1], ssbos = c[0xb2], textures = c[0xb3], septex = c[0xb4], samplers = c[0xb5]; uint16_t size; memcpy(&size, c + 0xba, 2);
    l.ub = 0x10 + ((l.push + 15) & ~15u); l.sb = l.ub + DMSH_C0_ROW * ubos; l.hb = l.sb + DMSH_C0_ROW * ssbos; l.tb = l.hb + DMSH_C2_ROW * textures; l.pb = l.tb + DMSH_C2_ROW * septex;
    l.ib = l.pb + DMSH_C2_ROW * samplers; l.size = size;
    return l;
}
static void put_range(uint8_t* d, unsigned at, const vka_range* r) {
    if (at + 12 > DMSH_DRV_SIZE) return;
    uint64_t a = nvn_direct_guest_of(r->addr); uint32_t n = (uint32_t)r->size;   // the game's address, as vka_drv_fill writes them
    memcpy(d + at, &a, 8); memcpy(d + at + 8, &n, 4);
}
static void cs_c0_fill(const uint8_t* control, const vka_bstate* s, uint8_t* d) {
    memset(d, 0, DMSH_DRV_SIZE);
    cs_layout l = cs_layout_of(control);
    memcpy(d + DMSH_C0_DISPATCH_NVN2, s->dispatch, 12);
    memcpy(d + 0x10, s->push[1], l.push < DMSH_PUSH_SIZE ? l.push : DMSH_PUSH_SIZE);
    for (unsigned r = 0; l.ub + DMSH_C0_ROW * r < l.sb && r < 16; r++) put_range(d, l.ub + DMSH_C0_ROW * r, &s->ubo[5][r]);
    for (unsigned r = 0; l.sb + DMSH_C0_ROW * r < l.hb && r < 16; r++) put_range(d, l.sb + DMSH_C0_ROW * r, &s->ssbo[5][r]);
    for (unsigned t = 0; l.hb + DMSH_C2_ROW * t < l.tb && l.hb + DMSH_C2_ROW * t + 4 <= DMSH_DRV_SIZE; t++) { uint32_t h = (uint32_t)vka_tex_slot(s, 5, t); memcpy(d + l.hb + DMSH_C2_ROW * t, &h, 4); }
    for (unsigned a = l.tb; a < l.ib && a + 4 <= DMSH_DRV_SIZE; a += DMSH_C2_ROW) {   // (separate textures, then separate samplers)
        uint32_t h = (uint32_t)vka_c2_handle(s, 5, a < l.pb ? DMSH_C2_SEPTEX + a - l.tb : DMSH_C2_SAMP + a - l.pb); memcpy(d + a, &h, 4);
    }
    for (unsigned i = 0; l.ib + DMSH_C2_ROW * i < l.size && i < 32 && l.ib + DMSH_C2_ROW * i + 4 <= DMSH_DRV_SIZE; i++) { uint32_t h = (uint32_t)s->img[5][i]; memcpy(d + l.ib + DMSH_C2_ROW * i, &h, 4); }
}
void vka_rc_cs_c0(const vka_shader* sh, const vka_bstate* s, uint8_t* d) {
    if (sh && sh->nvn2_control) cs_c0_fill(sh->nvn2_control, s, d); else memset(d, 0, DMSH_DRV_SIZE);
}
