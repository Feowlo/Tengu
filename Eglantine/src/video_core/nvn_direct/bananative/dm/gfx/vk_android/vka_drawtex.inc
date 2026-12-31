// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// vka_drawtex.inc, a part of vka_exec.c: nvnCommandBufferDrawTexture, on the replay thread. A rectangle of a texture (texels) into a rectangle of the bound
// colour targets (window pixels, which are the image's rows as the scissor's are), with no shader of the game's: some games put their movie frames on the
// screen with it, and it was left out. Made as a filtered copy, cut to the scissor. Blending and the colour mask are not applied (said once).
// The target's side cut to [lo, hi), the texture's with it; 0: nothing left
static int dt_clip(float *d0, float *d1, float *s0, float *s1, float lo, float hi) {
    // mirrored: the texture's side runs backwards instead
    if (*d0 > *d1) { float t = *d0; *d0 = *d1; *d1 = t; t = *s0; *s0 = *s1; *s1 = t; }
    if (!(*d1 > *d0) || *d1 <= lo || *d0 >= hi) return 0;
    const float k = (*s1 - *s0) / (*d1 - *d0);
    if (*d0 < lo) { *s0 += (lo - *d0) * k; *d0 = lo; }
    if (*d1 > hi) { *s1 -= (*d1 - hi) * k; *d1 = hi; }
    return 1;
}
static int32_t dt_round(float v, uint32_t max) { const float r = v + 0.5f; return r <= 0 ? 0 : r >= (float)max ? (int32_t)max : (int32_t)r; }
static void draw_texture(const p_draw_tex *c) {
    if (S.rc_skip || !S.has_rt) return;
    const int id = (int)(c->h & 0xfffff);
    vka_rp_end();
    vka_img *s = id ? vka_tex_id_img(id, g_cb) : NULL;
    if (!s) { VRED_ONCE("DrawTexture of texture ID %d, which has no image: skipped", id); return; }
    vka_tex_unscale(s, g_cb, "DrawTexture");
    uint32_t sl = 0, sy = 0; vka_tex_id_sub(id, &sl, &sy);
    if (!vka_img_lv(s, &sl) || sy >= s->layers) return;
    VkFormatProperties sp, dp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, s->f.vk, &sp);
    for (int i = 0; i < S.rt.n && i < 8; i++) {
        if (!S.rt.color[i]) continue;
        vka_img *d = vka_tex_get(S.rt.color[i], g_cb);
        if (!d || d == s) continue;
        vk.vkGetPhysicalDeviceFormatProperties(V.pd, d->f.vk, &dp);
        if (s->f.kind != d->f.kind || s->f.kind >= 3 || s->samples > 1 || d->samples > 1 || s->tall || d->tall || !(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
            !(dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
            VRED_ONCE("DrawTexture of format %#x into %#x (%u and %u samples): no filtered copy between them: skipped", s->d.format, d->d.format, s->samples, d->samples);
            continue;
        }
        if (!vka_tex_own_w(d, g_cb)) continue;
        uint32_t lv, l0, nl, w, h; rt_range(d, &S.rt.cview[i], S.rt.has_cview[i], &lv, &l0, &nl);
        if (lv >= d->levels || !nl) continue;
        VkRect2D rc; scissored(&S, d, lv, 0, &rc); if (!rc.extent.width) continue;
        level_size(s, sl, &w, &h);
        const float k = d->scaled ? (float)vka_scale_up / (float)(1u << vka_scale_shift) : 1.0f;   // (the render scale)
        float dx0 = c->d.x0 * k, dx1 = c->d.x1 * k, dy0 = c->d.y0 * k, dy1 = c->d.y1 * k, sx0 = c->s.x0, sx1 = c->s.x1, sy0 = c->s.y0, sy1 = c->s.y1;
        if (!dt_clip(&dx0, &dx1, &sx0, &sx1, (float)rc.offset.x, (float)rc.offset.x + (float)rc.extent.width) ||
            !dt_clip(&dy0, &dy1, &sy0, &sy1, (float)rc.offset.y, (float)rc.offset.y + (float)rc.extent.height)) continue;
        const uint32_t xe = (uint32_t)rc.offset.x + rc.extent.width, ye = (uint32_t)rc.offset.y + rc.extent.height;
        const int is3d = d->d.target == NVN_TEXTURE_TARGET_3D, z = is3d ? (int)l0 : 0;
        VkImageBlit r = {{VK_IMAGE_ASPECT_COLOR_BIT, sl, sy, 1}, {{dt_round(sx0, w), dt_round(sy0, h), 0}, {dt_round(sx1, w), dt_round(sy1, h), 1}},
                         {VK_IMAGE_ASPECT_COLOR_BIT, lv, is3d ? 0 : l0, 1}, {{dt_round(dx0, xe), dt_round(dy0, ye), z}, {dt_round(dx1, xe), dt_round(dy1, ye), z + 1}}};
        if (r.srcOffsets[0].x == r.srcOffsets[1].x || r.srcOffsets[0].y == r.srcOffsets[1].y || r.dstOffsets[0].x == r.dstOffsets[1].x || r.dstOffsets[0].y == r.dstOffsets[1].y) continue;
        const int lin = s->f.kind == 0 && (sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
        vka_barrier(g_cb);
        vk.vkCmdBlitImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r, lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        vka_img_written(d); g_stat_ops++;
        static int said; if (!said++) VLOG("DrawTexture: made as a filtered copy (format %#x into %#x); blending and the colour mask are not applied", s->d.format, d->d.format);
    }
    vka_barrier(g_cb);
}
