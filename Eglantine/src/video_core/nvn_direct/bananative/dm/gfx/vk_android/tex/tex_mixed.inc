// Part of vka_tex.c. EglantinePS5: textures filled from two sides, some levels by copies of the GPU and the others by the CPU.
//
// A game that streams its textures makes a new, larger one, copies the small levels it already has into it with the GPU and has the CPU fill the large
// ones when they are read from the disc. The first copy made the image, filled from what the storage held then (zeros, or another texture's old bytes),
// and marked it as the GPU's (gpu_owned); what the CPU wrote afterwards was never looked at again: black or jumbled surfaces. Now a copy only takes the
// level it writes (cpl): while nothing else of the GPU has written the image (gw_other), a CPU write of its storage uploads the levels it touched, but
// for the copied ones. DM_VK_MIXED_FILL=0 (live): as before. Entry points: vka_img_copied, img_mixed, reup_mixed. Threads: the replay thread, with g_tmu
// held (but for vka_img_copied, which takes it).
void vka_img_copied_at(vka_img *im, uint32_t level, const char *file, int line) {   // level: of the image, not of the texture (vka_img_lv)
    if (!im) return;
    TMU_LOCK(); const uint8_t was = im->gw_other; pthread_mutex_unlock(&g_tmu);
    vka_img_written_at(im, file, line);
    TMU_LOCK(); im->gw_other = was; if (level < 32) im->cpl |= 1u << level; else im->gw_other = 1; pthread_mutex_unlock(&g_tmu);
}
static int img_mixed(vka_img *im) {
    const VkImageUsageFlags att = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    // (A pass of an image that is the GPU's already does not come by vka_img_written every time: what could be drawn into must never have been. LINEAR:
    // lin_refresh)
    return im->gpu_owned && im->cpl && !im->gw_other && im->from_mem && im->mem && !im->vpool && !im->rs && !im->scaled && !im->tall && !im->f.fx && im->f.kind < 3 && im->samples <= 1
        && !im->tas && im->ast != 1 && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && !((im->usage & att) && im->drawn[0]) && (!im->f.astc_bw || vka_astc_gpu_on())
        && !(im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) && !img_pool_dead(im) && VKA_ENV("DM_VK_MIXED_FILL", 1);
}
// Bytes [lo, hi) of its storage were written by the CPU: the levels there that no copy wrote, from the storage as it is now
static void reup_mixed(vka_img *im, VkCommandBuffer cb, uint64_t lo, uint64_t hi) {
    const vka_fmt *f = &im->f; const nvn_texdesc *d = &im->d; const int is3d = d->target == NVN_TEXTURE_TARGET_3D;
    if (f->astc_bw && is3d) return;   // (as upload_astc_gpu)
    im->stamp = nvn_dirty_now(); if (im->track) nvn_dirty_protect(im->mem, im->L.size);   // stamp, protect, then read (upload_tracked)
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
    uint8_t *own = gw_content(t.mem, t.L.size, &im->gw_seen); if (!own) own = unmapped_content(&t);
    const uint8_t *src = own; nvn_src_pages gpb = {0}; const nvn_src_pages *gp = own ? NULL : gsrc_pages(t.mem, t.L.size, GDP_UPLOAD, &src, &gpb);
    int batch = 0; VkCommandBuffer ub = f->astc_bw ? astc_gpu_batch(cb, &batch) : cb; uint32_t done = 0;
    for (uint32_t i = 0; i < im->levels && i < 32 && ub; i++) {
        if (im->cpl >> i & 1) continue;
        const uint32_t w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1, z = is3d ? (im->depth >> i ? im->depth >> i : 1) : 1, lv = i + im->base;
        const uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh; const size_t pitch = (size_t)bx * f->bpb, piece = pitch * by * z;
        for (uint32_t ly = 0; ly < im->layers && ub; ly++) {
            uint64_t off, len; sub_range(d, &im->L, lv, ly, &off, &len); vka_span s;
            if (!len || off >= hi || off + len <= lo) continue;
            if (!vka_scratch(f->astc_bw ? len : piece, f->astc_bw ? 256 : 16, &s)) { ub = VK_NULL_HANDLE; break; }
            if (f->astc_bw) {
                if (own) memcpy(s.ptr, own + off, len); else up_bytes_g(UP_COPY, s.ptr, t.mem + off, (size_t)len, GDP_ASTC);
                if (!astc_gpu_level(&ub, im, i, lv, ly, s.buf, s.off, len)) ub = VK_NULL_HANDLE;
            } else {
                if (deswz(d, lv, ly, src, gp, s.ptr, pitch)) { VRED_ONCE("texture serial %llu format %#x: no CPU deswizzle of its later content", (unsigned long long)im->serial, d->format); break; }
                const VkBufferImageCopy c = {s.off, bx * f->bw, by * f->bh, {im->aspect, i, ly, 1}, {0, 0, 0}, {w, h, z}};
                cp_record(ub, s.buf, im->img, 1, &c); ub = vka_up_point(ub);
            }
            done |= 1u << i;
        }
    }
    if (batch) vka_up_end();
    if (gp) free((void *)gp->pg);
    free(own);
    if (!done) return;
    static uint64_t n; if (++n <= 8 || !(n & (n - 1))) VLOG("texture serial %llu %ux%u format %#x: the CPU filled it after the GPU copied levels %#x into it: levels %#x from its storage (DM_VK_MIXED_FILL; %llu so far)",
        (unsigned long long)im->serial, im->w, im->h, d->format, im->cpl, done, (unsigned long long)n);
}
