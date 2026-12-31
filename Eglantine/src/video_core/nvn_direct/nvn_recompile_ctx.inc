// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// nvn_recompile_ctx.inc, a part of nvn_recompile.c: what a translation asks about its draw, a constant or a texture (rc_ctx, the
// translating thread's).
// (EglantinePS5) A constant the draw has bound could not be read while this thread translated: the translation holds a 0 for it and is good
// for this run at most, so it is
// not written to the file (it came back, wrong, at every later start)
static _Thread_local int t_rc_unread;
static uint32_t rc_cbuf(void* ctx, uint32_t bank, uint32_t off) {
    rc_ctx* x = ctx; uint32_t v = 0;
    if (bank == 1) {   // the shader's own constants (rc_c1_range)
        uint32_t a, e; rc_c1_range(x->control, &a, &e);
        if (a <= e && e <= x->ncode && off <= e - a && e - a - off >= 4) memcpy(&v, x->code + a + off, 4);
        return v;
    }
    if (!x->d) return 0;
    if (bank == 0 && x->st == 5 && nvn2_control(x->control->bytes)) {
        if (!x->have_cs) { cs_c0_fill(x->control->bytes, &x->d->b, x->cs_c0); x->have_cs = 1; }
        if (off + 4 <= DMSH_DRV_SIZE) memcpy(&v, x->cs_c0 + off, 4);
        return v;
    }
    int i = bank == 0 ? 0 : bank == 2 ? 1 : bank == DMSH_PUSH_BANK ? 2 : -1;
    if (i >= 0) {
        if (!x->have[i]) { vka_drv_fill(&x->d->b, x->st, (int)bank, 0, x->drv[i]); x->have[i] = 1; }
        if (off + 4 <= vka_drv_size((int)bank)) memcpy(&v, x->drv[i] + off, 4);
        return v;
    }
    if (bank >= 3 && bank < 19) {
        const vka_range* u = &x->d->b.ubo[x->st][bank - 3];
        if (u->addr && (!u->size || off + 4 <= u->size) && !rc_read(NULL, u->addr + off, &v, 4)) { v = 0; t_rc_unread = 1; }
    }
    return v;
}
int vka_tex_id_format(int id);   // vka_tex.c
static int rc_texture(void* ctx, uint32_t handle, uint32_t* target, int32_t* vk_format) {
    (void)ctx;
    int id = (int)(handle & 0xfffff), t = -1, f = -1;
    if (id) vka_tex_id_info(id, &t, &f);   // (EglantinePS5, guest-reads: both without the table lock when it can, vka_tex.c)
    if (t < 0) return 0;
    vka_fmt vf; *target = (uint32_t)t; *vk_format = f >= 0 && vka_fmt_of(f, &vf) ? (int32_t)vf.view : 0;
    return 1;
}

