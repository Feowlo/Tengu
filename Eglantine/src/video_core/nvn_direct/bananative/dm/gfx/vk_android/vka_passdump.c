// SPDX-License-Identifier: MIT
// EglantinePS5: DM_VK_PASS_DUMP=<seconds>[,<seconds>...] (default: unset, off; at most 8 times, rising): one frame's work in order, and what every pass left in its targets.
// Seconds count from the first draw. At each time the next frame after one of at least DM_VK_PASS_DUMP_DRAWS draws (default 300: a 3D scene, no loading screen) is taken and
// the log gets, each line starting with "pass dump":
//   pass N          its targets: serial, format, view format, and the image behind it (serial and format: another texture's image over the same memory shows here),
//                   load or clear; a target that is bound but left out of the Vulkan pass (which the replay does silently) says NOT DRAWN INTO
//   draw            the first draw of each pair of shaders in the pass: its state and the texture IDs it reads or writes (T<id>; each ID is described once a frame)
//   dispatch        shader, group counts, textures
//   indirect        (DM_VK_PASS_DUMP_IND, default 1, 0 = off) every indirect draw: its record as the GPU held it at the end of the pass (copied by the GPU, not read by the
//                   CPU early), the samples that passed its depth and stencil tests, and as memory holds them once the GPU is done: its first indices, the first attribute
//                   of its first three vertices, the start of the vertex stage's uniform buffers. count or instances 0: the culling left nothing, or its reset
//                   is wrong; indices or positions of no sense: their writer; all well and 0 samples: transform, cull face or depth; samples and an empty target: the shader
//   clear, copy     the game's clears and copies; draws a render condition skipped are counted in the pass's end line
//   sample          a target after its pass, an image a dispatch wrote, or a texture read by a dispatch or a pass of at most 4 draws: 16x9 texels read back from
//                   it. "map" shows them as rows of letters: the same letter = the same texel bits ('.' = all bits 0, '+' = the 26th value or later), so a flat
//                   picture is one letter and a lit scene many; then the number of distinct values and three texels (upper left quarter, centre, lower right)
//   DM_VK_PASS_DUMP_ALL=1 (default 0; for a frame of few draws, a menu or a map: only when the frame before had under 1000): every draw, not the first of each pair of shaders:
//                   its scissor, the samples that passed ("draw N of pass M"; none in the log: its scissor was empty or it was skipped), the first bytes of its uniform buffers;
//                   every texture a pass read sampled, compressed ones too (their blocks' bytes: one letter = one block, repeated), and with each ID the state of its image and
//                   of its storage; draws not made with the source line that left them out, and their shaders if their pipeline was missing
//   DM_VK_PASS_DUMP_CALM=<frames> (default 0: off): frames taken by themselves when a 3D scene ends: after 600 frames of 1000 draws or more, once so many frames
//                   had fewer, and once more after as many again (a race's end and the screen after it, whenever that is); at most 6 times
//   DM_VK_PASS_DUMP_RT=<width>x<height>[/<format>[@<seconds>]] (default: unset, off; of that format only; textures drawn into from then on, counted from the process's start; DM_VK_PASS_DUMP_RT_CALM=<draws>: only while the frame before had at most so many, a menu or a map between two races): a dump that begins inside the frame, just before the first clear, copy or pass into a colour texture of that size not
//                   seen before (a picture the game draws once and shows for long), and ends with the next frame; every draw of it, 400 at most; at most 8 times. A line names the
//                   texture and whose image it was given
//   DM_VK_PASS_DUMP_RT_BACK=1 (default 0; with ..._RT_CALM): each such calm frame is recorded from its beginning and forgotten at its end, unless a texture as asked for is met in it:
//                   then what came before it in the frame is in the log too
//   a time written @<seconds> counts from the start of the process, as the log's times do
//   DM_VK_PASS_DUMP_PI=<frames> (default 0: off): so many frames in a row, every draw of them, from the moment the game asks for a longer present interval (60 to 30 a second:
//                   an older sports game while it draws a player's portrait); DM_VK_PASS_DUMP_PI_AT=<n> (default 1): the n-th time it does
// How to use it: go down the samples to the first one whose map is flat where the ones it is made from (the pass's draws' T ids) are not: that pass's shader is the one
// to give to DM_VK_DRAW_TRACE with DM_VK_DRAW_TRACE_FULL. Costs one long frame at each time and nothing between; DM_VK_PAR is off while it is set (one recorder, in order)
//   DM_VK_PASS_DUMP_BYTES=<KiB> (default 0: off; with DM_VK_PASS_DUMP_ALL): the bytes of each block-compressed texture of at most that size, and its bad blocks (vka_tex.c)
//   DM_VK_PASS_DUMP_PIC=<width>x<height> (default: unset, off; at most 512x512): the first 12 samples of colour images of that size are written out whole, levels 0 and 1, a line of hex (8 bits a channel) for each row
//   DM_VK_PASS_DUMP_GEO=<indices> (default 0: off; with DM_VK_PASS_DUMP_ALL): the geometry of every indexed draw of at least so many indices, each index buffer once a dump:
//                   its index buffer, vertex streams and the vertex stage's buffers copied by the GPU after the pass and laid beside the CPU's bytes (at the draw, and once
//                   the GPU was done). Lines "pass dump: geometry": where the two differ, by 16 KiB pages (the GPU sees other memory than the CPU, or it was written
//                   late); the largest index beside the streams' ends; each attribute's least and most, with the vertices that have them; the longest triangle edges;
//                   the matrix rows that are not finite or past 1e5. For a model drawn as huge triangles: which of index, vertex or bone is wrong, and for whom
#if defined(__ANDROID__)
#include "vka.h"
uint64_t nvn_direct_host_of(uint64_t guest);   // (nvn_direct_front.h)
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>

enum { GW = 16, GH = 9, NTEX = GW * GH, TB = 16, MAXS = 1200, NT = 8, MAXTID = 1 << 20 };
typedef struct { char role[40]; uint64_t serial; uint32_t fmt, w, h, lv, layer, tb, step; } pds_t;
static pds_t g_s[MAXS]; static int g_ns, g_from;
static vka_span g_mem; static _Atomic int g_wait;   // samples not reported yet: the buffer is in use
static int g_n, g_i, g_no; static double g_at[NT]; static uint8_t g_abs[NT];
static uint64_t g_fr = ~0ull; static uint32_t g_draws, g_step; static uint8_t g_said[MAXTID];
static int g_light; static char *g_lb; static size_t g_lo; enum { LB = 16 << 20 };   // DM_VK_PASS_DUMP_RT_BACK: this frame's lines are kept back in g_lb
void vka_pd_log(const char *f, ...) {
    char s[2400]; va_list a; va_start(a, f); int n = vsnprintf(s, sizeof s, f, a); va_end(a);
    if (n < 0) return;
    if (n >= (int)sizeof s) n = sizeof s - 1;
    if (!g_light) { VLOG("%s", s); return; }
    if (g_lo + (size_t)n + 1 <= LB) { memcpy(g_lb + g_lo, s, (size_t)n + 1); g_lo += (size_t)n + 1; }
}
int vka_pd_all;    // DM_VK_PASS_DUMP_ALL, for the frame being dumped
static double mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
static double g_start;
__attribute__((constructor)) static void pd_start(void) { g_start = mono(); }
int vka_pd_live;   // this frame is being dumped: the number of the dump, 0 = none
uint64_t vka_job_frame(void);   // (the frame of the submission being replayed)

static unsigned g_rtw, g_rth, g_rtf; static double g_rtat; static uint32_t g_before; static int g_rton, g_rtn, g_more, g_left;   // DM_VK_PASS_DUMP_RT: the size, dumps made, frames to go on for, draws left to log in full
_Atomic int vka_pd_pi;   // times the game asked for a longer present interval (nvn_window.c)
int vka_pd_on(void) {
    static int v = -1; if (v >= 0) return v;
    const char *e = getenv("DM_VK_PASS_DUMP"); int n = 0;
    for (const char *p = e; p && *p && n < NT;) { char *x; const int ab = *p == '@'; if (ab) p++; double t = strtod(p, &x); if (x == p) break; g_abs[n] = (uint8_t)ab; g_at[n++] = t; p = *x ? x + 1 : x; }
    const int calm = VKA_ENV("DM_VK_PASS_DUMP_CALM", 0);
    if (g_start == 0) g_start = mono();   // (no constructor run: from here)
    g_n = n; const char *rs = getenv("DM_VK_PASS_DUMP_RT"); g_rton = rs && sscanf(rs, "%ux%u/%i@%lf", &g_rtw, &g_rth, (int *)&g_rtf, &g_rtat) >= 2 && g_rtw && g_rth;
    v = n > 0 || calm > 0 || g_rton || VKA_ENV("DM_VK_PASS_DUMP_PI", 0) > 0;
    if (g_rton) vka_pd_log("pass dump: on for each new colour texture of %ux%u the game draws into", g_rtw, g_rth);
    if (v) vka_pd_log("pass dump: on, %d frames by time, the first at %.0f s after the %s; %d frames after a 3D scene's end (0: off)", n, n ? g_at[0] : 0.0, n && g_abs[0] ? "process's start" : "first draw", calm);
    return v;
}
static double now(void) {
    static double t0; const double s = mono(); if (t0 == 0) t0 = s; return s - t0;
}
static void pd_begin(void) {
    static int st;
    if (!st) { st = vka_static((VkDeviceSize)MAXS * NTEX * TB, 256, &g_mem) ? 1 : -1; if (st < 0) VRED("pass dump: no memory for the samples: the passes alone"); }
    g_no++; g_ns = g_from = 0; g_step = 0; memset(g_said, 0, sizeof g_said);
}
// The game is about to clear, copy or draw into t (DM_VK_PASS_DUMP_RT)
void vka_pd_target(const tex_t *t, const vka_img *im) {
    static uint64_t seen[64]; static unsigned ns;
    if (!g_rton || !t || t->d.width != g_rtw || t->d.height != g_rth || g_rtn == 8 || (g_rtf && t->d.format != g_rtf) || mono() - g_start < g_rtat) return;
    static int most = -1; if (most < 0) most = VKA_ENV("DM_VK_PASS_DUMP_RT_CALM", 1 << 30);
    if (!vka_pd_live && g_before > (uint32_t)most) return;
    for (unsigned i = 0; i < 64; i++) if (seen[i] == t->serial) return;
    seen[ns++ & 63] = t->serial;
    if (vka_pd_live && g_light) {
        g_light = 0; g_rtn++; g_more = 1;
        vka_pd_log("pass dump: kept: frame %llu from its beginning, %u draws so far, %.1f s after the process's start", (unsigned long long)vka_job_frame(), g_draws, mono() - g_start);
        for (size_t o = 0; o < g_lo; o += strlen(g_lb + o) + 1) VLOG("%s", g_lb + o);
        g_lo = 0;
    } else if (!vka_pd_live && !atomic_load(&g_wait)) {
        pd_begin(); g_rtn++; g_more = 1; g_left = 400; vka_pd_all = 1; vka_pd_live = g_no;
        vka_pd_log("pass dump: begins inside frame %llu, after %u of its draws, %.1f s after the process's start (a new target)", (unsigned long long)vka_job_frame(), g_draws, mono() - g_start);
    }
    vka_pd_log("pass dump: new target: serial %llu format %#x %ux%u flags %#x storage %p, %s serial %llu format %#x%s", (unsigned long long)t->serial, t->d.format, t->d.width, t->d.height, t->d.flags, (const void *)t->mem,
         im ? "image of" : "no image looked up yet", (unsigned long long)(im ? im->serial : 0), im ? im->d.format : 0, im && im->serial != t->serial ? " (ANOTHER TEXTURE'S)" : "");
}
// Before each draw, dispatch, clear or copy of the replay while the switch is set: starts and ends the dumped frame
void vka_pd_step(int draw) {
    const uint64_t f = vka_job_frame();
    if (f != g_fr) {
        const uint32_t last = g_draws; g_before = last;
        if (g_light) { vka_pd_live = 0; g_light = 0; g_lo = 0; g_ns = g_from = 0; }   // (nothing asked for was met in it)
        if (vka_pd_live && g_more > 0) { g_more--; g_fr = f; g_draws = 0; vka_pd_log("pass dump: goes on into frame %llu", (unsigned long long)f); return; }
        if (vka_pd_live) { vka_pd_live = 0; vka_pd_log("pass dump: frame %llu ends: %u draws, %u steps, %d samples%s", (unsigned long long)g_fr, last, g_step, g_ns, g_ns == MAXS ? " (no room for more)" : ""); }
        g_fr = f; g_draws = 0;
        const double t = now();
        static uint32_t busy, calm; static int ncalm; int fell = 0;   // DM_VK_PASS_DUMP_CALM
        const uint32_t cn = (uint32_t)VKA_ENV("DM_VK_PASS_DUMP_CALM", 0);
        if (cn && last >= 1000) { if (calm) busy = 0; busy++; calm = 0; }
        else if (cn && busy >= 600) { calm++; if ((calm == cn || calm == 2 * cn) && ncalm < 6 && !atomic_load(&g_wait)) { fell = 1; ncalm++; } }
        static int pi_done; const int pin = pi_done ? 0 : VKA_ENV("DM_VK_PASS_DUMP_PI", 0);
        if (pin > 0 && atomic_load(&vka_pd_pi) >= VKA_ENV("DM_VK_PASS_DUMP_PI_AT", 1) && !atomic_load(&g_wait)) {
            pi_done = 1; pd_begin(); g_left = 1 << 30; vka_pd_all = 1; g_more = pin - 1; vka_pd_live = g_no;
            vka_pd_log("pass dump: frame %llu begins, %.1f s after the process's start (a longer present interval); %d frames, every draw", (unsigned long long)f, mono() - g_start, pin);
            g_draws += draw != 0; return;
        }
        const int due = !fell && g_i < g_n && (g_abs[g_i] ? mono() - g_start : t) >= g_at[g_i];
        if (fell || (due && last >= (uint32_t)VKA_ENV("DM_VK_PASS_DUMP_DRAWS", 300) && !atomic_load(&g_wait))) {
            pd_begin(); g_i += due; g_left = 1 << 30; vka_pd_all = last < 1000 && VKA_ENV("DM_VK_PASS_DUMP_ALL", 0) > 0;
            vka_pd_live = g_no; vka_pd_log("pass dump: frame %llu begins, %.1f s after the first draw, %.1f s after the process's start%s; the frame before had %u draws%s", (unsigned long long)f, t, mono() - g_start,
                                    fell ? " (a 3D scene ended)" : "", last, vka_pd_all ? "; every draw" : "");
        }
        static int back = -1; if (back < 0) back = g_rton && VKA_ENV("DM_VK_PASS_DUMP_RT_BACK", 0) > 0 && (g_lb = malloc(LB)) != NULL;
        if (back && !vka_pd_live && g_rtn < 8 && last <= (uint32_t)VKA_ENV("DM_VK_PASS_DUMP_RT_CALM", 1 << 30) && mono() - g_start >= g_rtat && !atomic_load(&g_wait)) {
            pd_begin(); g_left = 400; vka_pd_all = 1; g_lo = 0; g_light = 1; vka_pd_live = g_no;
        }
    }
    if (draw && vka_pd_live && vka_pd_all && --g_left < 0) { vka_pd_all = 0; vka_pd_log("pass dump: 400 draws logged: from here the first of each pair of shaders"); }
    g_draws += draw != 0;
}
uint32_t vka_pd_next(void) { return g_step++; }
// Whole pictures (DM_VK_PASS_DUMP_PIC): never reused, so nothing has to be waited for but the sample's own report
enum { PICN = 12, PICB = 512 * 512 * 8 };
static struct { int sample, dump; uint32_t w, h, tb; } g_pic[PICN]; static int g_npic; static vka_span g_picm;
static void pic_take(VkCommandBuffer cb, vka_img *im, uint32_t lv, uint32_t l0, int k, uint32_t w, uint32_t h, uint32_t tb) {
    static int st; static unsigned pw, ph;
    if (!st) { const char *e = getenv("DM_VK_PASS_DUMP_PIC"); st = e && sscanf(e, "%ux%u", &pw, &ph) == 2 && pw && ph && pw <= 512 && ph <= 512 && vka_static((VkDeviceSize)PICN * PICB, 256, &g_picm) ? 1 : -1; }
    if (st < 0 || g_npic == PICN || lv > 1 || im->w != pw || im->h != ph || (tb != 4 && tb != 8) || im->d.target == NVN_TEXTURE_TARGET_3D) return;
    const int n = g_npic++; g_pic[n].sample = k; g_pic[n].dump = vka_pd_live; g_pic[n].w = w; g_pic[n].h = h; g_pic[n].tb = tb;
    const VkBufferImageCopy c = {.bufferOffset = g_picm.off + (VkDeviceSize)n * PICB, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, l0, 1}, .imageExtent = {w, h, 1}};
    vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, g_picm.buf, 1, &c);
}
// Texels of level lv, layer l0 of im, copied into the buffer now (outside a pass; the writes before are made visible by the caller's barrier). 1 = the caller records a barrier
int vka_pd_sample(VkCommandBuffer cb, vka_img *im, uint32_t lv, uint32_t l0, const char *role) {
    if (!im || !im->img || !g_mem.ptr || lv >= im->levels) return 0;
    for (int i = g_ns - 1; i >= 0 && role[0] == 'r'; i--)   // (read: sampled before this frame, and any pass that drew into it since was sampled after)
        if (g_s[i].serial == im->serial && g_s[i].lv == lv && g_s[i].layer == l0) { vka_pd_log("pass dump:   sample: %s serial %llu level %u layer %u: as sample %d", role, (unsigned long long)im->serial, lv, l0, i); return 0; }
    const int z = im->f.kind >= 3; const uint32_t tb = z ? 4 : im->f.bpb;
    if (g_ns == MAXS || im->samples > 1 || im->rs || (z && !(im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) || (!z && ((!vka_pd_all && (im->f.bw > 1 || im->f.bh > 1 || im->f.astc_bw)) || !(im->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || im->f.fx || !tb || tb > TB || tb == 12))) {
        vka_pd_log("pass dump:   sample: %s serial %llu format %#x: not taken (%s)", role, (unsigned long long)im->serial, im->d.format, g_ns == MAXS ? "no room" : im->samples > 1 ? "multisampled" : im->rs ? "sparse" : "compressed or converted");
        return 0;
    }
    const uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, dz = im->depth >> lv ? im->depth >> lv : 1;
    const int v3 = im->d.target == NVN_TEXTURE_TARGET_3D;
    if (!v3 && l0 >= im->layers) return 0;
    const int k = g_ns++; const VkDeviceSize off = g_mem.off + (VkDeviceSize)k * NTEX * TB;
    memset((uint8_t *)g_mem.ptr + (size_t)k * NTEX * TB, 0, NTEX * TB);
    g_s[k] = (pds_t){"", im->serial, (uint32_t)im->d.format, w, h, lv, l0, tb, g_step};
    snprintf(g_s[k].role, sizeof g_s[k].role, "%s", role);
    static VkBufferImageCopy c[NTEX];
    const uint32_t bw = !z && im->f.bw > 1 ? im->f.bw : 1, bh = !z && im->f.bh > 1 ? im->f.bh : 1;   // (a compressed image: the whole block the place is in)
    for (uint32_t i = 0; i < NTEX; i++)
        c[i] = (VkBufferImageCopy){.bufferOffset = off + i * TB, .imageSubresource = {z ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, lv, v3 ? 0 : l0, 1},
                                   .imageOffset = {(int32_t)((2 * (i % GW) + 1) * w / (2 * GW)), (int32_t)((2 * (i / GW) + 1) * h / (2 * GH)), v3 ? (int32_t)(dz / 2) : 0}, .imageExtent = {1, 1, 1}};
    if (bw > 1 || bh > 1) for (uint32_t i = 0; i < NTEX; i++) {
        c[i].imageOffset.x -= (int32_t)((uint32_t)c[i].imageOffset.x % bw); c[i].imageOffset.y -= (int32_t)((uint32_t)c[i].imageOffset.y % bh);
        const uint32_t lx = w - (uint32_t)c[i].imageOffset.x, ly = h - (uint32_t)c[i].imageOffset.y; c[i].imageExtent = (VkExtent3D){lx < bw ? lx : bw, ly < bh ? ly : bh, 1};
    }
    vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, g_mem.buf, NTEX, c);
    if (!z && bw == 1 && bh == 1) pic_take(cb, im, lv, v3 ? 0 : l0, k, w, h, tb);
    vka_pd_log("pass dump:   sample %d: %s serial %llu", k, role, (unsigned long long)im->serial);
    return 1;
}
static float f11(uint32_t v, int m) { const uint32_t e = v >> m, f = v & ((1u << m) - 1); return e ? ldexpf(1.f + (float)f / (float)(1u << m), (int)e - 15) : ldexpf((float)f / (float)(1u << m), -14); }
static float f16(uint32_t v) { const float a = f11(v & 0x7fff, 10); return v & 0x8000 ? -a : a; }
static void texel(const pds_t *s, const uint8_t *p, char *b, size_t n) {
    uint32_t u[4]; memcpy(u, p, 16); float f[4]; memcpy(f, p, 16);
    vka_fmt fm = {0}; const VkFormat v = vka_fmt_of((int)s->fmt, &fm) ? fm.vk : VK_FORMAT_UNDEFINED;
    if (fm.kind == 3 && s->tb == 4) { if (v == VK_FORMAT_D32_SFLOAT) snprintf(b, n, "(%g)", f[0]); else snprintf(b, n, "(%#x)", u[0]); return; }
    switch (v) {
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: snprintf(b, n, "(%.4g %.4g %.4g)", f11(u[0] & 0x7ff, 6), f11(u[0] >> 11 & 0x7ff, 6), f11(u[0] >> 22, 5)); break;
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: { const int e = (int)(u[0] >> 27) - 24; snprintf(b, n, "(%.4g %.4g %.4g)", ldexpf((float)(u[0] & 511), e), ldexpf((float)(u[0] >> 9 & 511), e), ldexpf((float)(u[0] >> 18 & 511), e)); break; }
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: snprintf(b, n, "(%.3f %.3f %.3f %u/3)", (u[0] & 1023) / 1023.f, (u[0] >> 10 & 1023) / 1023.f, (u[0] >> 20 & 1023) / 1023.f, u[0] >> 30); break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: snprintf(b, n, "(%.4g %.4g %.4g %.4g)", f16(u[0] & 0xffff), f16(u[0] >> 16), f16(u[1] & 0xffff), f16(u[1] >> 16)); break;
    case VK_FORMAT_R16G16_SFLOAT: snprintf(b, n, "(%.4g %.4g)", f16(u[0] & 0xffff), f16(u[0] >> 16)); break;
    case VK_FORMAT_R16_SFLOAT: snprintf(b, n, "(%.4g)", f16(u[0] & 0xffff)); break;
    case VK_FORMAT_R32_SFLOAT: snprintf(b, n, "(%g)", f[0]); break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: snprintf(b, n, "(%g %g %g %g)", f[0], f[1], f[2], f[3]); break;
    default: if (s->tb == 4) snprintf(b, n, "(%u %u %u %u)", p[0], p[1], p[2], p[3]); else snprintf(b, n, "(%08x %08x %08x %08x)", u[0], u[1], u[2], u[3]); break;
    }
}
static void pic_report(int k) {
    for (int n = 0; n < g_npic; n++) {
        if (g_pic[n].sample != k || !g_pic[n].tb) continue;
        const uint32_t w = g_pic[n].w, tb = g_pic[n].tb; const uint8_t *b = (const uint8_t *)g_picm.ptr + (size_t)n * PICB;
        for (uint32_t y = 0; y < g_pic[n].h; y++) {
            char s[2 * 4 * 256 + 1]; size_t o = 0; uint32_t part = 0;
            for (uint32_t x = 0; x < w; x++) {
                uint8_t c[4]; const uint8_t *p = b + ((size_t)y * w + x) * tb;
                if (tb == 4) memcpy(c, p, 4);
                else { uint16_t u[4]; memcpy(u, p, 8); for (int i = 0; i < 4; i++) { const float f = f16(u[i]); c[i] = f > 0.f ? f < 1.f ? (uint8_t)(f * 255.f + .5f) : 255 : 0; } }
                for (int i = 0; i < 4; i++) { s[o++] = "0123456789abcdef"[c[i] >> 4]; s[o++] = "0123456789abcdef"[c[i] & 15]; }
                if (o + 8 >= sizeof s || x + 1 == w) { s[o] = 0; vka_pd_log("pass dump: pic %d (dump %d sample %d) %ux%u row %u part %u: %s", n, g_pic[n].dump, k, w, g_pic[n].h, y, part++, s); o = 0; }
            }
        }
        g_pic[n].tb = 0;
    }
}
static void report(void *arg) {
    const uintptr_t a = (uintptr_t)arg; const int from = (int)(a & 0xffff), to = (int)(a >> 16);
    for (int k = from; k < to; k++) {
        const pds_t *s = &g_s[k]; static uint8_t t[NTEX][TB]; memcpy(t, (const uint8_t *)g_mem.ptr + (size_t)k * NTEX * TB, sizeof t);
        static const uint8_t zero[TB]; char map[NTEX + GH + 1]; int o = 0, first[NTEX], nd = 0;
        for (int i = 0; i < NTEX; i++) {
            int j = 0; while (j < nd && memcmp(t[first[j]], t[i], TB)) j++;
            if (j == nd) first[nd++] = i;
            if (i && i % GW == 0) map[o++] = '|';
            map[o++] = !memcmp(t[i], zero, TB) ? '.' : j < 25 ? (char)('a' + j) : '+';
        }
        map[o] = 0;
        char x[3][64]; texel(s, t[2 * GW + 4], x[0], 64); texel(s, t[4 * GW + 8], x[1], 64); texel(s, t[7 * GW + 12], x[2], 64);
        vka_pd_log("pass dump: sample %d (step %u, %s): serial %llu format %#x %ux%u level %u layer %u: %d distinct%s; %s %s %s; map %s", k, s->step ? s->step - 1 : 0, s->role, (unsigned long long)s->serial, s->fmt, s->w, s->h,
             s->lv, s->layer, nd, nd == 1 ? " (FLAT)" : "", x[0], x[1], x[2], map);
        pic_report(k);
    }
    atomic_fetch_sub(&g_wait, to - from);
}
// ---------- Indirect draws ----------
enum { MAXI = 1024, IB = 64 };
typedef struct { uint64_t vs, fs, ind, ibuf, va, vsz, ub[4], ubn[4]; uint32_t pass, draw, stride, off, fmt, stream, cull, front, dt, df; int itype, q; } pdi_t;
static pdi_t g_in[MAXI]; static int g_ni, g_ifrom, g_icp, g_ilive; static vka_span g_im; static _Atomic int g_iwait;
static VkQueryPool g_iq; static PFN_vkCmdBeginQuery q_begin; static PFN_vkCmdEndQuery q_end; static PFN_vkCmdResetQueryPool q_reset; static PFN_vkGetQueryPoolResults q_get;
void vka_pd_ind_reset(VkCommandBuffer cb) {   // no pass is open
    if (g_light || g_ilive == vka_pd_live || atomic_load(&g_iwait)) return;
    g_ni = g_ifrom = g_icp = 0;
    if (!VKA_ENV("DM_VK_PASS_DUMP_IND", 1)) return;
    static int st;
    if (!st) {
        st = vka_static((VkDeviceSize)MAXI * IB, 256, &g_im) ? 1 : -1;
        PFN_vkCreateQueryPool mk = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
        q_begin = (PFN_vkCmdBeginQuery)vk.vkGetDeviceProcAddr(V.dev, "vkCmdBeginQuery"); q_end = (PFN_vkCmdEndQuery)vk.vkGetDeviceProcAddr(V.dev, "vkCmdEndQuery");
        q_reset = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool"); q_get = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
        const VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = MAXI};
        if (!mk || !q_begin || !q_end || !q_reset || !q_get || mk(V.dev, &ci, NULL, &g_iq)) g_iq = VK_NULL_HANDLE;
        if (st < 0) VRED("pass dump: no memory for the indirect draws' records");
    }
    if (st < 0) return;
    if (g_iq) { vka_enc_sync(); q_reset(cb, g_iq, 0, MAXI); }
    g_ilive = vka_pd_live;
}
int vka_pd_ind(VkCommandBuffer cb, const vka_dstate *d, uint32_t pass, uint32_t draw, uint64_t vs, uint64_t fs, uint64_t ind, uint64_t ibuf, int itype) {
    if (g_ilive != vka_pd_live || g_ni == MAXI) return -1;
    if ((ind & 3) || !vka_addr(ind, 20, NULL, NULL, NULL) || (ibuf && (itype == 0 || (ibuf & (itype == 1 ? 1 : 3)) || !vka_addr(ibuf, 4, NULL, NULL, NULL)))) return -1;   // (the draw may be skipped after this: no query is left open)
    const int k = g_ni++; pdi_t *p = &g_in[k]; const va_st *a = &d->attr[0]; const uint32_t s = a->stream & 15;
    *p = (pdi_t){.vs = vs, .fs = fs, .ind = ind, .ibuf = ibuf, .va = d->vbuf[s].address, .vsz = d->vbuf[s].size, .pass = pass, .draw = draw, .stride = d->stream[s].stride, .off = a->offset, .fmt = a->fmt, .stream = s,
                 .cull = d->poly.cull, .front = d->poly.front, .dt = d->ds.dt, .df = d->ds.df, .itype = itype};
    for (int i = 0, n = 0; i < 16 && n < 4; i++) if (d->b.ubo[0][i].addr) { p->ub[n] = d->b.ubo[0][i].addr; p->ubn[n++] = (uint64_t)i << 32 | (uint32_t)d->b.ubo[0][i].size; }
    memset((uint8_t *)g_im.ptr + (size_t)k * IB, 0xEE, IB);
    if (g_iq) { p->q = 1; vka_enc_sync(); q_begin(cb, g_iq, (uint32_t)k, VK_QUERY_CONTROL_PRECISE_BIT); }
    return k;
}
int vka_pd_q(VkCommandBuffer cb, uint32_t pass, uint32_t draw, uint64_t vs, uint64_t fs) {   // (DM_VK_PASS_DUMP_ALL) a draw that is not indirect: its samples alone
    if (g_ilive != vka_pd_live || g_ni == MAXI || !g_iq) return -1;
    const int k = g_ni++; g_in[k] = (pdi_t){.vs = vs, .fs = fs, .pass = pass, .draw = draw, .q = 1};
    vka_enc_sync(); q_begin(cb, g_iq, (uint32_t)k, VK_QUERY_CONTROL_PRECISE_BIT);
    return k;
}
void vka_pd_ind_end(VkCommandBuffer cb, int k) { if (k >= 0 && g_in[k].q) { vka_enc_sync(); q_end(cb, g_iq, (uint32_t)k); } }
int vka_pd_ind_copy(VkCommandBuffer cb) {   // after the pass and its barrier: the records it was drawn with
    const int any = g_icp < g_ni;
    for (; g_icp < g_ni; g_icp++) {
        const pdi_t *p = &g_in[g_icp]; const uint32_t n = p->ibuf ? 20 : 16; VkBuffer b; VkDeviceSize o;
        if (!p->ind || !vka_addr(p->ind, n, &b, &o, NULL)) continue;
        const VkBufferCopy c = {o, g_im.off + (VkDeviceSize)g_icp * IB, n}; vk.vkCmdCopyBuffer(cb, b, g_im.buf, 1, &c);
    }
    return any;
}
static int peek(uint64_t a, void *o, size_t n) { if (!a || !vka_addr(a, n, NULL, NULL, NULL)) return 0; memcpy(o, (const void *)(uintptr_t)nvn_direct_host_of(a), n); return 1; }
static void ind_report(void *arg) {
    const uintptr_t v = (uintptr_t)arg; const int from = (int)(v & 0xffff), to = (int)(v >> 16);
    for (int k = from; k < to; k++) {
        const pdi_t *p = &g_in[k]; uint32_t r[5]; memcpy(r, (const uint8_t *)g_im.ptr + (size_t)k * IB, sizeof r); if (!p->ibuf) { r[4] = r[3]; r[3] = r[2]; r[2] = 0; }
        uint64_t s = 0; char sm[32] = "not known"; if (p->q && q_get(V.dev, g_iq, (uint32_t)k, 1, sizeof s, &s, sizeof s, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) snprintf(sm, sizeof sm, "%llu", (unsigned long long)s);
        if (!p->ind) { vka_pd_log("pass dump: draw %u of pass %u: vs %016llx fs %016llx, samples passed %s", p->draw, p->pass, (unsigned long long)p->vs, (unsigned long long)p->fs, sm); continue; }
        vka_pd_log("pass dump: indirect draw %u of pass %u: vs %016llx fs %016llx, record %#llx as the GPU had it: count %u instances %u first %u base vertex %d base instance %u; samples passed %s; cull %u front %u depth test %u func %u",
             p->draw, p->pass, (unsigned long long)p->vs, (unsigned long long)p->fs, (unsigned long long)p->ind, r[0], r[1], r[2], (int32_t)r[3], r[4], sm, p->cull, p->front, p->dt, p->df);
        char b[700]; size_t o = 0; uint32_t ix[6] = {0, 1, 2, 3, 4, 5}; const uint32_t isz = p->itype == 0 ? 1 : p->itype == 1 ? 2 : 4; b[0] = 0;
        if (p->ibuf) { uint8_t t[24] = {0}; const int ok = peek(p->ibuf + (uint64_t)r[2] * isz, t, 6 * isz); for (int i = 0; i < 6; i++) { ix[i] = 0; memcpy(&ix[i], t + (size_t)i * isz, isz); }
                       o += (size_t)snprintf(b + o, sizeof b - o, "indices at %#llx%s %u %u %u %u %u %u;", (unsigned long long)p->ibuf, ok ? "" : " (NOT READABLE)", ix[0], ix[1], ix[2], ix[3], ix[4], ix[5]); }
        o += (size_t)snprintf(b + o, sizeof b - o, " attribute 0 format %#x offset %u stream %u at %#llx (%llu bytes) stride %u:", p->fmt, p->off, p->stream, (unsigned long long)p->va, (unsigned long long)p->vsz, p->stride);
        for (int i = 0; i < 3 && o < sizeof b; i++) { float f[4] = {0}; uint32_t u[4] = {0}; const uint64_t at = (uint64_t)((int64_t)ix[i] + (int32_t)r[3]) * p->stride + p->off;
            const int ok = p->va && at + 16 <= p->vsz && peek(p->va + at, f, sizeof f); memcpy(u, f, sizeof u);
            o += (size_t)snprintf(b + o, sizeof b - o, ok ? " (%g %g %g %g / %08x %08x)" : " (outside)", f[0], f[1], f[2], f[3], u[0], u[1]); }
        vka_pd_log("pass dump:   %s", b);
        for (int i = 0; i < 4 && p->ub[i]; i++) { float f[16] = {0}; const uint32_t n = (uint32_t)p->ubn[i], m = n < sizeof f ? n & ~3u : (uint32_t)sizeof f; const int ok = peek(p->ub[i], f, m);
            vka_pd_log("pass dump:   vertex uniform buffer %u at %#llx, %u bytes%s: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", (uint32_t)(p->ubn[i] >> 32), (unsigned long long)p->ub[i], n, ok ? "" : " (NOT READABLE)",
                 f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15]); }
    }
    atomic_fetch_sub(&g_iwait, to - from);
}
// ---------- Geometry (DM_VK_PASS_DUMP_GEO) ----------
enum { MAXG = 48, GBUF = 24, GMEM = 48 << 20 };
typedef struct { char what[28]; uint64_t addr, at; uint32_t n, stride; uint8_t *cpu; int copied; } geo_buf;
typedef struct { uint64_t vs, ibuf; uint32_t pass, draw, count, isz, mx, na; int32_t base; int nb; geo_buf b[GBUF]; VkVertexInputAttributeDescription2EXT a[32]; int8_t sb[32]; } geo_t;   // b[0]: the indices; sb: a stream's place in b
static geo_t g_geo[MAXG]; static int g_ng, g_gfrom, g_gcp, g_glive; static uint64_t g_gat; static vka_span g_gmem; static _Atomic int g_gwait;
static void geo_add(geo_t *g, const char *what, uint64_t addr, uint64_t n, uint32_t stride) {
    if (g->nb == GBUF || !addr || !n || n > 8u << 20 || g_gat + n > GMEM) return;
    uint8_t *c = malloc(n); if (!c || !peek(addr, c, n)) { vka_pd_log("pass dump: geometry of draw %u, pass %u: %s at %#llx, %llu bytes: NOT READABLE in one placed segment", g->draw, g->pass, what, (unsigned long long)addr, (unsigned long long)n); free(c); return; }
    geo_buf *b = &g->b[g->nb++]; *b = (geo_buf){.addr = addr, .at = g_gat, .n = (uint32_t)n, .stride = stride, .cpu = c}; snprintf(b->what, sizeof b->what, "%s", what);
    g_gat = (g_gat + n + 255) & ~255ull;
}
void vka_pd_geo(const vka_dstate *d, const VkVertexInputAttributeDescription2EXT *a, uint32_t na, const vka_res *r, int nr, uint32_t pass, uint32_t draw, uint64_t vs, uint64_t ibuf, int itype, int64_t count, int32_t base) {
    const int least = VKA_ENV("DM_VK_PASS_DUMP_GEO", 0);
    if (least <= 0 || count < least || count > 2000000 || !ibuf || g_light) return;
    if (g_glive != vka_pd_live) {
        if (atomic_load(&g_gwait)) return;
        static int st; if (!st) st = vka_static(GMEM, 256, &g_gmem) ? 1 : -1;
        if (st < 0) { VRED_ONCE("pass dump: no memory for the draws' geometry"); return; }
        for (int i = 0; i < g_ng; i++) for (int k = 0; k < g_geo[i].nb; k++) free(g_geo[i].b[k].cpu);
        g_ng = g_gfrom = g_gcp = 0; g_gat = 0; g_glive = vka_pd_live;
    }
    for (int i = 0; i < g_ng; i++) if (g_geo[i].ibuf == ibuf && g_geo[i].count == (uint32_t)count) return;
    if (g_ng == MAXG) return;
    geo_t *g = &g_geo[g_ng]; memset(g, 0, sizeof *g);
    g->vs = vs; g->ibuf = ibuf; g->pass = pass; g->draw = draw; g->count = (uint32_t)count; g->base = base; g->isz = itype == 0 ? 1 : itype == 1 ? 2 : 4;
    geo_add(g, "index buffer", ibuf, (uint64_t)count * g->isz, g->isz); if (!g->nb) return;
    for (uint32_t i = 0; i < g->count; i++) { uint32_t v = 0; memcpy(&v, g->b[0].cpu + (size_t)i * g->isz, g->isz); if (v > g->mx && v != (g->isz == 1 ? 0xffu : g->isz == 2 ? 0xffffu : ~0u)) g->mx = v; }
    memset(g->sb, -1, sizeof g->sb);
    for (uint32_t i = 0; i < na && i < 32; i++) {
        g->a[g->na++] = a[i]; const uint32_t st = a[i].binding; if (st >= 16 || g->sb[st] >= 0) continue;
        const uint32_t stride = d->stream[st].stride; const uint64_t have = d->vbuf[st].size, need = ((uint64_t)((int64_t)g->mx + base) + 1) * (stride ? stride : 16); char w[28]; snprintf(w, sizeof w, "vertex stream %u", st);
        vka_pd_log("pass dump: geometry of draw %u, pass %u: vertex stream %u at %#llx, %llu bytes, stride %u, divisor %u; the largest index %u (base %d) needs %llu%s", draw, pass, st, (unsigned long long)d->vbuf[st].address, (unsigned long long)have,
             stride, d->stream[st].divisor, g->mx, base, (unsigned long long)need, have && need > have ? ": PAST ITS END" : "");
        const int at = g->nb; geo_add(g, w, d->vbuf[st].address, have && have < need ? have : need, stride); if (g->nb > at) g->sb[st] = (int8_t)at;
    }
    for (int i = 0; i < nr; i++) if (r[i].what == VKA_R_BUF && r[i].addr) {
        char w[28]; snprintf(w, sizeof w, "%s buffer %u", r[i].desc == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ? "uniform" : "storage", r[i].binding);
        geo_add(g, w, r[i].addr, !r[i].size || r[i].size > 65536 ? 65536 : r[i].size, 0);
    }
    g_ng++;
}
int vka_pd_geo_copy(VkCommandBuffer cb) {   // after the pass and its barrier: what the GPU has there
    int any = 0;
    for (; g_gcp < g_ng; g_gcp++) for (int k = 0; k < g_geo[g_gcp].nb; k++) {
        geo_buf *b = &g_geo[g_gcp].b[k]; VkBuffer bf; VkDeviceSize o;
        if (!vka_addr(b->addr, b->n, &bf, &o, NULL)) continue;
        const VkBufferCopy c = {o, g_gmem.off + b->at, b->n}; vk.vkCmdCopyBuffer(cb, bf, g_gmem.buf, 1, &c); b->copied = 1; any = 1;
    }
    return any;
}
static int geo_comp(VkFormat f, const uint8_t *p, size_t left, float o[4]) {   // the components of an attribute, 0 = a format not read here
    static const struct { VkFormat f; uint8_t n, b, k; } t[] = {   // k: 0 float, 1 unorm, 2 snorm, 3 uint, 4 sint
        {VK_FORMAT_R32_SFLOAT, 1, 4, 0}, {VK_FORMAT_R32G32_SFLOAT, 2, 4, 0}, {VK_FORMAT_R32G32B32_SFLOAT, 3, 4, 0}, {VK_FORMAT_R32G32B32A32_SFLOAT, 4, 4, 0}, {VK_FORMAT_R16_SFLOAT, 1, 2, 0}, {VK_FORMAT_R16G16_SFLOAT, 2, 2, 0},
        {VK_FORMAT_R16G16B16_SFLOAT, 3, 2, 0}, {VK_FORMAT_R16G16B16A16_SFLOAT, 4, 2, 0}, {VK_FORMAT_R16G16_UNORM, 2, 2, 1}, {VK_FORMAT_R16G16B16A16_UNORM, 4, 2, 1}, {VK_FORMAT_R16G16_SNORM, 2, 2, 2}, {VK_FORMAT_R16G16B16A16_SNORM, 4, 2, 2},
        {VK_FORMAT_R8_UNORM, 1, 1, 1}, {VK_FORMAT_R8G8_UNORM, 2, 1, 1}, {VK_FORMAT_R8G8B8A8_UNORM, 4, 1, 1}, {VK_FORMAT_R8G8_SNORM, 2, 1, 2}, {VK_FORMAT_R8G8B8A8_SNORM, 4, 1, 2}, {VK_FORMAT_R8_UINT, 1, 1, 3}, {VK_FORMAT_R8G8_UINT, 2, 1, 3},
        {VK_FORMAT_R8G8B8A8_UINT, 4, 1, 3}, {VK_FORMAT_R16_UINT, 1, 2, 3}, {VK_FORMAT_R16G16_UINT, 2, 2, 3}, {VK_FORMAT_R16G16B16A16_UINT, 4, 2, 3}, {VK_FORMAT_R32_UINT, 1, 4, 3}, {VK_FORMAT_R32G32B32A32_UINT, 4, 4, 3},
        {VK_FORMAT_R8G8B8A8_SINT, 4, 1, 4}, {VK_FORMAT_R16G16B16A16_SINT, 4, 2, 4}};
    if (f == VK_FORMAT_A2B10G10R10_SNORM_PACK32 && left >= 4) { uint32_t u; memcpy(&u, p, 4); for (int i = 0; i < 3; i++) o[i] = (float)((int32_t)(u << (22 - 10 * i)) >> 22) / 511.f; o[3] = (float)((int32_t)u >> 30); return 4; }
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (t[i].f == f) {
        if ((size_t)t[i].n * t[i].b > left) return 0;
        for (int c = 0; c < t[i].n; c++) { uint32_t u = 0; memcpy(&u, p + c * t[i].b, t[i].b); const int bits = 8 * t[i].b; const int32_t s = (int32_t)(u << (32 - bits)) >> (32 - bits);
            if (t[i].k == 0) { if (bits == 32) memcpy(&o[c], &u, 4); else o[c] = (u & 0x7c00) == 0x7c00 ? INFINITY : f16(u); }
            else o[c] = t[i].k == 1 ? (float)u / (float)((1u << bits) - 1) : t[i].k == 2 ? (float)s / (float)((1u << (bits - 1)) - 1) : t[i].k == 3 ? (float)u : (float)s; }
        return t[i].n;
    }
    return 0;
}
static void geo_cmp(const geo_t *g, const geo_buf *b, const uint8_t *x, const uint8_t *y, const char *what) {
    uint32_t nd = 0, first = 0, last = 0, pages = 0; uint64_t pg = ~0ull; char ln[260] = ""; int o = 0;
    for (uint32_t i = 0; i < b->n; i++) if (x[i] != y[i]) { if (!nd++) first = i; last = i; const uint64_t p = (b->addr + i) >> 14; if (p != pg) { pg = p; if (pages++ < 12) o += snprintf(ln + o, sizeof ln - (size_t)o, " %#llx", (unsigned long long)(p << 14)); } }
    if (nd) vka_pd_log("pass dump: geometry of draw %u, pass %u: %s at %#llx, %u bytes: %s: %u BYTES DIFFER, from %#x to %#x, in %u pages of 16 KiB:%s", g->draw, g->pass, b->what, (unsigned long long)b->addr, b->n, what, nd, first, last, pages, ln);
}
static void geo_one(const geo_t *g) {
    char h[64]; snprintf(h, sizeof h, "geometry of draw %u, pass %u", g->draw, g->pass);
    vka_pd_log("pass dump: %s: vs %016llx, %u indices of %u bytes at %#llx, %d buffers", h, (unsigned long long)g->vs, g->count, g->isz, (unsigned long long)g->ibuf, g->nb);
    int same = 0;
    for (int k = 0; k < g->nb; k++) { const geo_buf *b = &g->b[k]; if (!b->copied) { vka_pd_log("pass dump: %s: %s was not copied", h, b->what); continue; }
        const uint8_t *gp = (const uint8_t *)g_gmem.ptr + b->at; uint8_t *now = malloc(b->n);
        if (!memcmp(gp, b->cpu, b->n)) same++; else geo_cmp(g, b, gp, b->cpu, "the GPU's beside the CPU's at the draw");
        if (now && peek(b->addr, now, b->n) && memcmp(gp, now, b->n)) geo_cmp(g, b, gp, now, "the GPU's beside the CPU's now");
        free(now); }
    vka_pd_log("pass dump: %s: %d of %d buffers the same for the GPU and the CPU", h, same, g->nb);
    if (!g->b[0].copied) return;
    const uint8_t *ip = (const uint8_t *)g_gmem.ptr + g->b[0].at; const uint32_t rs = g->isz == 1 ? 0xffu : g->isz == 2 ? 0xffffu : ~0u;
    int pa = -1;
    for (uint32_t i = 0; i < g->na; i++) {
        const VkVertexInputAttributeDescription2EXT *a = &g->a[i]; const int sb = a->binding < 16 ? g->sb[a->binding] : -1; if (sb < 0 || !g->b[sb].copied) continue;
        const geo_buf *b = &g->b[sb]; const uint8_t *vp = (const uint8_t *)g_gmem.ptr + b->at; float lo[4], hi[4], v[4] = {0}; uint32_t li[4] = {0}, hx[4] = {0}, bad = 0, out = 0, bi = 0; int nc = 0;
        for (uint32_t k = 0; k < g->count; k++) { uint32_t ix = 0; memcpy(&ix, ip + (size_t)k * g->isz, g->isz); if (ix == rs) continue;
            const uint64_t at = (uint64_t)((int64_t)ix + g->base) * b->stride + a->offset; if (at >= b->n) { out++; continue; }
            const int c = geo_comp(a->format, vp + at, b->n - at, v); if (!c) { out++; continue; }
            if (!nc) for (int j = 0; j < 4; j++) { lo[j] = INFINITY; hi[j] = -INFINITY; }
            nc = c; for (int j = 0; j < c; j++) { if (!isfinite(v[j])) { if (!bad++) bi = ix; continue; } if (v[j] < lo[j]) { lo[j] = v[j]; li[j] = ix; } if (v[j] > hi[j]) { hi[j] = v[j]; hx[j] = ix; } } }
        char ln[400] = ""; int o = 0; for (int j = 0; j < nc; j++) o += snprintf(ln + o, sizeof ln - (size_t)o, " [%g (vertex %u) to %g (vertex %u)]", lo[j], li[j], hi[j], hx[j]);
        vka_pd_log("pass dump: %s: attribute %u, stream %u offset %u, VkFormat %d:%s%s; %u not finite (the first at vertex %u), %u outside the stream or of a format not read here", h, a->location, a->binding, a->offset, (int)a->format, nc ? "" : " none read", ln, bad, bi, out);
        if (pa < 0 && nc >= 3 && (a->format == VK_FORMAT_R32G32B32_SFLOAT || a->format == VK_FORMAT_R32G32B32A32_SFLOAT || a->format == VK_FORMAT_R16G16B16A16_SFLOAT || a->format == VK_FORMAT_R16G16B16_SFLOAT)) pa = (int)i;
    }
    if (pa >= 0) {   // the longest edges as the model lies in memory: long ones there are the vertices' or the indices' fault, none are the bones'
        const VkVertexInputAttributeDescription2EXT *a = &g->a[pa]; const geo_buf *b = &g->b[g->sb[a->binding]]; const uint8_t *vp = (const uint8_t *)g_gmem.ptr + b->at; float top[3] = {0}; uint32_t tt[3] = {0}; double sum = 0; uint32_t ne = 0;
        for (uint32_t k = 0; k + 2 < g->count; k += 3) { float q[3][4] = {{0}}; int ok = 1;
            for (int j = 0; j < 3 && ok; j++) { uint32_t ix = 0; memcpy(&ix, ip + (size_t)(k + (uint32_t)j) * g->isz, g->isz); const uint64_t at = (uint64_t)((int64_t)ix + g->base) * b->stride + a->offset; ok = ix != rs && at < b->n && geo_comp(a->format, vp + at, b->n - at, q[j]) >= 3; }
            if (!ok) continue;
            for (int j = 0; j < 3; j++) { const float *x = q[j], *y = q[(j + 1) % 3]; const float e = sqrtf((x[0] - y[0]) * (x[0] - y[0]) + (x[1] - y[1]) * (x[1] - y[1]) + (x[2] - y[2]) * (x[2] - y[2])); sum += e; ne++;
                for (int m = 0; m < 3; m++) if (e > top[m]) { for (int z = 2; z > m; z--) { top[z] = top[z - 1]; tt[z] = tt[z - 1]; } top[m] = e; tt[m] = k; break; } } }
        vka_pd_log("pass dump: %s: triangle edges by attribute %u: mean %g, the longest %g, %g, %g (at indices %u, %u, %u)", h, a->location, ne ? sum / ne : 0, top[0], top[1], top[2], tt[0], tt[1], tt[2]);
    }
    for (int k = 1; k < g->nb; k++) { const geo_buf *b = &g->b[k]; if (b->stride || !b->copied) continue;   // the vertex stage's buffers, as rows of a matrix palette
        const uint8_t *q = (const uint8_t *)g_gmem.ptr + b->at; uint32_t bad = 0, zero = 0; int o = 0; char ln[700] = "";
        for (uint32_t i = 0; i + 16 <= b->n; i += 16) { float f[4]; memcpy(f, q + i, 16); int w = 0; for (int j = 0; j < 4; j++) w |= !isfinite(f[j]) || fabsf(f[j]) > 1e5f; zero += !f[0] && !f[1] && !f[2] && !f[3];
            if (w && bad++ < 6) o += snprintf(ln + o, sizeof ln - (size_t)o, " +%#x (%g %g %g %g)", i, f[0], f[1], f[2], f[3]); }
        vka_pd_log("pass dump: %s: %s at %#llx, %u bytes: %u rows of 4 floats, %u all zero, %u not finite or past 1e5:%s", h, b->what, (unsigned long long)b->addr, b->n, b->n / 16, zero, bad, ln);
        for (uint32_t i = 0; i + 16 <= b->n && i < 48 * 96; i += 96) { char t[330] = ""; int m = 0; for (uint32_t j = i; j < i + 96 && j + 16 <= b->n; j += 16) { float f[4]; memcpy(f, q + j, 16); m += snprintf(t + m, sizeof t - (size_t)m, " | %.4g %.4g %.4g %.4g", f[0], f[1], f[2], f[3]); }
            vka_pd_log("pass dump: %s: %s +%#x%s", h, b->what, i, t); }
    }
}
static void geo_report(void *arg) {
    const uintptr_t v = (uintptr_t)arg; const int from = (int)(v & 0xffff), to = (int)(v >> 16);
    for (int k = from; k < to; k++) geo_one(&g_geo[k]);
    atomic_fetch_sub(&g_gwait, to - from);
}
void vka_pd_commit(uint64_t fence) {   // the submission's samples are read when fence is done
    if (g_light) return;   // (read with the submission after the frame is kept)
    if (g_gcp != g_gfrom) { atomic_fetch_add(&g_gwait, g_gcp - g_gfrom); vka_after(fence, geo_report, (void *)((uintptr_t)g_gcp << 16 | (uintptr_t)g_gfrom)); g_gfrom = g_gcp; }
    if (g_ni != g_ifrom) { atomic_fetch_add(&g_iwait, g_ni - g_ifrom); vka_after(fence, ind_report, (void *)((uintptr_t)g_ni << 16 | (uintptr_t)g_ifrom)); g_ifrom = g_ni; }
    if (g_ns == g_from) return;
    atomic_fetch_add(&g_wait, g_ns - g_from);
    vka_after(fence, report, (void *)((uintptr_t)g_ns << 16 | (uintptr_t)g_from));
    g_from = g_ns;
}
// ---------- The frame recorder (DM_VK_FRAME_REC) ----------
// EglantinePS5 (diagnosis, DM_VK_FRAME_REC, read once, default 0 = off): finds pictures that are wrong for ONE frame, by itself, in every frame of a run, and says what was different.
//   1: the presented picture is copied by rows into host memory at the start of the next submission and averaged to 64 x 36 cells. A frame many of whose cells differ from both
//      neighbours the same way, while the neighbours agree, is odd (DM_VK_FRAME_REC_MIN: the least share of cells in percent, default 3), if the frames beside it are not odd too. What the replay did is kept in a ring
//      (vka_fr: draws by shader pair, dispatches, draws and dispatches left out by line, bindings that read as unbound EACH time, images made / shared / refused / made again /
//      let go of, draws under a render condition), and each count that is steady over nine frames but in one or two at the odd one is listed. Lines start with "frame rec:".
//      "LOST": an image made anew (with zeros, or from the CPU's bytes) although an image the GPU had written, of the same storage and shape, went less than 64 submissions before (on the console the texels are still there).
//      The counts of the lost and the shared ones go into a line every 1800 frames, odd frames or not.
//      The first 496 bytes of the uniform buffers of each dispatch and full-screen step are kept too, as the CPU wrote them: values off in the odd frame alone are listed by step.
//   2: and eight texels of each target at a pass's end and of each image a dispatch wrote, and the first 128 bytes of each storage buffer it wrote: the first steps whose values
//      are off in the odd frame alone name the pass that broke. One recorder in order then (DM_VK_PAR off), and a barrier a step more: another timing than the game's normal run
enum { FR_N = 1 << 18, FW = 64, FH = 36, FRS = 8, FMAXW = 3840, FT = 9, FHASH = 1 << 14, F2S = 16, F2N = 4096, F2B = 128 };
typedef struct { uint64_t key; uint32_t frame, a; uint8_t kind; } fr_ent;
static fr_ent *g_frl; static _Atomic uint32_t g_frn; int vka_fr_live, vka_fr_tr, vka_fr_q; uint64_t vka_fr_fs;   // (vka_fr_fs, 2: the pixel shader of the last draw)
static const char *const fr_what[FR_KINDS] = {"draw vs^fs", "dispatch", "LEFT OUT, vka_draw.c line", "UNBOUND, shader", "image made", "image shared", "image REFUSED", "image LOST (made anew over one the GPU wrote; submissions since, the most 65535)", "image made again",
                                              "image NOT made again", "image let go of by the game", "image let go of by us", "render condition false", "submission of queue"};
void vka_fr(int kind, uint64_t key, uint32_t a) { const uint32_t i = atomic_fetch_add_explicit(&g_frn, 1, memory_order_relaxed) & (FR_N - 1); g_frl[i] = (fr_ent){key, (uint32_t)vka_job_frame(), a, (uint8_t)kind}; }
static _Atomic uint64_t g_fr_sum[FR_KINDS];
void vka_fr_sum(int kind) { atomic_fetch_add_explicit(&g_fr_sum[kind], 1, memory_order_relaxed); }
static tex_t g_frt; static uint64_t g_frt_f; static int g_frt_set;   // (the replay thread's) the texture presented last, its frame
typedef struct { uint64_t frame; uint32_t w, h; int fmt, used; } frs_t;
static frs_t g_frs[FRS]; static vka_span g_frm; static int g_frk = -1; static _Atomic int g_frbusy[FRS];
typedef struct { uint64_t key, frame, src; uint32_t ord; int fmt; uint8_t buf, bytes, tr, q; } f2_t;   // (tr: vka_fr_tr, a traced dispatch's: 1, | 2 a uniform buffer, | 4 after it, part << 4)
static pthread_mutex_t g_f2mu = PTHREAD_MUTEX_INITIALIZER;   // (the replay thread and the DM_VK_PAR workers write the values)
static f2_t (*g_f2)[F2N]; static uint32_t g_f2n[F2S]; static uint64_t g_f2f[F2S]; static vka_span g_f2m;
void vka_fr_init(void) {
    static int on = -1; if (on >= 0) return;
    on = VKA_ENV("DM_VK_FRAME_REC", 0); if (on <= 0) { on = 0; return; }
    g_frl = calloc(FR_N, sizeof *g_frl);
    if (!g_frl || !vka_static((VkDeviceSize)FRS * FH * FMAXW * 4, 256, &g_frm)) { VRED("frame rec: no memory: off"); return; }
    g_f2 = calloc(F2S, sizeof *g_f2); if (!g_f2 || !vka_static((VkDeviceSize)F2S * F2N * F2B, 256, &g_f2m)) { VRED("frame rec: no memory for the steps' values: off"); return; }
    vka_fr_live = on; VLOG("frame rec: on (DM_VK_FRAME_REC=%d): pictures wrong for one frame are looked for in every frame%s", on, on >= 2 ? "; each pass's and dispatch's output sampled (DM_VK_PAR off)" : "");
}
void vka_fr_present(const tex_t *t) { if (!vka_fr_live) return; g_frt = *t; g_frt_f = vka_job_frame(); g_frt_set = 1; }
void vka_fr_sample(VkCommandBuffer cb) {   // (at a submission's start, no pass open) the picture presented last, before the game draws into its image again
    if (!vka_fr_live || !g_frt_set || !cb) return;
    g_frt_set = 0; static uint32_t nk; const int k = (int)(nk % FRS);
    if (atomic_load(&g_frbusy[k])) return;
    vka_img *im = vka_tex_get(&g_frt, cb);
    if (!im || !im->img || im->f.bpb != 4 || im->f.kind || im->samples > 1 || im->w > FMAXW || im->h < FH) { VRED_ONCE("frame rec: the presented picture cannot be read (format %#x %dx%d)", g_frt.d.format, (int)g_frt.d.width, (int)g_frt.d.height); return; }
    nk++; VkBufferImageCopy c[FH];
    for (uint32_t i = 0; i < FH; i++) c[i] = (VkBufferImageCopy){.bufferOffset = g_frm.off + ((VkDeviceSize)k * FH + i) * FMAXW * 4, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                                                 .imageOffset = {0, (int32_t)((2 * i + 1) * im->h / (2 * FH)), 0}, .imageExtent = {im->w, 1, 1}};
    vka_barrier(cb); vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, g_frm.buf, FH, c); vka_barrier(cb);
    g_frs[k] = (frs_t){g_frt_f, im->w, im->h, im->d.format, 1}; atomic_store(&g_frbusy[k], 1); g_frk = k;
}
static uint64_t fr_hash(int kind, uint64_t key, uint32_t a) { uint64_t h = (key ^ (uint64_t)a << 40 ^ (uint64_t)kind << 56) * 0x9E3779B97F4A7C15ull; return h ^ h >> 29; }
static void fr_name(char *b, size_t n, int kind, uint64_t key, uint32_t a) {
    if (kind == FR_SKIP) snprintf(b, n, "%s %llu", fr_what[kind], (unsigned long long)key);
    else if (kind == FR_UNBOUND) snprintf(b, n, "%s %016llx binding %u%s", fr_what[kind], (unsigned long long)key, a & 0xffff, a >> 16 ? " (storage)" : "");
    else if (kind == FR_COND) snprintf(b, n, "%s (%s)", fr_what[kind], key == 0 ? "draws" : key == 1 ? "dispatches" : "copies");
    else if (kind >= FR_NEW && kind <= FR_LETGO) snprintf(b, n, "%s: %ux%u format %#x layers %u (%u)", fr_what[kind], (unsigned)(key >> 32 & 0xffff), (unsigned)(key >> 16 & 0xffff), (unsigned)(key >> 48), (unsigned)(key & 0xffff), a);
    else snprintf(b, n, "%s %016llx", fr_what[kind], (unsigned long long)key);
}
static float f2_val(int fmt, const uint8_t *p) {   // the texel's channels added up (an integer one: its value)
    uint32_t u[4]; memcpy(u, p, 16); vka_fmt fm = {0}; const VkFormat v = vka_fmt_of(fmt, &fm) ? fm.vk : VK_FORMAT_UNDEFINED; float f; memcpy(&f, u, 4);
    switch (v) {
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return f11(u[0] & 0x7ff, 6) + f11(u[0] >> 11 & 0x7ff, 6) + f11(u[0] >> 22, 5);
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return (float)((u[0] & 1023) + (u[0] >> 10 & 1023) + (u[0] >> 20 & 1023)) / 1023.f;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return f16(u[0] & 0xffff) + f16(u[0] >> 16) + f16(u[1] & 0xffff);
    case VK_FORMAT_R16G16_SFLOAT: return f16(u[0] & 0xffff) + f16(u[0] >> 16);
    case VK_FORMAT_R16_SFLOAT: return f16(u[0] & 0xffff);
    case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_D32_SFLOAT: return isfinite(f) ? f : 1e30f;
    case VK_FORMAT_R32G32B32A32_SFLOAT: { float q[4]; memcpy(q, p, 16); f = q[0] + q[1] + q[2]; return isfinite(f) ? f : 1e30f; }
    case VK_FORMAT_R8G8B8A8_UNORM: return (float)(p[0] + p[1] + p[2] + p[3]) / 255.f;
    default: { uint32_t t = 0; for (uint32_t i = 0; i < 16 && i < fm.bpb; i++) t += p[i]; return (float)t; }
    }
}
static const f2_t *f2_find(uint64_t frame, uint64_t key, uint32_t ord, uint32_t near, const uint8_t **d) {   // (near: its place in the frame beside, looked at first)
    const int s = (int)(frame % F2S); if (g_f2f[s] != frame) return NULL;
    const uint32_t n = g_f2n[s] < F2N ? g_f2n[s] : F2N, st = near > 48 ? near - 48 : 0;
    for (uint32_t q = 0; q < n; q++) { const uint32_t i = (st + q) % n; if (g_f2[s][i].key == key && g_f2[s][i].ord == ord) { *d = (const uint8_t *)g_f2m.ptr + ((size_t)s * F2N + i) * F2B; return &g_f2[s][i]; } }
    return NULL;
}
static float f2_mean(const f2_t *e, const uint8_t *d) { float v = 0; for (int k = 0; k < 8; k++) v += f2_val(e->fmt, d + 16 * k); return v / 8; }
static int f2_off(const float v[5], float tol, float dif, float eps) {   // the third of five frames is off, the other four agree (recycled ring memory past a buffer's real end does not stay the same)
    float lo = v[0], hi = v[0]; for (int k = 0; k < 5; k++) if (k != 2) { if (!isfinite(v[k])) return 0; lo = fminf(lo, v[k]); hi = fmaxf(hi, v[k]); }
    const float m = fmaxf(fabsf(lo), fabsf(hi)), c = (lo + hi) / 2;
    return hi - lo <= tol * m + eps && !(fabsf(v[2] - c) <= dif * m + 4 * eps);
}
// Traced dispatches (DM_VK_FRAME_REC_KEYS=<shader keys in hex, commas>, with DM_VK_FRAME_REC=2; empty by default): all they read (496 bytes of each buffer, 8 texels of each image) before
// them and all they write after them, and at an odd frame every value of the five frames that is not the same in all of them, with no rule of what counts as off
int vka_fr_traced(uint64_t key) {
    static uint64_t k[16]; static int n = -1;
    if (n < 0) { n = 0; const char *e = getenv("DM_VK_FRAME_REC_KEYS"); while (e && *e && n < 16) { char *x; const uint64_t v = strtoull(e, &x, 16); if (x == e) break; k[n++] = v; e = *x ? x + 1 : x; } VLOG("frame rec: %d dispatches traced (DM_VK_FRAME_REC_KEYS)", n); }
    for (int i = 0; i < n; i++) if (k[i] == key) return 1;
    return 0;
}
static void f2_trace(uint64_t f) {
    const int s = (int)(f % F2S); if (g_f2f[s] != f) return;
    for (uint32_t i = 0; i < g_f2n[s] && i < F2N; i++) { const f2_t *e = &g_f2[s][i]; if (!e->tr || e->tr & 8) continue;
        const uint8_t *b[5]; uint32_t have = 0; char ln[1000] = ""; size_t o = 0; int nd = 0;
        for (int q = 0; q < 5; q++) if (q == 2 ? (b[q] = (const uint8_t *)g_f2m.ptr + ((size_t)s * F2N + i) * F2B, 1) : f2_find(f + (uint64_t)q - 2, e->key, e->ord, i, &b[q]) != NULL) have |= 1u << q;
        const int nv = e->buf ? e->bytes / 4 : 8;
        for (int k = 0; k < nv; k++) { float v[5]; int same = 1;
            for (int q = 0; q < 5; q++) { v[q] = NAN; if (!(have >> q & 1)) continue;
                const size_t at = (size_t)k * (e->buf ? 4 : 16), n = e->buf ? 4 : 16;
                if (e->buf) memcpy(&v[q], b[q] + at, 4); else v[q] = f2_val(e->fmt, b[q] + at);
                same &= !memcmp(b[q] + at, b[2] + at, n); }
            if (same) continue;
            nd++; if (o < sizeof ln - 90) o += (size_t)snprintf(ln + o, sizeof ln - o, " +%d %g %g [%g] %g %g;", e->buf ? 124 * (e->tr >> 4) + 4 * k : k, v[0], v[1], v[2], v[3], v[4]); }
        const uint8_t *tw; char tl[260] = ""; size_t to = 0;   // (did the bytes change between the recording and the GPU's read? By the game's CPU, or by the GPU's own steps in between)
        if (e->buf && !(e->tr & 4) && f2_find(f, e->key ^ 0x40, e->ord, i, &tw)) for (int k = 0; k < nv; k++) if (memcmp(tw + 4 * k, b[2] + 4 * k, 4) && to < sizeof tl - 50) { float x, y; memcpy(&x, tw + 4 * k, 4); memcpy(&y, b[2] + 4 * k, 4);
            to += (size_t)snprintf(tl + to, sizeof tl - to, "%s +%d %g>%g", to ? "" : " | CHANGED SINCE IT WAS RECORDED:", 124 * (e->tr >> 4) + 4 * k, x, y); }
        VLOG("frame rec: trace: queue %d: frame %llu step %u: dispatch %012llx.... %s %s binding %u format %#x, time %u, frames there %#x: %d of %d differ:%s%s", (int)e->q, (unsigned long long)f, i, (unsigned long long)(e->src >> 16 & 0x7fffffffffffull),
             e->tr & 4 ? "AFTER" : "reads", !e->buf ? "image" : e->tr & 2 ? "uniform" : "storage", (unsigned)(e->src >> 8 & 0xff), (unsigned)e->fmt, e->ord + 1, have, nd, nv, ln, tl); }
}
static void f2_report(uint64_t N) {   // the steps whose output is off in frame N alone (N or the ones beside it: the present may be named one off), two frames on each side agreeing
    for (uint64_t f = N - 1; f <= N + 1; f++) { const int s = (int)(f % F2S); if (g_f2f[s] != f) continue; uint32_t looked = 0, last = 0; int off[3] = {0};
        // (three lists with a limit each, the pictures' first: in run 431rec2 the light culling's buffers filled the one list by step 480 and the exposure and the last passes were never seen)
        for (int kind = 0; kind < 3; kind++) for (uint32_t i = 0; i < g_f2n[s] && i < F2N && off[kind] < (kind ? 25 : 80); i++) { const f2_t *e = &g_f2[s][i]; const uint8_t *b[5]; int ok = 1;
            if (e->tr || e->buf != kind || (kind && (e->ord >= 2 || f2_find(f, e->key, 2, i, &b[0])))) continue;   // (a shader dispatched three times and more: its steps change places from frame to frame)
            b[2] = (const uint8_t *)g_f2m.ptr + ((size_t)s * F2N + i) * F2B;
            for (int q = 0; q < 5 && ok; q++) if (q != 2) ok = f2_find(f + (uint64_t)q - 2, e->key, e->ord, i, &b[q]) != NULL;
            if (!ok) continue;
            looked++; if (i > last) last = i; float v[5]; char ln[300] = ""; size_t o = 0;
            if (e->buf) { for (int k = 0; k < e->bytes / 4; k++) { for (int q = 0; q < 5; q++) memcpy(&v[q], b[q] + 4 * k, 4);
                              if (fabsf(v[0]) < 1e-20f && v[0] != 0) continue;
                              if (f2_off(v, .1f, .3f, 1e-6f) && o < sizeof ln - 60) o += (size_t)snprintf(ln + o, sizeof ln - o, " +%d %g %g [%g] %g %g;", 4 * k + (e->buf >= 2 ? 124 * (e->fmt >> 8) : 0), v[0], v[1], v[2], v[3], v[4]); } }
            else { for (int q = 0; q < 5; q++) v[q] = f2_mean(e, b[q]); if (f2_off(v, .3f, .4f, 1e-4f)) o = (size_t)snprintf(ln, sizeof ln, " %g %g [%g] %g %g", v[0], v[1], v[2], v[3], v[4]); }
            if (!o) continue;
            off[kind]++;
            if (e->buf) VLOG("frame rec: frame %llu step %u: %s %016llx binding %u, time %u in the frame:%s", (unsigned long long)f, i, e->buf >= 2 ? "CPU-written values of" : "storage buffer of dispatch", (unsigned long long)e->src,
                             (unsigned)(e->buf >= 2 ? e->fmt & 0xff : e->key & 0xff), e->ord + 1, ln);
            else if (e->key >> 63) VLOG("frame rec: frame %llu step %u: image of dispatch %016llx, format %#x, time %u in the frame:%s", (unsigned long long)f, i, (unsigned long long)e->src, (unsigned)e->fmt, e->ord + 1, ln);
            else VLOG("frame rec: frame %llu step %u: target %ux%u format %#x level %u layer %u, last pixel shader %016llx, time %u in the frame:%s", (unsigned long long)f, i, (unsigned)(e->key >> 32 & 0xffff), (unsigned)(e->key >> 16 & 0xffff), (unsigned)e->fmt,
                      (unsigned)(e->key >> 12 & 15), (unsigned)(e->key & 4095), (unsigned long long)e->src, e->ord + 1, ln); }
        VLOG("frame rec: frame %llu: %u of %u steps compared over five frames, the last %u; off: %d pictures, %d buffers, %d of the CPU's", (unsigned long long)f, looked, g_f2n[s], last, off[0], off[1], off[2]); }
}
static void fr_report(uint64_t N) {   // N: the odd frame; the ring holds the frames around it
    typedef struct { fr_ent e; uint16_t c[FT]; } bk; static bk *t; if (!t) t = malloc(FHASH * sizeof *t); if (!t) return; memset(t, 0, FHASH * sizeof *t);
    const uint32_t end = atomic_load(&g_frn), lo = end > FR_N ? end - FR_N : 0; uint32_t tot[FR_KINDS][FT] = {{0}};
    for (uint32_t i = lo; i != end; i++) { const fr_ent e = g_frl[i & (FR_N - 1)]; const int64_t d = (int64_t)e.frame - (int64_t)N + 5; if (d < 0 || d >= FT || e.kind >= FR_KINDS) continue;
        tot[e.kind][d]++; uint64_t h = fr_hash(e.kind, e.key, e.a);
        for (int q = 0; q < 64; q++, h++) { bk *b = &t[h & (FHASH - 1)]; int any = 0; for (int k = 0; k < FT; k++) any |= b->c[k];
            if (!any) b->e = e; else if (b->e.kind != e.kind || b->e.key != e.key || b->e.a != e.a) continue;
            b->c[d]++; break; } }
    for (int k = 0; k < FR_KINDS; k++) { int any = 0; char ln[200] = ""; size_t o = 0; for (int d = 0; d < FT; d++) { any |= tot[k][d] != 0; o += (size_t)snprintf(ln + o, sizeof ln - o, " %u", tot[k][d]); }
        if (any) VLOG("frame rec: frames %llu to %llu, the odd one is the 6th: %s, in all:%s", (unsigned long long)(N - 5), (unsigned long long)(N + 3), fr_what[k], ln); }
    for (int64_t d = -5; d <= 3; d++) { char ln[200] = ""; size_t o = 0;   // (the order of the queues' submissions, which are replayed one after the other as they came)
        for (uint32_t i = lo; i != end; i++) { const fr_ent e = g_frl[i & (FR_N - 1)]; if (e.kind == FR_SUB && e.frame == (uint32_t)((int64_t)N + d) && o < sizeof ln - 12) o += (size_t)snprintf(ln + o, sizeof ln - o, " %llu", (unsigned long long)e.key); }
        VLOG("frame rec: frame %llu%s: submissions by queue, in order:%s", (unsigned long long)((int64_t)N + d), d ? "" : " (odd)", ln); }
    int said = 0;
    for (int kind = FR_KINDS - 1; kind >= 0; kind--) for (int i = 0; i < FHASH && said < 100; i++) { const bk *b = &t[i]; if (b->e.kind != kind) continue; int any = 0; for (int k = 0; k < FT; k++) any |= b->c[k]; if (!any) continue;
        int best = 0, bn = 0; for (int k = 0; k < FT; k++) { int n = 0; for (int j = 0; j < FT; j++) n += b->c[j] == b->c[k]; if (n > bn) { bn = n; best = b->c[k]; } }
        if (bn < FT - 2 || (b->c[4] == best && b->c[5] == best && b->c[6] == best)) continue;
        char nm[200], ln[200] = ""; size_t o = 0; fr_name(nm, sizeof nm, kind, b->e.key, b->e.a); for (int d = 0; d < FT; d++) o += (size_t)snprintf(ln + o, sizeof ln - o, d == 5 ? " [%u]" : " %u", b->c[d]);
        said++; VLOG("frame rec:   %s:%s", nm, ln); }
    if (!said) VLOG("frame rec:   nothing recorded was different in it");
    if (vka_fr_live >= 2) for (uint64_t f = N - 1; f <= N + 1; f++) f2_trace(f);
    f2_report(N);
}
static pthread_mutex_t g_frrep = PTHREAD_MUTEX_INITIALIZER;
static void *fr_report_main(void *a) { pthread_mutex_lock(&g_frrep); fr_report((uint64_t)(uintptr_t)a); pthread_mutex_unlock(&g_frrep); return NULL; }
static void fr_report_go(uint64_t N) {   // on a thread of its own: a report took 24 ms of the fence thread's (run 431rec1), which gives memory back and answers the game's waits
    pthread_t th; if (!pthread_create(&th, NULL, fr_report_main, (void *)(uintptr_t)N)) pthread_detach(th); else fr_report_main((void *)(uintptr_t)N); }
static void fr_done(void *arg) {   // (one completion thread, in fence order) the rows are here
    const int k = (int)(uintptr_t)arg; static float cell[4][FH][FW][3]; static uint64_t fno[4], nfr, odd, pend[8]; static int np; const frs_t s = g_frs[k]; const int at = (int)(nfr % 4);
    const int ten = s.fmt == 0x3D;
    for (uint32_t y = 0; y < FH; y++) { const uint32_t *r = (const uint32_t *)((const uint8_t *)g_frm.ptr + ((size_t)k * FH + y) * FMAXW * 4);
        for (uint32_t x = 0; x < FW; x++) { const uint32_t a = x * s.w / FW, b = (x + 1) * s.w / FW; uint32_t c[3] = {0};
            for (uint32_t i = a; i < b; i++) { const uint32_t v = r[i]; if (ten) { c[0] += v >> 2 & 255; c[1] += v >> 12 & 255; c[2] += v >> 22 & 255; } else { c[0] += v & 255; c[1] += v >> 8 & 255; c[2] += v >> 16 & 255; } }
            for (int q = 0; q < 3; q++) cell[at][y][x][q] = b > a ? (float)c[q] / (float)(b - a) : 0; } }
    fno[at] = s.frame; nfr++; atomic_store(&g_frbusy[k], 0);
    if (nfr >= 3) { const int A = (int)((nfr - 3) % 4), B = (int)((nfr - 2) % 4); int n = 0; double sa = 0, sb = 0, sc = 0, pc = 0; static double before; static struct { double pc, a, b, c; uint64_t f; } cand;
        if (fno[A] + 1 == fno[B] && fno[B] + 1 == fno[at]) {
            for (int y = 0; y < FH; y++) for (int x = 0; x < FW; x++) { const float *a = cell[A][y][x], *b = cell[B][y][x], *c = cell[at][y][x]; int hit = 0;
                for (int q = 0; q < 3; q++) { const float d1 = b[q] - a[q], d2 = b[q] - c[q]; hit |= d1 * d2 > 0 && fabsf(d1) > 8 && fabsf(d2) > 8 && fabsf(a[q] - c[q]) < .35f * fminf(fabsf(d1), fabsf(d2)); }
                n += hit; sa += a[0] + a[1] + a[2]; sb += b[0] + b[1] + b[2]; sc += c[0] + c[1] + c[2]; }
            pc = 100.0 * n / (FW * FH);
        }
        // (the frame before B is judged now: things that move or flash, snow, leaves, make odd frames in a row; the faults looked for stand alone)
        if (cand.pc >= VKA_ENVF("DM_VK_FRAME_REC_MIN", 3.0) && before < cand.pc / 3 && pc < cand.pc / 3) { odd++; const double m = 3.0 * FW * FH;
            const int full = (int)odd <= VKA_ENV("DM_VK_FRAME_REC_MAX", 200) && np < 8;
            VLOG("frame rec: ODD FRAME %llu: %.1f %% of the picture unlike both its neighbours, which agree; mean brightness %.1f, %.1f, %.1f (%llu odd so far of %llu frames)%s", (unsigned long long)cand.f, cand.pc, cand.a / m, cand.b / m, cand.c / m, (unsigned long long)odd, (unsigned long long)nfr,
                 full ? "" : "; not looked into (DM_VK_FRAME_REC_MAX)");
            if (full) pend[np++] = cand.f; }
        before = cand.pc; cand.pc = pc; cand.f = fno[B]; cand.a = sa; cand.b = sb; cand.c = sc; }
    while (np && s.frame >= pend[0] + 4) { fr_report_go(pend[0]); np--; memmove(pend, pend + 1, (size_t)np * sizeof *pend); }
    if (nfr % 1800 == 0) VLOG("frame rec: %llu frames looked at, %llu odd; so far: images over one the GPU wrote, same storage and shape: %llu shared it, %llu were made anew after it had gone (LOST); refused %llu, not made again %llu, unbound reads %llu",
                              (unsigned long long)nfr, (unsigned long long)odd, (unsigned long long)atomic_load(&g_fr_sum[FR_SHARE]), (unsigned long long)atomic_load(&g_fr_sum[FR_LOST]), (unsigned long long)atomic_load(&g_fr_sum[FR_REFUSED]),
                              (unsigned long long)atomic_load(&g_fr_sum[FR_NOMAKE]), (unsigned long long)atomic_load(&g_fr_sum[FR_UNBOUND]));
}
void vka_fr_commit(uint64_t fence) { if (g_frk >= 0) { const int k = g_frk; g_frk = -1; vka_after(fence, fr_done, (void *)(uintptr_t)k); } }
static uint8_t *f2_new(uint64_t key, int fmt, int buf, int bytes, VkDeviceSize *off) {
    const uint64_t f = vka_job_frame(); const int s = (int)(f % F2S); if (g_f2f[s] != f) { g_f2n[s] = 0; g_f2f[s] = f; }
    if (g_f2n[s] >= F2N) return NULL;
    static struct { uint64_t key; uint32_t frame, n; } ho[16384];   // (how often the key came in this frame)
    const uint32_t i = g_f2n[s]; uint32_t ord = 0;
    for (uint32_t q = 0, h = (uint32_t)(key * 0x9E3779B97F4A7C15ull >> 50); q < 32; q++, h = (h + 1) & 16383) {
        if (ho[h].frame != (uint32_t)f || !ho[h].n) { ho[h].key = key; ho[h].frame = (uint32_t)f; ho[h].n = 1; break; }
        if (ho[h].key == key) { ord = ho[h].n++; break; } }
    g_f2[s][i] = (f2_t){key, f, key, ord, fmt, (uint8_t)buf, (uint8_t)bytes, (uint8_t)vka_fr_tr, (uint8_t)vka_fr_q}; g_f2n[s]++;
    const size_t at = ((size_t)s * F2N + i) * F2B; *off = g_f2m.off + at; return (uint8_t *)g_f2m.ptr + at;
}
int vka_fr_img(VkCommandBuffer cb, vka_img *im, uint32_t lv, uint32_t ly, uint64_t key) {   // (2; after a step's barrier) 1 = the caller records a barrier
    if (vka_fr_live < 2 || !im || !im->img || lv >= im->levels || im->rs || im->f.fx || im->f.bh > 1 || !(im->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || im->samples > 1 || im->f.bw > 1 || im->f.bpb > 16 || (im->f.bpb & (im->f.bpb - 1))) return 0;
    const uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1; VkDeviceSize o; const int z = im->f.kind >= 3, v3 = im->d.target == NVN_TEXTURE_TARGET_3D; if (z && im->f.kind != 3) return 0;
    if (!key) key = ((uint64_t)im->d.format & 0x7fff) << 48 | (uint64_t)(w & 0xffff) << 32 | (uint64_t)(h & 0xffff) << 16 | (lv & 15) << 12 | (ly & 4095);
    if (!f2_new(key, im->d.format, 0, F2B > 128 ? 128 : F2B, &o)) return 0;
    VkBufferImageCopy c[8]; const uint32_t dz = im->depth >> lv ? im->depth >> lv : 1;
    for (uint32_t i = 0; i < 8; i++) c[i] = (VkBufferImageCopy){.bufferOffset = o + 16 * i, .imageSubresource = {z ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, lv, v3 ? 0 : ly, 1},
                                                                .imageOffset = {(int32_t)((2 * (i % 4) + 1) * w / 8), (int32_t)((2 * (i / 4) + 1) * h / 4), v3 ? (int32_t)(dz / 2) : 0}, .imageExtent = {1, 1, 1}};
    if (!(key >> 63)) { const int s = (int)(vka_job_frame() % F2S); g_f2[s][g_f2n[s] - 1].src = vka_fr_fs; }
    vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, g_f2m.buf, 8, c); return 1;
}
// The game's commands that write a storage buffer a traced dispatch uses (buffer clear, copy, inline update, texture to buffer; the first 64 are logged). None logged although the
// bytes change: other dispatches write them, or the game's CPU does
static struct { uint64_t a, e; } g_trb[256]; static int g_ntrb;   // (the replay thread's: DM_VK_PAR is off with 2)
void vka_fr_wr(const char *what, uint64_t addr, uint64_t n) {
    static int said; for (int i = 0; i < g_ntrb && said < 64; i++) if (addr < g_trb[i].e && g_trb[i].a < addr + n) {
        said++; VLOG("frame rec: frame %llu: queue %d: %s writes %#llx, %llu bytes: a traced dispatch's storage buffer at %#llx", (unsigned long long)vka_job_frame(), vka_fr_q, what, (unsigned long long)addr, (unsigned long long)n, (unsigned long long)g_trb[i].a); return; }
}
int vka_fr_buf(VkCommandBuffer cb, uint64_t addr, uint64_t size, uint64_t key) {
    if (vka_fr_live > 1 && (vka_fr_tr & 3) == 1) { const uint64_t e = addr + (size && size < 496 ? size : 496); int i = 0; while (i < g_ntrb && g_trb[i].a != addr) i++;
        if (i < 256) { g_trb[i].a = addr; g_trb[i].e = e; if (i == g_ntrb) g_ntrb++; } }
    if (vka_fr_live < 2 || !addr || (addr & 3)) return 0;
    uint32_t n = !size || size > 128 ? 128 : (uint32_t)size & ~3u; VkBuffer b; VkDeviceSize bo, o; const uint64_t run = n ? vka_addr_run(addr, n, &b, &bo) : 0; if (run < 4) return 0;
    if (run < n) n = (uint32_t)run & ~3u;
    if (!f2_new(key, 0, 1, (int)n > 124 ? 124 : (int)n, &o)) return 0;
    const VkBufferCopy c = {bo, o, n}; vk.vkCmdCopyBuffer(cb, b, g_f2m.buf, 1, &c); return 1;
}
void vka_fr_twin(const void *v, uint32_t n, uint64_t key) {   // (a traced buffer as the CPU sees it when the dispatch is recorded: tr | 8)
    VkDeviceSize o; const int tr = vka_fr_tr; vka_fr_tr = tr | 8; uint8_t *d = f2_new(key, 0, 1, (int)n, &o); vka_fr_tr = tr; if (d) memcpy(d, v, n); }
void vka_fr_val(const void *v, uint32_t n, uint64_t key, uint32_t binding, uint32_t part) {   // values the CPU gave a step: a part of a uniform buffer (any recording thread)
    VkDeviceSize o; if (n > 124) n = 124;
    pthread_mutex_lock(&g_f2mu);
    uint8_t *d = f2_new((key ^ (uint64_t)(binding * 131 + part + 1) * 0x9E3779B97F4A7C15ull) & ~(1ull << 63), (int)(binding & 0xff) | (int)part << 8, 2, (int)n, &o);
    if (d) { memcpy(d, v, n); const int s = (int)(vka_job_frame() % F2S); g_f2[s][g_f2n[s] - 1].src = key; }
    pthread_mutex_unlock(&g_f2mu);
}
// The textures of a stage's bindings: their IDs into b, each described in a line of its own the first time in the frame
void vka_pd_tex(const vka_res *r, int n, char *b, size_t bn) {
    size_t o = strlen(b);
    for (int i = 0; i < n; i++) {
        if (r[i].what != VKA_R_TEX && r[i].what != VKA_R_IMG && r[i].what != VKA_R_TBUF) continue;
        if (o + 24 < bn) o += (size_t)snprintf(b + o, bn - o, " %u:T%d%s", r[i].binding, r[i].tid, r[i].what == VKA_R_IMG ? "(image)" : r[i].what == VKA_R_TBUF ? "(buffer)" : "");
        if (r[i].tid <= 0 || r[i].tid >= MAXTID || g_said[r[i].tid]) continue;
        g_said[r[i].tid] = 1; char t[400]; vka_tex_id_desc(r[i].tid, t, sizeof t);
        vka_pd_log("pass dump:   T%d = %s", r[i].tid, t);
        if (vka_pd_all) { char s[640], c[400]; vka_tex_id_state(r[i].tid, s, sizeof s); vka_tex_id_content(r[i].tid, c, sizeof c); vka_pd_log("pass dump:   T%d state: %s; %s", r[i].tid, s, c); vka_tex_id_bytes(r[i].tid); }
    }
}
#endif
