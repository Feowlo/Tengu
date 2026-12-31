// The direct renderer's DLSS stand-in (vka_dlss.c, temporal_upscale.frag) on this PC's Vulkan: the file itself, over stubs of the replay it belongs to.
// Made scenes are point sampled at 320x180 with a camera jitter, as a game renders them, upscaled to 640x360, and compared with 64 samples a pixel.
// usage: tools/check-dlss-temporal.sh [folder for pictures]
#include "vka.h"
#include <dlfcn.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

enum { IW = 320, IH = 180, OW = 640, OH = 360, FRAMES = 24, SEEN = 8, F_COLOR = 0x3f, F_MOTION = 0x11, F_ODD = 0x99 };
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED: " __VA_ARGS__); printf("\n"); } } while (0)
#define OK(r) do { VkResult r_ = (r); if (r_) { printf("%s:%d: Vulkan %d\n", __FILE__, __LINE__, r_); exit(1); } } while (0)

// ---------- What vka_dlss.c takes from the replay ----------
vka_fns vk; vka_dev V; _Atomic uint32_t vka_env_gen = 1; __thread uint64_t vka_t_fence; uint32_t vka_scale_up = 1, vka_scale_shift;
static int g_temporal = 1, g_lines, g_images, g_fail_mem; static uint64_t g_now = 1000000000; static char g_last[1024];
static VkQueue g_q; static VkCommandPool g_pool; static VkCommandBuffer g_cb; static VkFence g_fence;
static struct { void (*fn)(void *); void *arg; uint64_t fence; } g_later[64]; static int g_nlater; static uint64_t g_done;

__thread int vka_hitch_rp; int vka_lockprof_on;
int vka_mlock_t(pthread_mutex_t *m, const char *file, int line) { (void)file; (void)line; return (pthread_mutex_lock)(m); }
int vka_mlock_rp(pthread_mutex_t *m, const char *file, int line) { return vka_mlock_t(m, file, line); }
double vka_env_slow(vka_envc *c, const char *key, double def) { (void)c; return !strcmp(key, "DM_VK_DLSS_TEMPORAL") ? g_temporal : def; }
uint64_t now_ns(void) { return g_now; }
void dm_log(const char *file, int line, const char *func, const char *fmt, ...) {
    (void)file; (void)line; (void)func;
    va_list a; va_start(a, fmt); vsnprintf(g_last, sizeof g_last, fmt, a); va_end(a); g_lines++;
    if (strstr(g_last, "[RED]") && !g_fail_mem) CHECK(0, "%s", g_last);
}
uint64_t vka_fence_last(void) { return vka_t_fence; }
void vka_after_n(uint64_t fence, void (*fn)(void *), void *arg, const char *name) {
    (void)name;
    if (fence <= g_done) { fn(arg); return; }
    if (g_nlater == 64) exit(1);
    g_later[g_nlater].fn = fn; g_later[g_nlater].arg = arg; g_later[g_nlater++].fence = fence;
}
uint32_t vka_mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    VkPhysicalDeviceMemoryProperties p; vk.vkGetPhysicalDeviceMemoryProperties(V.pd, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; i++) if ((bits >> i & 1) && (p.memoryTypes[i].propertyFlags & want) == want && !(p.memoryTypes[i].propertyFlags & avoid)) return i;
    return UINT32_MAX;
}
VkResult vka_imem_bind(VkImage img, uint32_t type, const VkMemoryRequirements *mr, vka_imem *m) {
    memset(m, 0, sizeof *m);
    if (g_fail_mem) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr->size, .memoryTypeIndex = type};
    OK(vk.vkAllocateMemory(V.dev, &ai, NULL, &m->dm)); g_images++;
    return vk.vkBindImageMemory(V.dev, img, m->dm, 0);
}
void vka_imem_free(vka_imem *m) { if (m->dm) { vk.vkFreeMemory(V.dev, m->dm, NULL); g_images--; } memset(m, 0, sizeof *m); }
void vka_barrier_at(VkCommandBuffer cb, const char *file, int line) {
    (void)file; (void)line;
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
void vka_img_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = {aspect, 0, 1, 0, 1}};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
void vka_dyn_invalidate(void) {}
void vka_img_written_at(vka_img *im, const char *file, int line) { (void)im; (void)file; (void)line; }
void vka_tex_own(vka_img *im, VkCommandBuffer cb) { (void)im; (void)cb; }
int vka_fmt_of(int f, vka_fmt *o) {
    memset(o, 0, sizeof *o); o->bpb = 4; o->bw = o->bh = 1;
    o->vk = o->view = f == F_COLOR ? VK_FORMAT_B10G11R11_UFLOAT_PACK32 : f == F_MOTION ? VK_FORMAT_R16G16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    return 1;
}

typedef struct { tex_t t; vka_img im; VkDeviceMemory mem; VkImageView view; VkBuffer buf; VkDeviceMemory bmem; uint32_t *px; } tex;
static tex *g_tex[16]; static int g_ntex;
vka_img *vka_tex_get(const tex_t *t, VkCommandBuffer cb) { (void)cb; for (int i = 0; i < g_ntex; i++) if (&g_tex[i]->t == t) return &g_tex[i]->im; return NULL; }
VkImageView vka_view(vka_img *im, VkFormat fmt, VkImageViewType type, VkImageAspectFlags aspect, uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, const VkComponentMapping *swz) {
    (void)fmt; (void)type; (void)aspect; (void)level; (void)nlevels; (void)layer; (void)nlayers; (void)swz;
    for (int i = 0; i < g_ntex; i++) if (&g_tex[i]->im == im) return g_tex[i]->view;
    return VK_NULL_HANDLE;
}

// ---------- The device ----------
static void vulkan(void) {
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW); if (!lib) { printf("cannot: no libvulkan.so.1\n"); exit(77); }
    vk.vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance in = VK_NULL_HANDLE;
#define GET(f) vk.f = (PFN_##f)vk.vkGetInstanceProcAddr(in, #f);
    VKA_GLOBAL_FNS(GET)
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (vk.vkCreateInstance(&ici, NULL, &in)) { printf("cannot: no Vulkan driver\n"); exit(77); }
    VKA_INSTANCE_FNS(GET) VKA_DEVICE_FNS(GET)
    uint32_t n = 1; vk.vkEnumeratePhysicalDevices(in, &n, &V.pd); if (!n) { printf("cannot: no Vulkan device\n"); exit(77); }
    VkPhysicalDeviceProperties pr; vk.vkGetPhysicalDeviceProperties(V.pd, &pr); printf("on %s\n", pr.deviceName);
    const float prio = 1; const char *ext[] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
    VkPhysicalDeviceVulkan13Features f3 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f3, .features = {.fragmentStoresAndAtomics = VK_TRUE}};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = ext};
    OK(vk.vkCreateDevice(V.pd, &di, NULL, &V.dev)); V.push_desc = 1;
    vk.vkGetDeviceQueue(V.dev, 0, 0, &g_q);
    VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    OK(vk.vkCreateCommandPool(V.dev, &ci, NULL, &g_pool));
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_pool, .commandBufferCount = 1};
    OK(vk.vkAllocateCommandBuffers(V.dev, &ai, &g_cb));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; OK(vk.vkCreateFence(V.dev, &fi, NULL, &g_fence));
}
static void begin(void) {
    vka_t_fence++;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; OK(vk.vkBeginCommandBuffer(g_cb, &bi));
}
static void submit(void) {
    OK(vk.vkEndCommandBuffer(g_cb));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g_cb};
    OK(vk.vkQueueSubmit(g_q, 1, &si, g_fence)); OK(vk.vkWaitForFences(V.dev, 1, &g_fence, VK_TRUE, UINT64_MAX)); vk.vkResetFences(V.dev, 1, &g_fence);
    g_done = vka_t_fence;
    const int n = g_nlater; g_nlater = 0;
    for (int i = 0; i < n; i++) g_later[i].fn(g_later[i].arg);
}
static tex *tex_new(int w, int h, int format) {   // 4 bytes a texel, with a buffer its content comes from and goes to
    tex *x = calloc(1, sizeof *x); g_tex[g_ntex++] = x;
    x->t.d.width = (uint32_t)w; x->t.d.height = (uint32_t)h; x->t.d.format = format; x->t.serial = (uint64_t)g_ntex;
    vka_img *im = &x->im; im->w = (uint32_t)w; im->h = (uint32_t)h; im->layers = im->levels = im->samples = 1; im->d = x->t.d; im->serial = x->t.serial; vka_fmt_of(format, &im->f);
    im->usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (format == F_COLOR ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = im->f.vk, .extent = {im->w, im->h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .usage = im->usage};
    VkMemoryRequirements mr; OK(vk.vkCreateImage(V.dev, &ii, NULL, &im->img)); vk.vkGetImageMemoryRequirements(V.dev, im->img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = vka_mem_type(mr.memoryTypeBits, 0, 0)};
    OK(vk.vkAllocateMemory(V.dev, &ai, NULL, &x->mem)); OK(vk.vkBindImageMemory(V.dev, im->img, x->mem, 0));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = im->f.view, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    OK(vk.vkCreateImageView(V.dev, &vi, NULL, &x->view));
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)w * (VkDeviceSize)h * 4, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    OK(vk.vkCreateBuffer(V.dev, &bi, NULL, &x->buf)); vk.vkGetBufferMemoryRequirements(V.dev, x->buf, &mr);
    ai.allocationSize = mr.size; ai.memoryTypeIndex = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    OK(vk.vkAllocateMemory(V.dev, &ai, NULL, &x->bmem)); OK(vk.vkBindBufferMemory(V.dev, x->buf, x->bmem, 0)); OK(vk.vkMapMemory(V.dev, x->bmem, 0, VK_WHOLE_SIZE, 0, (void **)&x->px));
    begin(); vka_img_barrier(g_cb, im->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL); submit();
    return x;
}
static VkBufferImageCopy whole(const tex *x) { return (VkBufferImageCopy){.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {x->im.w, x->im.h, 1}}; }
static void put(tex *x) { VkBufferImageCopy c = whole(x); vk.vkCmdCopyBufferToImage(g_cb, x->buf, x->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c); vka_barrier(g_cb); }
static void take(tex *x) { VkBufferImageCopy c = whole(x); vk.vkCmdCopyImageToBuffer(g_cb, x->im.img, VK_IMAGE_LAYOUT_GENERAL, x->buf, 1, &c); vka_barrier(g_cb); }

// ---------- The scenes ----------
typedef struct { float c[3]; } rgb;
static uint32_t small_float(float v, int mant) {   // an unsigned float of 5 exponent bits, rounded
    if (!(v > 0)) return 0;
    int e; float m = frexpf(v, &e); e += 14;       // v = m 2^(e-14), m in 0.5..1
    if (e <= 0) return (uint32_t)lrintf(ldexpf(v, 14 + mant));
    uint32_t q = (uint32_t)lrintf((2 * m - 1) * (float)(1 << mant)) + ((uint32_t)e << mant);
    return q;
}
static float big_float(uint32_t v, int mant) {
    const uint32_t e = v >> mant, m = v & ((1u << mant) - 1);
    return e ? ldexpf(1 + (float)m / (float)(1 << mant), (int)e - 15) : ldexpf((float)m, -14 - mant);
}
static uint32_t pack(rgb p) { return small_float(p.c[0], 6) | small_float(p.c[1], 6) << 11 | small_float(p.c[2], 5) << 22; }
static rgb unpack(uint32_t v) { return (rgb){{big_float(v & 0x7ff, 6), big_float(v >> 11 & 0x7ff, 6), big_float(v >> 22, 5)}}; }
static uint32_t half2(float x, float y) {
    const uint32_t a = small_float(fabsf(x), 10) | (x < 0 ? 0x8000u : 0), b = small_float(fabsf(y), 10) | (y < 0 ? 0x8000u : 0); return a | b << 16; }

typedef struct { const char *name; float cam[2], obj[2]; int mute; } scene;   // movement a frame, in output pixels; mute: the object's is not in the motion vectors
static const float OBJ_R = 60, OBJ_X = 180, OBJ_Y = 190;
static int in_obj(const scene *s, int t, float x, float y) { const float dx = x - OBJ_X - s->obj[0] * (float)t, dy = y - OBJ_Y - s->obj[1] * (float)t; return dx * dx + dy * dy < OBJ_R * OBJ_R; }
static float bump(float v) { return 0.5f + 0.5f * sinf(v); }
static rgb look(const scene *s, int t, float x, float y) {   // the picture at an output position: hard edges at slants, thin lines, fine texture
    if (in_obj(s, t, x, y)) {
        const float u = x - s->obj[0] * (float)t, v = y - s->obj[1] * (float)t;
        const int hair = fmodf(u * 0.94f + v * 0.34f + 1000, 7) < 1.6f;
        return hair ? (rgb){{0.05f, 0.03f, 0.02f}} : (rgb){{0.85f, 0.55f + 0.1f * bump(v * 0.2f), 0.3f}};
    }
    const float u = x - s->cam[0] * (float)t + 2000, v = y - s->cam[1] * (float)t + 2000;
    const int tile = ((int)floorf((u + 0.31f * v) / 37) + (int)floorf((v - 0.27f * u) / 29)) & 1, wire = fmodf(v + 0.13f * u, 41) < 1.2f;
    const float g = 0.02f * bump(u * 0.9f) * bump(v * 1.1f);
    if (wire) return (rgb){{0.9f, 0.9f, 0.95f}};
    return tile ? (rgb){{0.10f + g, 0.25f + g, 0.12f}} : (rgb){{0.30f, 0.45f + g, 0.60f + g}};
}
static float halton(int i, int b) { float f = 1, r = 0; for (; i; i /= b) { f /= (float)b; r += f * (float)(i % b); } return r; }
static void render(const scene *s, int t, const float j[2], tex *color, tex *motion, float mv_sign) {   // as a game does: one sample a pixel, at k + 0.5 - jitter
    for (int y = 0; y < IH; y++) for (int x = 0; x < IW; x++) {
        const float px = ((float)x + 0.5f - j[0]) * OW / IW, py = ((float)y + 0.5f - j[1]) * OH / IH;
        color->px[y * IW + x] = pack(look(s, t, px, py));
        const float *m = in_obj(s, t, px, py) && !s->mute ? s->obj : s->cam;                       // the previous position less this one, as a share of the screen
        motion->px[y * IW + x] = half2(-mv_sign * m[0] / OW, -mv_sign * m[1] / OH);
    }
}
static float shown(float v) { return powf(v < 0 ? 0 : v > 1 ? 1 : v, 1 / 2.2f); }   // as the eye gets it
static rgb *truth(const scene *s, int t) {   // as shown; kept for the scene's next runs
    static rgb *kept[FRAMES]; static const scene *of;
    if (of != s) { for (int i = 0; i < FRAMES; i++) { free(kept[i]); kept[i] = NULL; } of = s; }
    if (kept[t]) return kept[t];
    rgb *o = kept[t] = malloc(sizeof *o * OW * OH);
    for (int y = 0; y < OH; y++) for (int x = 0; x < OW; x++) {
        rgb a = {{0}};
        for (int k = 0; k < 64; k++) { const rgb p = look(s, t, (float)x + ((float)(k % 8) + 0.5f) / 8, (float)y + ((float)(k / 8) + 0.5f) / 8); for (int c = 0; c < 3; c++) a.c[c] += p.c[c] / 64; }
        for (int c = 0; c < 3; c++) o[y * OW + x].c[c] = shown(a.c[c]);
    }
    return o;
}

// ---------- Runs ----------
static tex *g_in, *g_mv, *g_out;
static p_dlss record(uint64_t net, const float j[2]) {
    return (p_dlss){.color = &g_in->t, .output = &g_out->t, .motion = &g_mv->t, .in_size = {IW, IH}, .out_size = {OW, OH}, .jitter = {j[0], j[1]}, .mv_scale = {IW, IH}, .pre_exposure = 1, .flags = 0x2000000a, .net = net};
}
static void picture(const char *dir, const char *scene_, const char *what, const rgb *p) {
    if (!dir) return;
    char f[512]; snprintf(f, sizeof f, "%s/%s-%s.ppm", dir, scene_, what); FILE *o = fopen(f, "wb"); if (!o) return;
    fprintf(o, "P6\n%d %d\n255\n", OW, OH);
    for (int i = 0; i < OW * OH; i++) for (int c = 0; c < 3; c++) { fputc((int)lrintf(p[i].c[c] * 255), o); }
    fclose(o);
}
typedef struct { double error, crawl, trail; } result;   // error: to the truth; crawl: change from frame to frame that the truth does not have; trail: the error where the object was up to 6 frames ago
static result run(const scene *s, int temporal, float mv_sign, const char *dir, const char *what) {
    static uint64_t net = 100; net++; g_temporal = temporal; atomic_fetch_add(&vka_env_gen, 1);
    result r = {0}; double nt = 0; rgb *last = NULL, *last_true = NULL;
    for (int t = 0; t < FRAMES; t++) {
        const float j[2] = {halton(t % 16 + 1, 2) - 0.5f, halton(t % 16 + 1, 3) - 0.5f};
        render(s, t, j, g_in, g_mv, mv_sign); g_now += 33333333;
        p_dlss c = record(net, j); c.reset = t == 0;
        begin(); put(g_in); put(g_mv); vka_dlss_eval(g_cb, &c); take(g_out); submit();
        if (t < FRAMES - SEEN - 1) continue;
        rgb *w = truth(s, t), *o = malloc(sizeof *o * OW * OH);
        for (int i = 0; i < OW * OH; i++) { o[i] = unpack(g_out->px[i]); for (int k = 0; k < 3; k++) o[i].c[k] = shown(o[i].c[k]); }
        if (last) for (int i = 0; i < OW * OH; i++) for (int k = 0; k < 3; k++) {
            const double e = o[i].c[k] - w[i].c[k], d = (o[i].c[k] - last[i].c[k]) - (w[i].c[k] - last_true[i].c[k]);
            r.error += e * e; r.crawl += d * d;
            const float x = (float)(i % OW) + 0.5f, y = (float)(i / OW) + 0.5f;
            if (!in_obj(s, t, x, y) && in_obj(s, t - 6, x, y)) { r.trail += e * e; nt++; }
        }
        if (t == FRAMES - 1) { picture(dir, s->name, what, o); picture(dir, s->name, "truth", w); }
        free(last); last = o; last_true = w;
    }
    free(last);
    r.error = sqrt(r.error / (SEEN * 3.0 * OW * OH)); r.crawl = sqrt(r.crawl / (SEEN * 3.0 * OW * OH)); r.trail = nt ? sqrt(r.trail / nt) : 0;
    vka_dlss_net_gone(net);
    return r;
}
static void scenes(const char *dir) {
    // most: the temporal upscale's error, crawl and trail as a share of the spatial one's
    static const struct { scene s; double error, crawl, trail; } S[] = {
        {{"still", {0, 0}, {0, 0}, 0}, 0.65, 0.15, 0},
        {{"pan", {1.3f, 0.6f}, {1.3f, 0.6f}, 0}, 0.85, 0.80, 0},
        {{"object", {0, 0}, {5.3f, 1.7f}, 0}, 0.75, 0.60, 1.0},
        {{"both", {1.3f, 0.6f}, {-2.6f, 1.7f}, 0}, 0.85, 0.80, 1.0},
        {{"mute", {0, 0}, {5.3f, 1.7f}, 1}, 0.95, 0.80, 1.7},   // (nothing tells the upscale that it moved: some trail is there)
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        const result a = run(&S[i].s, 0, 1, dir, "spatial"), b = run(&S[i].s, 1, 1, dir, "temporal"), c = run(&S[i].s, 1, -1, NULL, "");
        printf("%-7s error: spatial %.4f, temporal %.4f (%.0f%%); crawl: %.4f, %.4f (%.0f%%); trail: %.4f, %.4f; motion reversed: error %.4f\n", S[i].s.name, a.error, b.error,
               100 * b.error / a.error, a.crawl, b.crawl, 100 * b.crawl / a.crawl, a.trail, b.trail, c.error);
        CHECK(b.error <= S[i].error * a.error, "%s: the temporal upscale's error", S[i].s.name);
        CHECK(b.crawl <= S[i].crawl * a.crawl, "%s: the temporal upscale's crawl", S[i].s.name);
        CHECK(!S[i].trail || b.trail <= S[i].trail * a.trail, "%s: a trail behind the object", S[i].s.name);
        CHECK(!i || S[i].s.mute || c.error > b.error, "%s: motion vectors of the wrong sign go unnoticed", S[i].s.name);
    }
}

// ---------- The histories ----------
static uint32_t *g_keep[2];
static void one(const p_dlss *c, int keep) { begin(); put(g_in); put(g_mv); vka_dlss_eval(g_cb, c); take(g_out); submit(); if (keep >= 0) memcpy(g_keep[keep], g_out->px, OW * OH * 4); g_now += 33333333; }
static int same(void) { return !memcmp(g_keep[0], g_keep[1], OW * OH * 4); }
static void fill(tex *x, uint32_t v) { for (uint32_t i = 0; i < x->im.w * x->im.h; i++) x->px[i] = v; }
static void histories(void) {
    const scene s = {"still", {0, 0}, {0, 0}}; const float j[2] = {0.25f, -0.25f}; const uint32_t grey = pack((rgb){{0.5f, 0.5f, 0.5f}});
    for (int i = 0; i < 2; i++) g_keep[i] = malloc(OW * OH * 4);
    g_temporal = 1; atomic_fetch_add(&vka_env_gen, 1);
    p_dlss a = record(1, j), b = record(2, j);
    CHECK(g_images == 0, "histories of finalized networks are still there: %d images", g_images);
    // another network's evaluations in between change nothing
    render(&s, 0, j, g_in, g_mv, 1); one(&a, -1); one(&a, 0);
    vka_dlss_net_gone(1); one(&a, -1);
    fill(g_in, grey); one(&b, -1); CHECK(g_images == 4, "two networks: %d images", g_images);
    render(&s, 0, j, g_in, g_mv, 1); one(&a, 1); CHECK(same(), "a network's evaluation changed another's history");
    CHECK(strstr(g_last, "network 2, temporal") && strstr(g_last, "format 0x11"), "the log line: %s", g_last);
    // two evaluations in one submission, of two pictures: each goes on from its own
    vka_dlss_net_gone(1); vka_dlss_net_gone(2); tex *other = tex_new(IW, IH, F_COLOR); fill(other, grey);
    for (int i = 0; i < 2; i++) {
        p_dlss o = a; o.color = &other->t;
        begin(); put(g_in); put(g_mv); put(other); vka_dlss_eval(g_cb, &a); take(g_out); vka_dlss_eval(g_cb, &o); submit(); g_now += 33333333;
    }
    memcpy(g_keep[1], g_out->px, OW * OH * 4); CHECK(same(), "two evaluations in a submission share a history"); CHECK(g_images == 4, "two evaluations a submission: %d images", g_images);
    vka_dlss_net_gone(1); CHECK(g_images == 0, "a finalized network's images stay: %d", g_images);
    // a reset, a gap and a new size start again; without a reset the old picture is still in it
    const char *const how[] = {"the game's reset", "a gap of a second", "another output size", "nothing"};
    one(&a, -1); vka_dlss_net_gone(1); one(&a, 0);
    for (int k = 0; k < 4; k++) {
        vka_dlss_net_gone(1); fill(g_in, pack((rgb){{0.52f, 0.5f, 0.5f}})); for (int i = 0; i < 3; i++) one(&a, -1);
        render(&s, 0, j, g_in, g_mv, 1); p_dlss c = a;
        if (k == 0) c.reset = 1;
        if (k == 1) g_now += 1000000000;
        if (k == 2) { p_dlss half = a; half.out_size[0] = OW / 2; half.out_size[1] = OH / 2; one(&half, -1); }
        one(&c, 1); CHECK(same() == (k < 3), "after %s the history is %s", how[k], k < 3 ? "still used" : "not used");
    }
    // subrectangles: the same picture at an offset in larger textures gives the same output there
    vka_dlss_net_gone(1); one(&a, -1); one(&a, 0); vka_dlss_net_gone(1);
    tex *bi = tex_new(IW + 40, IH + 24, F_COLOR), *bm = tex_new(IW + 16, IH + 8, F_MOTION), *bo = tex_new(OW + 30, OH + 10, F_COLOR); fill(bi, grey); fill(bm, half2(0.3f, 0.3f)); fill(bo, 0);
    for (int y = 0; y < IH; y++) { memcpy(bi->px + (y + 24) * (IW + 40) + 40, g_in->px + y * IW, IW * 4); memcpy(bm->px + (y + 8) * (IW + 16) + 16, g_mv->px + y * IW, IW * 4); }
    p_dlss c = a; c.color = &bi->t; c.motion = &bm->t; c.output = &bo->t; c.in_base[0] = 40; c.in_base[1] = 24; c.mv_base[0] = 16; c.mv_base[1] = 8; c.out_base[0] = 30; c.out_base[1] = 10;
    for (int i = 0; i < 2; i++) { begin(); put(bi); put(bm); if (!i) put(bo); vka_dlss_eval(g_cb, &c); take(bo); submit(); g_now += 33333333; }
    int off = 0; for (int y = 0; y < OH; y++) for (int x = 0; x < OW; x++) off += bo->px[(y + 10) * (OW + 30) + x + 30] != g_keep[0][y * OW + x];
    CHECK(off < OW * OH / 100, "a subrectangle's output differs in %d pixels", off); CHECK(!bo->px[0], "the output outside its subrectangle was drawn over");
    // what has no history is the spatial upscale, to the bit
    vka_dlss_net_gone(1); g_temporal = 0; atomic_fetch_add(&vka_env_gen, 1); one(&a, 0); g_temporal = 1; atomic_fetch_add(&vka_env_gen, 1);
    tex *odd = tex_new(IW, IH, F_ODD); fill(odd, 0);
    for (int k = 0; k < 4; k++) {
        static const char *const W[] = {"no motion vectors", "the motion vectors' format", "hold the jitter", "no memory for a history"};
        c = a; c.net = 50 + (uint64_t)k;
        if (k == 0) c.motion = NULL;
        if (k == 1) c.motion = &odd->t;
        if (k == 2) c.flags |= 4;
        g_fail_mem = k == 3; one(&c, 1); g_fail_mem = 0;
        CHECK(same(), "%s: not the spatial upscale", W[k]); CHECK(strstr(g_last, "spatial, because of") && strstr(g_last, W[k]), "%s: the log line: %s", W[k], g_last);
    }
    const int lines = g_lines; one(&a, -1); one(&a, -1); one(&b, -1); one(&a, -1); one(&b, -1); CHECK(g_lines - lines <= 2, "%d log lines for two networks in turn", g_lines - lines);
    for (uint64_t n = 60; n < 70; n++) { c = a; c.net = n; one(&c, -1); } CHECK(g_images <= 8, "%d images for ten networks", g_images);
    g_now += 6000000000; one(&a, -1); CHECK(g_images == 2, "%d images once the other networks are idle", g_images);
    vka_dlss_net_gone(1); CHECK(g_images == 0, "%d images at the end", g_images);
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    vulkan(); g_in = tex_new(IW, IH, F_COLOR); g_mv = tex_new(IW, IH, F_MOTION); g_out = tex_new(OW, OH, F_COLOR);
    scenes(argc > 1 ? argv[1] : NULL); histories();
    void vka_dlss_destroy(void); vka_dlss_destroy();
    printf(bad ? "%d failed\n" : "ok\n", bad);
    return bad != 0;
}
