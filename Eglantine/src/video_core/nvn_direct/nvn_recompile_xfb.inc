// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_XFB, vka_draw.c "Transform feedback"): the capture variant of a program's last stage before the rasterizer, included by nvn_recompile.c.
// Which outputs a program captures is in its control section (GLSLC writes it there, the game's own driver turns it into the 3D engine's stream-out registers: per buffer
// a stream, a varying count and a stride, and 128 bytes that each name an output word, 28-31 the position, 32 + 4 n generic n). WHERE in the section they are, no source at
// hand tells (no NVN1 section with a capture was on the PC when this was written, 2026-12-25), so the place is FOUND, not assumed: four rows of 128 bytes whose bytes all
// name outputs this shader's header (SPH output map) says it writes, each at most once, and beside them the counts and strides that fit the rows (xfb_find). Nothing that
// fits: a red line, the section's words in the log, and the captures are skipped as before. The first programs' places and layouts are logged: the places must be the same
// for every program of a game. DM_VK_XFB_CTL=<rows>,<counts>,<strides>,<step> (hex byte offsets; step: from one buffer's word to the next's; read at each program's first
// capture) gives the places by hand. The variant is translated again each run: it is not in the kept translations, the prewarm list or the shaders-ahead jobs, which know a
// shader by its key only and would mix it up with the plain one
typedef struct { nvn_direct_xfb x; vka_shader* sh; int ok; } xfb_ent;
static rc_map g_xfb;   // slot -> xfb_ent (under g_mu)
#define XFB_ROW 128u
// Bit i of a graphics header's output map: output word i (attribute address / 4) is written. The map follows the input map (SPH bits 400-639)
static int xfb_written(const uint8_t* sph, unsigned i) { return i < 240 && (sph[(400 + i) >> 3] >> ((400 + i) & 7) & 1); }
// The rows at r: their lengths in n; returns how many outputs they name, 0 = these are not capture rows
static unsigned xfb_rows(const uint8_t* r, const uint8_t* sph, uint32_t n[4]) {
    uint8_t seen[32] = {0}; unsigned all = 0;
    for (unsigned b = 0; b < 4; b++) {
        n[b] = 0;
        for (unsigned i = 0; i < XFB_ROW; i++) {
            const unsigned a = r[b * XFB_ROW + i];
            if (a == 0 || a == 0xff) { if (i == 0 && b == 0) return 0; continue; }   // (a word left out, or past the end; the first buffer always captures)
            if ((i && !n[b]) || !xfb_written(sph, a) || (seen[a >> 3] >> (a & 7) & 1)) return 0;
            seen[a >> 3] |= (uint8_t)(1u << (a & 7)); n[b] = i + 1; all++;
        }
    }
    return all;
}
static int xfb_counts(const uint8_t* c, uint32_t size, uint32_t at, uint32_t step, const uint32_t n[4]) {
    if (at < 8 || at + 3 * step + 4 > size) return 0;
    for (unsigned b = 0; b < 4; b++) if (rd32(c, at + b * step) != n[b]) return 0;
    return 1;
}
// 2: every stride is exactly its row, 1: each holds its row (a multiple of 4, at most 2048 bytes), 0: these are no strides
static int xfb_strides(const uint8_t* c, uint32_t size, uint32_t at, uint32_t step, const uint32_t n[4]) {
    if (at < 8 || at + 3 * step + 4 > size) return 0;
    int exact = 2;
    for (unsigned b = 0; b < 4; b++) {
        const uint32_t v = rd32(c, at + b * step);
        if (!n[b]) { if (v) return 0; continue; }
        if (v < 4 * n[b] || v > 2048 || (v & 3)) return 0;
        if (v != 4 * n[b]) exact = 1;
    }
    return exact;
}
// The place in an NVN1 section, read from a role-playing game's four capturing programs (xc457, 2026-12-25), the same in all of them: at 0xdc a byte for each captured output
// (0x20 + n: generic n), at 0x4dc how many components of it, at 0x6dc the stride, at 0x6e8 how many outputs. Vertex programs 0871803a7d1236e8 and 122eece754abf575: 20 / 4 / 16 bytes / 1;
// geometry programs c01e3ade8e15a842 and 293ecebc0136519b: 20-2a / 3 4 4 4 4 4 4 4 4 4 4 / 172 bytes (= 4 * 43) / 11. Only captures into ONE buffer were met: where the section puts a second
// one, and the position's number, is not known, so anything else there is refused. Every named component must be one the shader's header says it writes, and the stride exactly their sum
static int xfb_nvn1(const uint8_t* c, uint32_t size, const uint8_t* sph, nvn_direct_xfb* x, char* how, size_t hown) {
    if (size < 0x6f0 || nvn2_control(c)) return 0;
    const uint32_t n = rd32(c, 0x6e8), stride = rd32(c, 0x6dc); uint32_t w = 0;
    if (!n || n > 32 || !stride || stride > 512 || rd32(c, 0x6e0) || rd32(c, 0x6e4)) return 0;
    for (uint32_t i = n; i < 0x400; i++) if (c[0xdc + i]) return 0;
    for (uint32_t i = n; i < 0x200; i++) if (c[0x4dc + i]) return 0;
    for (uint32_t i = 0; i < n; i++) {
        const unsigned id = c[0xdc + i], k = c[0x4dc + i];
        if (id < 0x20 || id > 0x3f || !k || k > 4 || w + k > XFB_ROW) return 0;
        for (unsigned j = 0; j < k; j++) {
            const unsigned a = 32 + 4 * (id - 0x20) + j;
            if (!xfb_written(sph, a) || memchr(x->attr[0], (int)a, w)) return 0;
            x->attr[0][w++] = (uint8_t)a;
        }
    }
    if (stride != 4 * w) return 0;
    x->count[0] = w; x->stride[0] = stride;
    snprintf(how, hown, "%u outputs at 0xdc, components at 0x4dc, stride at 0x6dc, their number at 0x6e8", n);
    return 1;
}
static int xfb_find(const uint8_t* c, uint32_t size, const uint8_t* sph, nvn_direct_xfb* x, char* how, size_t hown) {
    static const uint32_t steps[3] = {4, 12, 16};
    uint32_t rows = 0, n[4] = {0}, best = 0, ca = 0, sa = 0, step = 0; int fit = 0, streams = 0;
    unsigned h[4]; const char* const e = getenv("DM_VK_XFB_CTL");
    memset(x, 0, sizeof *x);
    if (e && *e && sscanf(e, "%x,%x,%x,%x", &h[0], &h[1], &h[2], &h[3]) == 4) {
        if (h[0] > size || h[1] > size || h[2] > size || h[3] > 64 || h[0] + 4 * XFB_ROW > size || h[1] + 3 * h[3] + 4 > size || h[2] + 3 * h[3] + 4 > size) { snprintf(how, hown, "DM_VK_XFB_CTL is outside the section (%#x bytes)", size); return 0; }
        rows = h[0]; ca = h[1]; sa = h[2]; step = h[3]; fit = 2;
        for (unsigned b = 0; b < 4; b++) if ((n[b] = rd32(c, ca + b * step)) > XFB_ROW) { snprintf(how, hown, "DM_VK_XFB_CTL: buffer %u counts %u words", b, n[b]); return 0; }
        if (!n[0] && !n[1] && !n[2] && !n[3]) { snprintf(how, hown, "DM_VK_XFB_CTL: no words captured"); return 0; }
    } else if (xfb_nvn1(c, size, sph, x, how, hown)) {
        return 1;
    } else {
        memset(x, 0, sizeof *x);
        // (most outputs named wins: rows met a word late name fewer; the lowest place on a tie)
        for (uint32_t at = 0x24; at + 4 * XFB_ROW <= size; at += 4) { uint32_t t[4]; const unsigned k = xfb_rows(c + at, sph, t); if (k >= 2 && k > best) { best = k; rows = at; memcpy(n, t, sizeof n); } }
        if (!best) { snprintf(how, hown, "no rows of captured outputs found"); return 0; }
        // Counts and strides side by side (a struct a buffer, or two arrays), strides that are exactly their rows first; then strides alone that are
#define XFB_IN_ROWS(at, step) ((at) + 3 * (step) + 4 > rows && (at) < rows + 4 * XFB_ROW)
        for (int want = 2; want >= 1 && !fit; want--)
            for (int k = 0; k < 3 && !fit; k++)
                for (uint32_t at = 0x24; at + 4 <= size && !fit; at += 4) {
                    if (XFB_IN_ROWS(at, steps[k]) || !xfb_counts(c, size, at, steps[k], n)) continue;
                    const uint32_t near[4] = {at + 4, at - 4, at + 16, at - 16};
                    const int j0 = k == 0 ? 2 : 0;
                    for (int j = j0; j < j0 + 2 && !fit; j++) if (!XFB_IN_ROWS(near[j], steps[k]) && xfb_strides(c, size, near[j], steps[k], n) >= want) { fit = want; ca = at; sa = near[j]; step = steps[k]; }
                }
        for (int k = 0; k < 3 && !fit; k++)
            for (uint32_t at = 0x24; at + 4 <= size && !fit; at += 4)
                if (!XFB_IN_ROWS(at, steps[k]) && xfb_strides(c, size, at, steps[k], n) == 2) { fit = 3; sa = at; step = steps[k]; }
#undef XFB_IN_ROWS
        if (!fit) { snprintf(how, hown, "rows of captured outputs at %#x (%u, %u, %u, %u words), no counts and strides that fit them", rows, n[0], n[1], n[2], n[3]); return 0; }
    }
    for (unsigned b = 0; b < 4; b++) {
        x->count[b] = n[b]; x->stride[b] = n[b] ? rd32(c, sa + b * step) : 0;
        memcpy(x->attr[b], c + rows + b * XFB_ROW, XFB_ROW);
        if (n[b] && (x->stride[b] < 4 * n[b] || (x->stride[b] & 3) || x->stride[b] > 2048)) { snprintf(how, hown, "buffer %u: stride %u for %u words", b, x->stride[b], n[b]); return 0; }
    }
    // The stream: in a struct of three words {stream, count, stride} the first. Not looked for elsewhere: stream 0 then
    if (step == 12 && ca >= 0x28 && ca + 4 == sa) {
        streams = 1;
        for (unsigned b = 0; b < 4; b++) { x->stream[b] = rd32(c, ca - 4 + b * step); if (x->stream[b] > 3) streams = 0; }
        if (!streams) memset(x->stream, 0, sizeof x->stream);
    }
    if (fit == 3) snprintf(how, hown, "rows at %#x, strides at %#x, %u bytes from buffer to buffer (counts not found: the rows' lengths)", rows, sa, step);
    else snprintf(how, hown, "rows at %#x, counts at %#x, strides at %#x, %u bytes from buffer to buffer%s", rows, ca, sa, step, streams ? ", streams before the counts" : "");
    return 1;
}
static void xfb_dump(uint64_t key, const uint8_t* c, uint32_t size) {   // the section's words that are not 0, 16 bytes a piece
    char b[900]; size_t k = 0; b[0] = 0;
    for (uint32_t o = 0; o < size; o += 16) {
        static const uint8_t z[16]; const uint32_t m = size - o < 16 ? size - o : 16;
        if (memcmp(c + o, z, m)) {
            k += (size_t)snprintf(b + k, sizeof b - k, " %03x:", o);
            for (uint32_t i = 0; i + 4 <= m; i += 4) k += (size_t)snprintf(b + k, sizeof b - k, i ? ".%08x" : "%08x", rd32(c, o + i));
        }
        if (k > sizeof b - 64 || (o + 16 >= size && k)) { VLOG("transform feedback: control section of %016llx:%s", (unsigned long long)key, b); k = 0; b[0] = 0; }
    }
}
// Program p's stage st (0, 2 or 4) with its outputs captured; *x what it captures. discard: nothing is rasterized, so the captured position keeps the depth the game's
// program wrote (the plain translation ends by converting z to Vulkan's range). NULL: not made (a red line said why, once a program)
vka_shader* vka_rc_xfb_shader(const prog_t* p, int st, int discard, const nvn_direct_xfb** x) {
    uint64_t key = 0; *x = NULL;
    const int i = vka_rc_prog_stage(p, st, &key);
    const rc_control* control = i >= 0 ? rc_control_of(key) : NULL;
    if (!control) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("transform feedback: no control section of the program's stage %d: not captured", st); return NULL; }
    const int gl_depth = !vka_depth_zero();
    const uint32_t prim_inputs = st == 2 ? vka_rc_gs_input() : 0;
    const uint64_t mark = discard && gl_depth ? 0x7866622d6b656570ull : 0x7866622d63617074ull;
    const uint64_t slot = rc_key(rc_translation_slot(key, prim_inputs, st, gl_depth, vka_rc_vin_types()) ^ mark);
    ol_lock(&g_mu); rc_ent* en = rc_find(&g_xfb, slot); xfb_ent* r = en ? en->val : NULL; ol_unlock(&g_mu);
    if (!r) {
        pthread_mutex_lock(&g_make_mu);
        ol_lock(&g_mu); en = rc_find(&g_xfb, slot); r = en ? en->val : NULL; ol_unlock(&g_mu);
        if (!r && (r = calloc(1, sizeof *r))) {
            static _Atomic int told; const int tell = atomic_fetch_add(&told, 1) < 24;
            char why[300] = "", how[200] = ""; uint32_t ncode = 0, a, c1e; rc_c1_range(control, &a, &c1e);
            uint8_t* const code = rc_copy_code(p->sd[i].data, control, &ncode);
            const uint32_t head = nvn2_control(control->bytes) ? 0 : 0x30;   // (the shader header in the code area: NVN1's after 0x30 bytes)
            if (!code || ncode < head + 0x50) snprintf(why, sizeof why, "its code area is not readable");
            else if (!xfb_find(control->bytes, control->size, code + head, &r->x, how, sizeof how)) snprintf(why, sizeof why, "%s", how);
            else {
                nvn_direct_shader o; uint64_t vin = 0; r->x.keep_depth = (uint32_t)(discard != 0);
                t_xfb = &r->x; const int ok = rc_translate(p->sd[i].data, code, ncode, control, t_draw, prim_inputs, gl_depth, &o, &vin, why, sizeof why, NULL); t_xfb = NULL;
                if (ok) {
                    rc_shader t = {.st = st}; const int c1 = a < c1e && c1e <= ncode;
                    rc_make(&t, rc_key(key ^ mark ^ (st == 2 ? (uint64_t)prim_inputs << 32 : 0)), &o, control, c1 ? code + a : NULL, c1 ? c1e - a : 0, vin, prim_inputs, why, sizeof why);
                    if (t.sh && !*why) { t.sh->xfb = 1; t.sh->src_key = key; r->sh = t.sh; r->ok = 1; }
                    vka_shader_translated_free(&o);
                }
            }
            if (tell || !r->ok) {
                char b[420]; size_t k = 0; b[0] = 0;
                for (unsigned j = 0; j < 4; j++) if (r->x.count[j] && k < sizeof b - 80) {
                    k += (size_t)snprintf(b + k, sizeof b - k, "; buffer %u: stride %u, words", j, r->x.stride[j]);
                    for (unsigned w = 0; w < r->x.count[j] && k < sizeof b - 40; w++) k += (size_t)snprintf(b + k, sizeof b - k, " %u", r->x.attr[j][w]);
                }
                static _Atomic int bad;
                if (r->ok) VLOG("transform feedback: shader %016llx (NVN stage %d) captures (28-31 the position, 32 + 4 n generic n): %s%s", (unsigned long long)key, st, how, b);
                else if (atomic_fetch_add(&bad, 1) < 32) VRED("transform feedback: shader %016llx (NVN stage %d) not made with its capture: %s%s; its captures are skipped", (unsigned long long)key, st, *why ? why : "refused", b);
            }
            static _Atomic int dumps; if ((!r->ok || tell) && atomic_fetch_add(&dumps, 1) < 4) xfb_dump(key, control->bytes, control->size);
            free(code);
            ol_lock(&g_mu); rc_put(&g_xfb, slot, r); ol_unlock(&g_mu);
        }
        pthread_mutex_unlock(&g_make_mu);
    }
    if (!r || !r->ok) return NULL;
    *x = &r->x; return r->sh;
}
