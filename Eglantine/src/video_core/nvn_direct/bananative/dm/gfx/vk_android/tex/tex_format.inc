// tex_format.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// Formats: which Vulkan format, swizzle and texel conversion an NVN texture format gets, and what an ASTC texture is decoded to.
// Owns: the format table; the block views of ASTC images and their queue (BV); vka_barrier_at and vka_img_barrier; the copies
//   gathered into one command (cp_*); the counters of the new-texture path (NT_*, nt_*).
// Lock: none for the table (constant). BV.mu for the queue of block views; the images themselves under g_tmu (tex_table.inc).
// Threads: any for vka_fmt_of (the replay, the recording workers, the shader-ahead workers). vk-bview, started here, makes views;
//   the replay, or the host at its flush, makes those it did not reach (bv_help) and waits for the rest (bv_drain).
// Entry points: vka_fmt_of, vka_barrier_at (vka_barrier), vka_img_barrier, astc_views_ahead, astc_view_slot, bviews_drop.
// Take care: DM_VK_ASTC_HOST is written by the host (vk_nvn_direct_astc.cpp) and says what it can do; the bits must agree.

// ---------- Formats ----------
typedef struct { VkFormat vk; uint8_t kind, srgb; } fmt_ent;
static fmt_ent fmt_ent_of(int f) {
#define C(v) (fmt_ent){VK_FORMAT_##v, 0, 0}
#define U(v) (fmt_ent){VK_FORMAT_##v, 1, 0}
#define S(v) (fmt_ent){VK_FORMAT_##v, 2, 0}
#define SRGB(v) (fmt_ent){VK_FORMAT_##v, 0, 1}
    if (f >= 0x79 && f <= 0x86) return (fmt_ent){(VkFormat)(VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * (f - 0x79)), 0, 0};   // the 14 ASTC block sizes are in the same order in both enums
    if (f >= 0x87 && f <= 0x94) return (fmt_ent){(VkFormat)(VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * (f - 0x87)), 0, 1};
    switch (f) {
    case 0x01: case 0x51: case 0x52: return f == 0x01 ? C(R8_UNORM) : f == 0x51 ? U(R8_UINT) : S(R8_SINT);
    case 0x02: return C(R8_SNORM); case 0x03: return U(R8_UINT); case 0x04: return S(R8_SINT);
    case 0x05: return C(R16_SFLOAT); case 0x06: return C(R16_UNORM); case 0x07: return C(R16_SNORM); case 0x08: case 0x53: return U(R16_UINT); case 0x09: case 0x54: return S(R16_SINT);
    case 0x0A: return C(R32_SFLOAT); case 0x0B: case 0x55: return U(R32_UINT); case 0x0C: case 0x56: return S(R32_SINT);
    case 0x0D: return C(R8G8_UNORM); case 0x0E: return C(R8G8_SNORM); case 0x0F: case 0x57: return U(R8G8_UINT); case 0x10: case 0x58: return S(R8G8_SINT);
    case 0x11: return C(R16G16_SFLOAT); case 0x12: return C(R16G16_UNORM); case 0x13: return C(R16G16_SNORM); case 0x14: case 0x59: return U(R16G16_UINT); case 0x15: case 0x5A: return S(R16G16_SINT);
    case 0x16: return C(R32G32_SFLOAT); case 0x17: case 0x5B: return U(R32G32_UINT); case 0x18: case 0x5C: return S(R32G32_SINT);
    case 0x22: return C(R32G32B32_SFLOAT); case 0x23: case 0x61: return U(R32G32B32_UINT); case 0x24: case 0x62: return S(R32G32B32_SINT);
    case 0x25: case 0x6D: return C(R8G8B8A8_UNORM); case 0x26: case 0x6E: return C(R8G8B8A8_SNORM); case 0x27: case 0x6F: case 0x63: return U(R8G8B8A8_UINT); case 0x28: case 0x70: case 0x64: return S(R8G8B8A8_SINT);
    case 0x29: case 0x71: return C(R16G16B16A16_SFLOAT); case 0x2A: case 0x72: return C(R16G16B16A16_UNORM); case 0x2B: case 0x73: return C(R16G16B16A16_SNORM);
    case 0x2C: case 0x74: case 0x65: return U(R16G16B16A16_UINT); case 0x2D: case 0x75: case 0x66: return S(R16G16B16A16_SINT);
    case 0x2E: case 0x76: return C(R32G32B32A32_SFLOAT); case 0x2F: case 0x77: case 0x67: return U(R32G32B32A32_UINT); case 0x30: case 0x78: case 0x68: return S(R32G32B32A32_SINT);
    case 0x31: return (fmt_ent){VK_FORMAT_S8_UINT, 4, 0};
    case 0x32: return (fmt_ent){VK_FORMAT_D16_UNORM, 3, 0};
    case 0x33: return (fmt_ent){VK_FORMAT_X8_D24_UNORM_PACK32, 3, 0};
    case 0x34: return (fmt_ent){VK_FORMAT_D32_SFLOAT, 3, 0};
    case 0x35: return (fmt_ent){VK_FORMAT_D24_UNORM_S8_UINT, 5, 0};
    case 0x36: return (fmt_ent){VK_FORMAT_D32_SFLOAT_S8_UINT, 5, 0};
    case 0x37: case 0x38: return SRGB(R8G8B8A8_UNORM);
    case 0x39: return C(A4B4G4R4_UNORM_PACK16);   // Maxwell's packed formats start with R in the low bits
    case 0x3A: case 0x3B: return C(A1B5G5R5_UNORM_PACK16);
    case 0x3C: return C(B5G6R5_UNORM_PACK16); case 0x95: return C(R5G6B5_UNORM_PACK16);
    case 0x3D: return C(A2B10G10R10_UNORM_PACK32); case 0x3E: case 0x6B: return U(A2B10G10R10_UINT_PACK32); case 0x69: return C(A2B10G10R10_SNORM_PACK32); case 0x6A: case 0x6C: return S(A2B10G10R10_SINT_PACK32);
    case 0x3F: return C(B10G11R11_UFLOAT_PACK32); case 0x40: return C(E5B9G9R9_UFLOAT_PACK32);
    case 0x41: return C(BC1_RGB_UNORM_BLOCK); case 0x42: return C(BC1_RGBA_UNORM_BLOCK); case 0x43: return C(BC2_UNORM_BLOCK); case 0x44: return C(BC3_UNORM_BLOCK);
    case 0x45: return SRGB(BC1_RGB_UNORM_BLOCK); case 0x46: return SRGB(BC1_RGBA_UNORM_BLOCK); case 0x47: return SRGB(BC2_UNORM_BLOCK); case 0x48: return SRGB(BC3_UNORM_BLOCK);
    case 0x49: return C(BC4_UNORM_BLOCK); case 0x4A: return C(BC4_SNORM_BLOCK); case 0x4B: return C(BC5_UNORM_BLOCK); case 0x4C: return C(BC5_SNORM_BLOCK);
    case 0x4D: return C(BC7_UNORM_BLOCK); case 0x4E: return SRGB(BC7_UNORM_BLOCK); case 0x4F: return C(BC6H_SFLOAT_BLOCK); case 0x50: return C(BC6H_UFLOAT_BLOCK);
    case 0x99: case 0x9A: return C(B8G8R8A8_UNORM); case 0x9B: case 0x9C: return SRGB(B8G8R8A8_UNORM);
    }
#undef C
#undef U
#undef S
#undef SRGB
    return (fmt_ent){VK_FORMAT_UNDEFINED, 0, 0};
}
static VkFormat srgb_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB; case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return VK_FORMAT_BC1_RGB_SRGB_BLOCK; case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK; case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK; case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK;
    default: return f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK ? (VkFormat)(f + 1) : f;
    }
}
static VkFormatFeatureFlags feats(VkFormat f) {
    static struct { VkFormat f; VkFormatFeatureFlags ff; } cache[128]; static int n; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    for (int i = 0; i < n; i++) if (cache[i].f == f) { VkFormatFeatureFlags ff = cache[i].ff; pthread_mutex_unlock(&mu); return ff; }
    VkFormatProperties p; vk.vkGetPhysicalDeviceFormatProperties(V.pd, f, &p);
    if (n < 128) cache[n++].f = f, cache[n - 1].ff = p.optimalTilingFeatures;
    pthread_mutex_unlock(&mu);
    return p.optimalTilingFeatures;
}
// EglantinePS5: the texel conversions of a texture stored in a wider format than its own (vka_fmt.fx, fmt_of_slow: a digging game's RGB32F and A2B10G10R10 SNORM
// textures on the PS5's RADV, which has no image of either). Rows of linear texels, after the deswizzle or the row copy, so block-linear and pitch-linear storage take
// the same path; never called for another format (each caller tests fx first).
// FX_RGB32F: three floats a texel → four, alpha 1.0. FX_A2BGR10S: R in the low 10 bits, G, B, then 2 bits of alpha (Maxwell's packed order, fmt_ent_of), each a
// two's-complement SNORM field → four 16-bit SNORM values: v / 511 (alpha: v / 1) clamped to -1, so -512 (alpha: -2) is -1.0 as Vulkan defines SNORM
enum { FX_RGB32F = 1, FX_A2BGR10S = 2 };
static inline uint32_t fx_gbpb(int fx) { return fx == FX_RGB32F ? 12 : 4; }   // the texture's own bytes a texel (the image's: vka_fmt.bpb)
static inline int16_t fx_s10(uint32_t u) { int v = (int)(u & 0x3FF); if (v & 0x200) v -= 0x400; if (v < -511) v = -511; return (int16_t)((v * 32767 + (v < 0 ? -255 : 255)) / 511); }   // (rounded to nearest)
static inline int16_t fx_s2(uint32_t u) { return (u & 3) == 0 ? 0 : (u & 3) == 1 ? 32767 : -32767; }   // 0, 1, -2, -1 → 0, 1.0, -1.0, -1.0
static inline uint32_t fx_p10(int s) { if (s < -32767) s = -32767; return (uint32_t)((s * 511 + (s < 0 ? -16383 : 16383)) / 32767) & 0x3FF; }
static inline uint32_t fx_p2(int s) { return s >= 16384 ? 1u : s <= -16384 ? 3u : 0u; }
// The texture's texels → the image's: rows of bx texels, src rows spitch bytes apart, dst rows dpitch. Each row from its last texel down, so a row may be widened in
// place (dst == src with one pitch: an image-pitch row that holds the texture's texels at its start, as the deswizzle leaves it)
static void fx_rows(int fx, uint8_t *dst, size_t dpitch, const uint8_t *src, size_t spitch, uint32_t bx, size_t rows) {
    for (size_t y = 0; y < rows; y++) {
        uint8_t *d = dst + y * dpitch; const uint8_t *s = src + y * spitch;
        if (fx == FX_RGB32F) for (size_t x = bx; x-- > 0;) { uint32_t v[4]; memcpy(v, s + 12 * x, 12); v[3] = 0x3F800000u; memcpy(d + 16 * x, v, 16); }
        else for (size_t x = bx; x-- > 0;) { uint32_t u; memcpy(&u, s + 4 * x, 4); const int16_t v[4] = {fx_s10(u), fx_s10(u >> 10), fx_s10(u >> 20), fx_s2(u >> 30)}; memcpy(d + 8 * x, v, 8); }
    }
}
// The image's texels → the texture's (a read-back into guest memory: read_texels_gpu): alpha dropped, or the four SNORM values packed again (the inverse of fx_rows)
static void fx_pack_rows(int fx, uint8_t *dst, size_t dpitch, const uint8_t *src, size_t spitch, uint32_t bx, size_t rows) {
    for (size_t y = 0; y < rows; y++) {
        uint8_t *d = dst + y * dpitch; const uint8_t *s = src + y * spitch;
        if (fx == FX_RGB32F) for (size_t x = 0; x < bx; x++) memcpy(d + 12 * x, s + 16 * x, 12);
        else for (size_t x = 0; x < bx; x++) { int16_t v[4]; memcpy(v, s + 8 * x, 8); const uint32_t u = fx_p10(v[0]) | fx_p10(v[1]) << 10 | fx_p10(v[2]) << 20 | fx_p2(v[3]) << 30; memcpy(d + 4 * x, &u, 4); }
    }
}
// A sampled view of an RGB32F texture's RGBA32F image reads alpha as 1 whatever the image holds (an image the GPU cleared or rendered holds what was written there,
// where the texture's own format has no alpha to hold): every component the game's swizzle takes from alpha is ONE
static void fx_swizzle(VkComponentMapping *m) {
    if (m->a == VK_COMPONENT_SWIZZLE_IDENTITY || m->a == VK_COMPONENT_SWIZZLE_A) m->a = VK_COMPONENT_SWIZZLE_ONE;
    if (m->r == VK_COMPONENT_SWIZZLE_A) m->r = VK_COMPONENT_SWIZZLE_ONE;
    if (m->g == VK_COMPONENT_SWIZZLE_A) m->g = VK_COMPONENT_SWIZZLE_ONE;
    if (m->b == VK_COMPONENT_SWIZZLE_A) m->b = VK_COMPONENT_SWIZZLE_ONE;
}
static int fmt_of_slow(int nf, vka_fmt *o);
// By NVN format, answered once (the draws ask for every target and texture view: ~3% of the replay thread in format lookups and the feature cache's lock)
int vka_fmt_of(int nf, vka_fmt *o) {
    static _Atomic uint8_t st[512]; static vka_fmt memo[512];   // st: 0 unknown, 1 has a format (memo), 2 none
    if (nf >= 0 && nf < 512) {
        int k = atomic_load_explicit(&st[nf], memory_order_acquire);
        if (k == 1) { *o = memo[nf]; return 1; }
        if (k == 2) return 0;
        vka_fmt f; int ok = fmt_of_slow(nf, &f);
        if (ok) { memo[nf] = f; *o = f; }
        atomic_store_explicit(&st[nf], ok ? 1 : 2, memory_order_release);
        return ok;
    }
    return fmt_of_slow(nf, o);
}
static int fmt_of_slow(int nf, vka_fmt *o) {
    fmt_ent e = fmt_ent_of(nf); int bw, bh, bpb = nvn_fmt_bpb(nf, &bw, &bh);
    if (e.vk == VK_FORMAT_D24_UNORM_S8_UINT && !(feats(e.vk) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) e.vk = VK_FORMAT_D32_SFLOAT_S8_UINT;
    if (e.vk == VK_FORMAT_X8_D24_UNORM_PACK32 && !(feats(e.vk) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) e.vk = VK_FORMAT_D32_SFLOAT;
    // ASTC on a device without it (desktop GPUs): a BC3 image (sRGB views for the sRGB formats) that uploads decode into on the GPU when the host supplies the decoder
    // (Lichii: astc_gpu_level), else transcode into on the CPU when the host supplies the transcoder
    if (e.vk >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && e.vk <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK && bpb && (vka_astc_gpu_on() || vka_astc_transcode) && !(feats(e.vk) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        static _Atomic int once; if (!atomic_exchange(&once, 1)) VLOG("ASTC textures: no ASTC on this device, %s", vka_astc_gpu_on() ? "decoded and re-compressed to BC3 on the GPU at upload (the host's decoder)" : "transcoded to BC3 on the CPU at upload (vka_astc_transcode)");
        *o = (vka_fmt){VK_FORMAT_BC3_UNORM_BLOCK, e.srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK, 0, e.srgb, 16, 4, 4, (uint8_t)bw, (uint8_t)bh};
        return 1;
    }
    // EglantinePS5: RGB32F (0x22) and A2B10G10R10 SNORM (0x69) on a device with no image of them (the PS5's RADV: neither transfer nor sampled support, so a digging game's
    // textures of both were dropped below, "NVN format 0x22 / 0x69 has no Vulkan format on this device": missing graphics): an RGBA32F / RGBA16 SNORM image
    // (vka_fmt.fx, bpb the image's 16 / 8 bytes), its texels converted where guest bytes become image bytes (fx_rows) and back (fx_pack_rows). Only when the device
    // lacks the texture's own format and samples the wider one: every other device and format as before
    uint8_t fx = 0;
    if ((e.vk == VK_FORMAT_R32G32B32_SFLOAT || e.vk == VK_FORMAT_A2B10G10R10_SNORM_PACK32) && bpb && !(feats(e.vk) & (VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))) {
        const int k = e.vk == VK_FORMAT_R32G32B32_SFLOAT ? FX_RGB32F : FX_A2BGR10S; const VkFormat sub = k == FX_RGB32F ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R16G16B16A16_SNORM;
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((feats(sub) & need) == need) {
            VLOG("NVN format %#x: no VkFormat %d image on this device: stored as VkFormat %d (%d bytes a texel for the texture's %d), converted on the CPU at upload and read-back", nf, e.vk, sub, k == FX_RGB32F ? 16 : 8, bpb);
            fx = (uint8_t)k; e.vk = sub; bpb = k == FX_RGB32F ? 16 : 8;
        }
    }
    if (e.vk == VK_FORMAT_UNDEFINED || !bpb || !(feats(e.vk) & (VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))) {
        static uint64_t logged[4]; unsigned b = (unsigned)nf & 255;
        if (!(__atomic_fetch_or(&logged[b >> 6], 1ull << (b & 63), __ATOMIC_RELAXED) >> (b & 63) & 1)) VRED("NVN format %#x has no Vulkan format on this device (VkFormat %d)", nf, e.vk);
        return 0;
    }
    *o = (vka_fmt){e.vk, e.srgb ? srgb_twin(e.vk) : e.vk, e.kind, e.srgb, (uint8_t)bpb, (uint8_t)bw, (uint8_t)bh, .fx = fx};
    return 1;
}
static VkImageAspectFlags aspect_of(int kind) { return kind == 3 ? VK_IMAGE_ASPECT_DEPTH_BIT : kind == 4 ? VK_IMAGE_ASPECT_STENCIL_BIT : kind == 5 ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }
static int compressed(const vka_fmt *f) { return f->bw > 1 || f->bh > 1; }
// EglantinePS5: the BC format the image of an ASTC texture takes on a device without ASTC, its "target" (the image's VkFormat says which: ak_of; the host's encoders take
// the value as nvn_direct_astc_level.bc3, vk_nvn_direct_astc.h). DM_VK_ASTC_TARGET=bc3: BC3, or BC1 when the texture's storage scans opaque (astc_bc1), as
// before. DM_VK_ASTC_TARGET=bc7 (the default since pgo-use130): BC7 (the host's bc7_encoder.comp: modes 6 and 5 only, a fixed cost a block, the same 16 bytes a block as BC3 and about 5 dB closer to the
// ASTC texels), opaque textures too, which take BC1 only while the device heap is tight (g_shrink_on) or as sparse arrays and their copy groups (astc_bc1). A switch read
// when an image is made: an image keeps the format it was made with (astc_reformat makes it again for a texture copy with one of another format).
// DM_VK_ASTC_BC7_BURST=0 (the default): no BC7 inside a burst, a frame that already decoded more than DM_VK_ASTC_BC7_BURST_MIB (live, default 8) MiB of ASTC blocks; the
// images made in the rest of that frame take the BC3 target's formats, so BC7's encoder never adds to a frame that is already late. =1: BC7 there too.
enum { AK_BC1, AK_BC3, AK_BC7, AK_BC4, AK_BC5 };
static int ak_of(VkFormat v) { return v == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? AK_BC1 : v == VK_FORMAT_BC7_UNORM_BLOCK ? AK_BC7 : v == VK_FORMAT_BC4_UNORM_BLOCK ? AK_BC4 : v == VK_FORMAT_BC5_UNORM_BLOCK ? AK_BC5 : AK_BC3; }
static void ak_fmt(vka_fmt *f, int k) {
    static const VkFormat u[5] = {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC5_UNORM_BLOCK};
    static const VkFormat g[5] = {VK_FORMAT_BC1_RGBA_SRGB_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC5_UNORM_BLOCK};
    f->vk = u[k]; f->view = f->srgb ? g[k] : u[k]; f->bpb = k == AK_BC1 || k == AK_BC4 ? 8 : 16;
}
static const char *ak_name(int k) { static const char *const n[5] = {"BC1", "BC3", "BC7", "BC4", "BC5"}; return n[k]; }
static int ak_wide(int k) { return k == AK_BC3 || k == AK_BC7; }   // (every channel kept)
static int astc_host(void) { return VKA_ENV("DM_VK_ASTC_HOST", 0); }   // what the host records (set by vk_nvn_direct_astc.cpp): bit 0 BC7 / BC4 / BC5, bit 1 not used, bit 2 the BC7 transcoder
static int astc_t7(void) {   // DM_VK_ASTC_TARGET=bc7 (the default; bc3: BC3 / BC1), and the host and the device take it
    char b[16]; if ((vka_env_str("DM_VK_ASTC_TARGET", b, sizeof b) && strcmp(b, "bc7") && strcmp(b, "BC7")) || !(astc_host() & 1)) return 0;
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const int ok = (feats(VK_FORMAT_BC7_UNORM_BLOCK) & need) == need && (feats(VK_FORMAT_BC7_SRGB_BLOCK) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    static _Atomic int once; if (!atomic_exchange(&once, 1)) VLOG("ASTC textures: DM_VK_ASTC_TARGET=bc7: %s", ok ? "new images are BC7 (BC1 for opaque ones only while the heap is tight)" : "no BC7 on this device: BC3 / BC1");
    return ok;
}
// EglantinePS5 (DM_VK_ASTC_BC45=1, default 0): an ASTC texture whose blocks all decode to a grey (R = G = B) takes BC4 when its storage also scans opaque, else BC5
// (luminance in red, alpha in green), and its sampled views read them back as (R, R, R, 1) or (R, R, R, G) under the game's own swizzle (view_of): the one or two
// channels each get BC3's 8-level alpha coding to themselves, at BC1's or BC3's size: about 6.5 dB over BC1 or BC3 on such textures. Under DM_VK_ASTC_TARGET=bc7 only
// BC4 (half of BC7's bytes, about 5 dB under it): a grey texture with alpha is as close in BC7 as in BC5 and stays BC7. Not for sRGB formats (BC4 and BC5 have no
// sRGB decode).
// The scan, 1 = every block of the n bytes is such a block: its colour endpoint mode is luminance or luminance + alpha (0, 1, 4, 5) in every partition, with a
// second weight plane only on alpha; a void-extent block with R = G = B; or a block the decoder rejects (it decodes to zeros). The block mode's weight grid and range
// are read only to find what lies below the weight bits: the partitions' own modes when they differ, then the second plane's component
static int astc_luma(const uint8_t *p, size_t n) {
    for (size_t o = 0; o + 16 <= n; o += 16) {
        uint64_t lo, hi; memcpy(&lo, p + o, 8); memcpy(&hi, p + o + 8, 8);
        const uint32_t m = (uint32_t)lo & 0x7FF;
        if ((m & 0x1FF) == 0x1FC) {   // void extent: R, G, B, A of 16 bits (bit 9: HDR)
            if ((m & 0x200) || (uint16_t)hi != (uint16_t)(hi >> 16) || (uint16_t)hi != (uint16_t)(hi >> 32)) return 0;
            continue;
        }
        if (!(m & 0xF)) continue;   // (reserved: rejected)
        uint32_t r, a = m >> 5 & 3, b, w, h, dual = m >> 10 & 1, prec = m >> 9 & 1;
        if (m & 3) {
            r = (m & 3) << 1 | (m >> 4 & 1); b = m >> 7 & 3;
            switch (m >> 2 & 3) {
            case 0: w = b + 4; h = a + 2; break;
            case 1: w = b + 8; h = a + 2; break;
            case 2: w = a + 2; h = b + 8; break;
            default: if (b & 2) { w = (b & 1) + 2; h = a + 2; } else { w = a + 2; h = (b & 1) + 6; } break;
            }
        } else {
            r = (m >> 2 & 3) << 1 | (m >> 4 & 1); b = m >> 9 & 3;
            switch (m >> 7 & 3) {
            case 0: w = 12; h = a + 2; break;
            case 1: w = a + 2; h = 12; break;
            case 2: w = a + 6; h = b + 6; dual = 0; prec = 0; break;
            default: if (a == 0) { w = 6; h = 10; } else if (a == 1) { w = 10; h = 6; } else continue; break;   // (else reserved: rejected)
            }
        }
        if (r < 2) continue;   // (reserved: rejected)
        // the weights' bits: bits, trits and quints a weight by range (r - 2, then the high-precision ranges)
        static const uint8_t wb[12] = {1, 0, 2, 0, 1, 3, 1, 2, 4, 2, 3, 5}, wt[12] = {0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0}, wq[12] = {0, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0};
        const uint32_t q = r - 2 + 6 * prec, nw = w * h * (dual ? 2 : 1), bits = nw * wb[q] + (wt[q] ? (nw * 8 + 4) / 5 : 0) + (wq[q] ? (nw * 7 + 2) / 3 : 0);
        const uint32_t parts = (uint32_t)(lo >> 11 & 3) + 1;
        if (nw > 64 || bits < 24 || bits > 96 || (dual && parts == 4)) continue;   // (rejected)
#define ASTC_BITS(at, n) ((uint32_t)((at) >= 64 ? hi >> ((at) - 64) : (at) ? lo >> (at) | hi << (64 - (at)) : lo) & ((1u << (n)) - 1))
        uint32_t below = 128 - bits;   // (the first bit of the weights)
        if (parts == 1) { const uint32_t cem = (uint32_t)(lo >> 13) & 15; if (cem != 0 && cem != 1 && cem != 4 && cem != 5) return 0; }
        else {
            const uint32_t c = (uint32_t)(lo >> 23) & 63;
            if (!(c & 3)) { const uint32_t cem = c >> 2; if (cem != 0 && cem != 1 && cem != 4 && cem != 5) return 0; }
            else {   // a class (c & 3) - 1 or the next for each partition, then two bits of mode each: the field's other four bits, then 3 * parts - 4 bits below the weights
                const uint32_t extra = parts * 3 - 4; below -= extra;
                const uint32_t all = ASTC_BITS(below, extra) << 4 | c >> 2;
                for (uint32_t i = 0; i < parts; i++) {
                    const uint32_t cem = 4 * ((c & 3) - 1 + (all >> i & 1)) + (all >> (parts + 2 * i) & 3);
                    if (cem != 0 && cem != 1 && cem != 4 && cem != 5) return 0;
                }
            }
        }
        if (dual && ASTC_BITS(below - 2, 2) != 3) return 0;   // the second plane's component, the two bits below those
#undef ASTC_BITS
    }
    return 1;
}
static int astc_bc45(void) {   // DM_VK_ASTC_BC45=1, and the host and the device take them
    if (!VKA_ENV("DM_VK_ASTC_BC45", 0) || !(astc_host() & 1)) return 0;
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    return (feats(VK_FORMAT_BC4_UNORM_BLOCK) & need) == need && (feats(VK_FORMAT_BC5_UNORM_BLOCK) & need) == need;
}
// A BC4 or BC5 image's sampled view under the game's swizzle m: the texel the ASTC decode gives, (L, L, L, 1) or (L, L, L, A), from red (and green)
static void ak_swizzle(VkComponentMapping *m, int k) {
    VkComponentSwizzle *c[4] = {&m->r, &m->g, &m->b, &m->a};
    static const VkComponentSwizzle own[4] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    for (int i = 0; i < 4; i++) {
        VkComponentSwizzle x = *c[i] == VK_COMPONENT_SWIZZLE_IDENTITY ? own[i] : *c[i];
        if (x == VK_COMPONENT_SWIZZLE_R || x == VK_COMPONENT_SWIZZLE_G || x == VK_COMPONENT_SWIZZLE_B) x = VK_COMPONENT_SWIZZLE_R;
        else if (x == VK_COMPONENT_SWIZZLE_A) x = k == AK_BC5 ? VK_COMPONENT_SWIZZLE_G : VK_COMPONENT_SWIZZLE_ONE;
        *c[i] = x;
    }
}
// EglantinePS5, block views: an image of an ASTC texture made so that a level and layer of it can be viewed with one texel a block
// (VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT: R32G32B32A32_UINT, or R32G32_UINT for BC4's 8 bytes; storage use through VK_IMAGE_CREATE_EXTENDED_USAGE_BIT).
// The views are made at a level's first decode and go with the image (img_destroy; bviews_drop where its image is swapped)
// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE, default 2; read when an image is made): the BC image of every ASTC texture (BC1 and BC3 too) is made for block views as above,
// and a small level's view goes to the host with the level (bit 10 of nvn_direct_astc_level.bc3): its batch's encoder writes the level's blocks through it straight into
// the image (vk_nvn_direct_astc.cpp FlushBatch), no copy from its BC buffer. =1: only levels whose size in blocks is the base level's halved as often as the level is
// deep (astc_block_exact: every level of a power-of-two texture; the view's size is then the level's on any driver); the others are copied as before. =2 (the default
// since the third burst round): every level. A view of an odd level's blocks then relies on the driver's size for it: RADV (radv_image_view_init) takes a one-level
// block-texel view's size from the level's own size in blocks, clamped to the base level's, and on GFX10 and later, where that is still short of the level, from
// addrlib's non-block-compressed view of the level (Addr2ComputeNonBlockCompressedView: a base address at the level, the level as level 0; one layer a view, as these
// are); lavapipe matches the copies byte for byte at =2 (scratchpad direct_tmp t2.sh, tex3_tmp). In the 2P course load's 598-texture frame =1 left 2,108 levels to
// 674 copy calls (1,501 regions) and a barrier before them in most flushes. 0: copied. Needs the host's direct encoders (DM_VK_ASTC_HOST bit 3)
static int astc_direct(void) {
    const int m = VKA_ENV("DM_VK_ASTC_DIRECT_WRITE", 2); if (m <= 0 || !(astc_host() & 8)) return 0;
    static _Atomic int once; if (!atomic_exchange(&once, 1)) {   // (what the device makes of such images, by target, logged once)
        static const VkFormat k[5] = {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC5_UNORM_BLOCK};
        char b[320]; size_t o = 0;
        for (int i = 0; i < 5 && o < sizeof b; i++) {
            VkImageFormatProperties p = {0};
            VkResult r = vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, k[i], VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT, &p);
            o += (size_t)snprintf(b + o, sizeof b - o, "%s%s %s", i ? ", " : "", ak_name(i), r ? "refused" : "yes");
            if (!r && o < sizeof b) o += (size_t)snprintf(b + o, sizeof b - o, " (%u levels, %u layers)", p.maxMipLevels, p.maxArrayLayers);
        }
        VLOG("ASTC textures: DM_VK_ASTC_DIRECT_WRITE=%d: small levels written by the host's encoder into their images (%s); block-texel images with storage views: %s",
             m, m >= 2 ? "every level" : "levels whose blocks halve with the base level's", b);
    }
    return m;
}
// Image level i's size in blocks is the base level's halved i times (the view's size on a driver that takes it from the base level as the hardware does: the same)
static int astc_block_exact(const vka_img *im, uint32_t i) {
    const uint32_t w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1, bw = (im->w + 3) / 4, bh = (im->h + 3) / 4;
    return (w + 3) / 4 == (bw >> i ? bw >> i : 1) && (h + 3) / 4 == (bh >> i ? bh >> i : 1);
}
static void bview_made(uint64_t t0);   // (EglantinePS5: below the burst line's steps)
// (EglantinePS5, DM_VK_ASTC_VIEW_ASYNC: each slot's byte after the views says its view was asked of vk-bview, bv_req)
static int bviews_alloc(vka_img *im) {
    if (im->bviews) return 1;
    const size_t n = (size_t)im->levels * im->layers;
    if (!(im->bviews = calloc(n, sizeof *im->bviews + 1))) return 0;
    im->nbviews = (uint32_t)n; return 1;
}
static uint8_t *bv_req(vka_img *im) { return (uint8_t *)(im->bviews + im->nbviews); }
static VkImageView astc_block_view(vka_img *im, uint32_t i, uint32_t ly) {
    if (!im->bfused || i >= im->levels || ly >= im->layers) return VK_NULL_HANDLE;
    if (!bviews_alloc(im)) return VK_NULL_HANDLE;
    VkImageView *v = &im->bviews[(size_t)i * im->layers + ly];
    if (!*v) {
        VkImageViewUsageCreateInfo vu = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_STORAGE_BIT};
        VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &vu, .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = im->f.bpb == 16 ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32_UINT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i, 1, ly, 1}};
        const uint64_t n0 = atomic_load_explicit(&vka_hitch_on, memory_order_relaxed) ? now_ns() : 0;   // (EglantinePS5: the burst line's block views, bview_made)
        const vka_ostep os = vka_o_begin(VKA_A_VIEW); VkResult r = vk.vkCreateImageView(V.dev, &ci, NULL, v); vka_o_end(VKA_A_VIEW, os);   // (EglantinePS5: the hitch line's "other" by part)
        bview_made(n0);
        if (r) { *v = VK_NULL_HANDLE; VRED_ONCE("ASTC texture serial %llu: no block view of level %u layer %u (%d): decoded in two passes", (unsigned long long)im->serial, i, ly, r); }
    }
    return *v;
}
// EglantinePS5 (DM_VK_ASTC_VIEW_ASYNC, live, default 1 since tex-par (was 0 since eaa964c9); 0: each made where its level is recorded, as before; DM_VK_ASTC_VIEW_WAIT_US,
// DM_VK_ASTC_VIEW_SPIN_US below): the block views of an ASTC texture's levels written straight into its image (DM_VK_ASTC_DIRECT_WRITE) made on a
// thread of their own, vk-bview. A burst's direct writes asked for a view each level and layer, made on the replay thread as its level was recorded (11,692
// vkCreateImageView in the 2P course load's 600-texture frame, 8.7 ms), though the host reads a level's view only where it encodes the batch's levels (FlushBatch,
// at the batch's end or when its slots are full). Now upload_astc_gpu asks vk-bview for all of a texture's views before its levels are recorded (astc_views_ahead:
// one wake a texture at most; the thread spins DM_VK_ASTC_VIEW_SPIN_US (100) for the next texture before it sleeps), and each level goes to the host with its view's
// slot (bit 11 of nvn_direct_astc_level.bc3 with bit 10; tile_context the slot, DM_VK_ASTC_HOST bit 4): the host takes the view from the slot at the flush, waiting
// at most DM_VK_ASTC_VIEW_WAIT_US (2000) for one not made yet; a slot still empty then (a view the driver refused, a thread that did not run) leaves the level to the
// copy, as a level without a view always was: the same blocks (the direct write's own test). The slots are the image's bviews, written once; every view queued is
// made before views or images go (bv_drain: img_destroy, bviews_drop). Without the thread, or a full queue, the view is made here as before.
// EglantinePS5 (DM_VK_ASTC_VIEW_HELP, live, default 1; 0: the host only waits, as before): on the console the boot frame's views waited on a vk-bview that got no CPU
// (~19 ms a view, the host's 2 ms waits a view: boot frames of 2.2-7.8 s), which turned the thread off by default. Now a job is claimed (head) before it is made
// and counted done after (done), and whoever needs the views takes the jobs not claimed yet and makes them on its own thread: the host before a flush that reads an
// empty slot (nvn_direct_astc_view_help, bv_help) and every drain. What vk-bview made ahead costs the replay nothing; what it did not reach costs what it cost
// before (a view where it is needed); only a view vk-bview is in the middle of making (at most one) can still be waited for, at most DM_VK_ASTC_VIEW_WAIT_US once,
// then copied. Counted in the burst line's block views: made on vk-bview, their time there, the drains' waits, made at the host's flushes; the host's takes and waits
typedef struct { VkImage img; VkFormat fmt; uint32_t level, layer; VkImageView *slot; } bv_job;
enum { BV_Q = 8192 };
static struct { pthread_mutex_t mu; pthread_cond_t cv, done_cv; bv_job q[BV_Q]; uint64_t head, tail, done; int sleeping, waiting; _Atomic int up; } BV = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};
// views made on vk-bview, their ns there, drains that waited, their ns; views made by the host's flushes' help (bv_help), their ns, the helps that made any
static _Atomic uint64_t g_bv_n[8];   // [7]: the CPU time of the helps (far under their wall time: this thread waited in there, or was preempted)
static int bv_async(const vka_img *im) { return im->bfused && (im->bmode & 2) && (astc_host() & 16) && VKA_ENV("DM_VK_ASTC_VIEW_ASYNC", 1); }
static void bv_make(const bv_job *j) {   // the view into its slot (none when the driver refuses: the level is copied)
    VkImageViewUsageCreateInfo vu = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_STORAGE_BIT};
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &vu, .image = j->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = j->fmt, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, j->level, 1, j->layer, 1}};
    VkImageView v = VK_NULL_HANDLE;
    if (vk.vkCreateImageView(V.dev, &ci, NULL, &v)) { v = VK_NULL_HANDLE; VRED_ONCE("an ASTC texture's block view of level %u layer %u not made ahead: the level is copied", j->level, j->layer); }
    __atomic_store_n((uint64_t *)(void *)j->slot, (uint64_t)(uintptr_t)v, __ATOMIC_RELEASE);   // (the host reads it at its flush, vk_nvn_direct_astc.cpp)
}
static void bv_done_locked(void) { BV.done++; if (BV.waiting) pthread_cond_broadcast(&BV.done_cv); }   // (BV.mu held) a claimed job's view is in its slot
// (BV.mu held, and held again on return) every job not claimed yet made on this thread; the count
static uint64_t bv_steal_locked(void) {
    uint64_t n = 0;
    while (BV.head < BV.tail) {
        const bv_job j = BV.q[BV.head % BV_Q]; BV.head++;
        pthread_mutex_unlock(&BV.mu);
        bv_make(&j); n++;
        pthread_mutex_lock(&BV.mu);
        bv_done_locked();
    }
    return n;
}
static void bv_wake(void) { pthread_mutex_lock(&BV.mu); pthread_cond_broadcast(&BV.cv); pthread_cond_broadcast(&BV.done_cv); pthread_mutex_unlock(&BV.mu); }   // (the shutdown: vka_thread)
static void *bv_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-bview");
    pthread_mutex_lock(&BV.mu);
    for (;;) {
        if (BV.head == BV.tail) {
            if (BV.waiting) pthread_cond_broadcast(&BV.done_cv);
            if (vka_leaving()) break;
            // (a burst's next texture comes within ~0.1-0.2 ms: spin first, so its views need no wake)
            const uint64_t until = now_ns() + (uint64_t)VKA_ENV("DM_VK_ASTC_VIEW_SPIN_US", 100) * 1000u, tail = BV.tail;
            pthread_mutex_unlock(&BV.mu);
            while (__atomic_load_n(&BV.tail, __ATOMIC_ACQUIRE) == tail && now_ns() < until && !vka_leaving())
                for (int k = 0; k < 64; k++) {
#if defined(__x86_64__)
                    __builtin_ia32_pause();
#elif defined(__aarch64__)
                    __asm__ volatile("yield");
#endif
                }
            pthread_mutex_lock(&BV.mu);
            if (BV.head == BV.tail) { BV.sleeping = 1; while (BV.head == BV.tail && !vka_leaving()) pthread_cond_wait(&BV.cv, &BV.mu); BV.sleeping = 0; }
            continue;
        }
        const bv_job j = BV.q[BV.head % BV_Q]; BV.head++;   // (claimed: no one else makes it)
        pthread_mutex_unlock(&BV.mu);
        const uint64_t t0 = now_ns(); bv_make(&j);
        atomic_fetch_add_explicit(&g_bv_n[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_bv_n[1], now_ns() - t0, memory_order_relaxed);
        pthread_mutex_lock(&BV.mu);
        bv_done_locked();   // (after its slot is written: bv_drain waits for done)
    }
    atomic_store(&BV.up, 0);   // (the game's images go with it; the next game's first view starts it again)
    pthread_mutex_unlock(&BV.mu);
    return NULL;
}
// Every view queued so far made, its slot written (before views or their images go): the jobs not claimed made here, then the one vk-bview is making waited for
static void bv_drain(void) {
    if (!atomic_load_explicit(&BV.up, memory_order_acquire)) return;
    pthread_mutex_lock(&BV.mu);
    if (BV.done != BV.tail) {
        const uint64_t t0 = now_ns(), want = BV.tail;
        if (VKA_ENV("DM_VK_ASTC_VIEW_HELP", 1)) bv_steal_locked();
        BV.waiting++;
        while (BV.done < want && BV.head < want && atomic_load(&BV.up) > 0) pthread_cond_wait(&BV.done_cv, &BV.mu);   // (DM_VK_ASTC_VIEW_HELP=0: vk-bview takes them)
        while (BV.head < want) { const bv_job j = BV.q[BV.head % BV_Q]; BV.head++; bv_make(&j); BV.done++; }   // (the thread left meanwhile: here)
        while (BV.done < want) pthread_cond_wait(&BV.done_cv, &BV.mu);   // (a claimed job always ends: vk-bview leaves only with none claimed)
        BV.waiting--;
        atomic_fetch_add_explicit(&g_bv_n[2], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_bv_n[3], now_ns() - t0, memory_order_relaxed);
    }
    pthread_mutex_unlock(&BV.mu);
}
// (nvn_direct_astc_view_help, nvn_direct.h: the host, before a flush that reads a slot still empty) the views vk-bview has not claimed made on this thread
static void bv_help(void) {
    if (!VKA_ENV("DM_VK_ASTC_VIEW_HELP", 1) || atomic_load_explicit(&BV.up, memory_order_acquire) <= 0) return;
    const uint64_t t0 = now_ns(), c0 = vka_sa_cpu_ns();
    pthread_mutex_lock(&BV.mu); const uint64_t n = bv_steal_locked(); pthread_mutex_unlock(&BV.mu);
    if (n) { atomic_fetch_add_explicit(&g_bv_n[4], n, memory_order_relaxed); atomic_fetch_add_explicit(&g_bv_n[5], now_ns() - t0, memory_order_relaxed);
             atomic_fetch_add_explicit(&g_bv_n[6], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_bv_n[7], vka_sa_cpu_ns() - c0, memory_order_relaxed); }
}
// Image levels [i0, i1) of every layer whose decode writes its blocks through a view (astc_gpu_level's dw) and has none asked for: their views queued for vk-bview
static void astc_views_ahead(vka_img *im, uint32_t i0, uint32_t i1) {
    if (!bv_async(im) || !bviews_alloc(im)) return;
    if (!atomic_load(&BV.up)) {
        static pthread_mutex_t smu = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&smu);
        if (!atomic_load(&BV.up)) { nvn_direct_astc_view_help = bv_help; atomic_store(&BV.up, vka_thread(bv_main, NULL, bv_wake) ? -1 : 1); }   // (DM_VK_ASTC_VIEW_HELP: the host's hook first)
        pthread_mutex_unlock(&smu);
    }
    if (atomic_load(&BV.up) < 0) return;
    uint8_t *req = bv_req(im); const VkFormat fmt = im->f.bpb == 16 ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32_UINT; int n = 0;
    pthread_mutex_lock(&BV.mu);
    for (uint32_t i = i0; i < i1 && i < im->levels; i++) {
        const uint32_t w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1;
        if (!(w <= 512 && h <= 512 && ((im->bmode & 4) || astc_block_exact(im, i)))) continue;   // (astc_gpu_level's dw)
        for (uint32_t ly = 0; ly < im->layers; ly++) {
            const size_t k = (size_t)i * im->layers + ly;
            if (req[k] || im->bviews[k] || BV.tail - BV.head >= BV_Q) continue;
            BV.q[BV.tail % BV_Q] = (bv_job){im->img, fmt, i, ly, &im->bviews[k]}; __atomic_store_n(&BV.tail, BV.tail + 1, __ATOMIC_RELEASE); req[k] = 1; n++;
        }
    }
    if (n && BV.sleeping) pthread_cond_signal(&BV.cv);
    pthread_mutex_unlock(&BV.mu);
}
// The slot of level i layer ly's view when it was asked of vk-bview (made or not yet), else NULL (made here, astc_block_view)
static const void *astc_view_slot(vka_img *im, uint32_t i, uint32_t ly) {
    if (!im->bviews || i >= im->levels || ly >= im->layers) return NULL;   // (not the live switch: a view asked for is taken from its slot even after it is turned off)
    const size_t k = (size_t)i * im->layers + ly;
    return bv_req(im)[k] ? (const void *)&im->bviews[k] : NULL;
}
// EglantinePS5 (DM_VK_ASTC_TRANSCODE=1, default 0; read at each level's decode): the BC7 levels of an ASTC texture of 4x4 or 8x8 blocks are asked of the host's transcoder
// (bit 9 of nvn_direct_astc_level.bc3; vk_nvn_direct_astc.cpp RecordTranscode, astc_decoder_texel.comp's ASTC_TRANSCODE variant): one dispatch with a thread a BC7 block,
// which reads its ASTC block's endpoints and the weights of its 16 texels once and writes the BC7 block, in the place of the decode to RGBA8 (a thread a texel, each reading
// the block's mode and endpoints again) and bc7_encoder.comp's encode. Blocks of one partition and one weight plane become mode 6 from the ASTC endpoints and weights
// themselves (about 0.3 dB closer to the ASTC texels than the encode), void extents and blocks of one colour that colour exactly, every other block the 16 bytes the two
// passes give. Other block sizes (a BC7 block there spans ASTC blocks), and other targets, go as before.
static int astc_tc(const vka_img *im) {
    return VKA_ENV("DM_VK_ASTC_TRANSCODE", 0) && (astc_host() & 4) && ak_of(im->f.vk) == AK_BC7 && im->f.astc_bw == im->f.astc_bh && (im->f.astc_bw == 4 || im->f.astc_bw == 8);
}
typedef struct { VkImageView *v; uint32_t n; } bviews_t;
static void bviews_destroy(void *arg) { bviews_t *b = arg; for (uint32_t i = 0; i < b->n; i++) if (b->v[i]) vk.vkDestroyImageView(V.dev, b->v[i], NULL); free(b->v); free(b); }
static void bviews_drop(vka_img *im) {   // its image is swapped: the old one's block views go when the GPU is done with them (as the old image does)
    if (!im->bviews) return;
    bv_drain();   // (EglantinePS5, DM_VK_ASTC_VIEW_ASYNC: none of them still being made)
    bviews_t *b = malloc(sizeof *b);
    if (b) { b->v = im->bviews; b->n = im->nbviews; vka_after(vka_fence_last() + !vka_worker_on(), bviews_destroy, b); }
    im->bviews = NULL; im->nbviews = 0;
}

uint64_t vka_n_bar, vka_n_bar_skip;   // full barriers recorded (vka_exec.c replay statistics); left out (DM_VK_BAR_DEDUP: right after another, vka_enc.c)
int vka_enc_bar_same(VkCommandBuffer cb); void vka_enc_bar_mark(VkCommandBuffer cb);
uint64_t vka_dlog_frame = ~0ull;   // DM_VK_DISPATCH_LOG=2 (vka_draw.c vka_dispatch): the frame being logged
void vka_barrier_at(VkCommandBuffer cb, const char *file, int line) {
    static int dedup = -1; if (dedup < 0) { const char *e = getenv("DM_VK_BAR_DEDUP"); dedup = !(e && *e == '0'); }
    uint64_t vka_frame(void);
    const int dlog = vka_dlog_frame != ~0ull && vka_dlog_frame == vka_frame();
    if (vka_enc_bar_deferred(cb)) vka_enc_bar_drop();   // (DM_VK_CS_OVERLAP: a dispatch's deferred barrier is this one)
    if (dedup && !vka_gp_active && vka_enc_bar_same(cb)) { vka_n_bar_skip++; if (dlog) VLOG("  full barrier at %s:%d left out (right after another)", file, line); return; }
    if (dlog) VLOG("  full barrier at %s:%d", file, line);
    vka_n_bar++;
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    if (dedup) vka_enc_bar_mark(cb);
    if (vka_gp_active) vka_gp_mark(cb, file, line);
}
void vka_img_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

// ---------- A burst of new textures, by step (EglantinePS5, measurement) ----------
// The hitch report's "new textures" line (vka_tex_burst_line, vka_perf.c): vka_tex_get's new-texture path cut into its steps, cumulative, on any recording thread, timed
// only while the report is on (vka_hitch_on). A racing game's 1P course load made 776 textures in one frame, 117 ms on that path (0.15 ms a texture): the report
// said images 12 ms and uploads 67 ms, and nothing of the rest. NT_FLT..NT_UNPNS: the memory service's faults on the thread inside the path (eden_guest_thread_faults,
// src/guest_memory_service.inc: a texture's storage the service packed is unpacked by the first read, through the backing too). EglantinePS5 (tex-par): NT_UPALL the
// uploads' own time (upload: the hitch line's "uploads"), NT_UPSET its storage lookup before the content (dm_guest_run, the page table), NT_ASTC the GPU ASTC uploads
// (upload_astc_gpu) whole, so the line shows what of them its named steps leave out
enum { NT_N, NT_ALL, NT_LOCK, NT_SCAN, NT_MODE, NT_CREATE, NT_FIRST, NT_BAR, NT_NBAR, NT_BARLEFT, NT_PROT, NT_GW, NT_DESW, NT_CP, NT_NCP, NT_NRG, NT_THROT,
       NT_FLT, NT_FLTNS, NT_UNP, NT_UNPNS, NT_BVIEW, NT_NBVIEW, NT_PREP, NT_UPALL, NT_UPSET, NT_ASTC,
       NT_FU, NT_FUNS, NT_FB, NT_FBNS, NT_PARK, NT_NPARK, NT_FSCAN, NT_FFIRST, NT_COUNT };   // (EglantinePS5: NT_BVIEW, NT_NBVIEW: block views made, astc_block_view; NT_PREP: DM_VK_TEX_PREP's groups, vka_tex_prep_ids)
static _Atomic uint64_t g_nt[NT_COUNT];   // (EglantinePS5: NT_FU, NT_FB: of the unpacks, those of one unit of a slot in units and those that lent the reader a block; NT_PARK, NT_NPARK: park_pass, listed IDs it looked at)
// EglantinePS5 (DM_VK_TEX_ASYNC, "Asynchronous first contents" above vka_tex_get): counts so far. TA_DEFER put off; their content recorded TA_IDLE in the replay thread's
// idle time, TA_FORCED at a frame start (waited DM_VK_TEX_ASYNC_MAX_FRAMES), TA_SYNC before a use that is not a sample, TA_OTHER by another whole upload (a re-upload);
// TA_GIVEN_UP: its storage could no longer be read (pool finalized, GPU-written: the zeros stay), TA_GONE: let go while it waited; TA_FRAMES the frames those that got their
// content waited; TA_IDLE_NS / TA_IDLE_N the idle uploads' time and slices; TA_PH_BINDS texture bindings that sampled a placeholder, TA_PH_DRAWS the draws and dispatches
// with one; TA_NOSCAN ASTC format scans left out (DM_VK_TEX_ASYNC_SCAN=0); TA_SYNC_MISS a use that is not a sample found no upload batch (the placeholder was read)
enum { TA_DEFER, TA_IDLE, TA_FORCED, TA_SYNC, TA_OTHER, TA_GIVEN_UP, TA_GONE, TA_FRAMES, TA_IDLE_NS, TA_IDLE_N, TA_PH_BINDS, TA_PH_DRAWS, TA_NOSCAN, TA_SYNC_MISS, TA_N };
static _Atomic uint64_t g_ta[TA_N];
static _Atomic uint64_t g_ta_maxw;   // the most frames one waited, since the burst line last read it
_Atomic int vka_tas_live;            // images whose first content waits (under g_tmu when it changes; read anywhere)
_Thread_local uint64_t vka_t_draw_seq;
static __thread int t_tas_noscan;    // vka_tex_get_'s texture is put off: astc_bc1 takes the wide target without scanning its storage
static __thread int t_tas_how = TA_OTHER;   // what records a waiting image's whole upload now (upload: tas_done)
static void tas_out(vka_img *im, int why);   // (below: out of the queue; unref_locked)
static void tas_done(vka_img *im);           // (below: its content recorded; upload)
static void tas_ph(void);                    // (below: a binding sampled a placeholder; the view lookups)
static _Atomic uint64_t g_warm[5];   // (DM_VK_TEX_WARM, below treg's prefetch) textures touched, bytes, passed over (queue full), faults on the warmer thread, their ns
void eden_guest_thread_faults(unsigned long long out[4]) __attribute__((weak));
void eden_guest_thread_fault_kinds(unsigned long long out[4]) __attribute__((weak));
static void flt_take(unsigned long long f[8]) { eden_guest_thread_faults(f); if (eden_guest_thread_fault_kinds) eden_guest_thread_fault_kinds(f + 4); }   // (caller: eden_guest_thread_faults is there)
// EglantinePS5 (src/guest_memory_service.inc, EDEN_SWAP_GPU_KEEP and EDEN_SWAP_PREFETCH): the memory service is told which slots of the
// guest's memory hold texture storage this renderer reads now and will read again (stamped: they go to the swap store after other
// slots), and which it is about to read (their swap-ins start on the service's prefetch threads, several at once, instead of one
// fault at a time on the reading thread). Both take the backing's addresses (dm_guest_run's), never wait and never fault.
void eden_guest_gpu_source(const void *host, size_t bytes) __attribute__((weak));
size_t eden_guest_prefetch(const void *host, size_t bytes) __attribute__((weak));
// DM_VK_GUEST_STAMP (live, default 1; 0: off): a texture's storage is stamped when an image's first content is read from it, when an image
// made from it is let go of, and when the look-ahead queues it. DM_VK_GUEST_PREFETCH (live, default 1; 0: off): the storage the look-ahead
// queues, and a new texture's storage past its first 2 MiB, is prefetched. Run by run through the backing (a page the guest has not mapped
// is skipped)
static void guest_note(const uint8_t *mem, uint64_t n, int stamp, int prefetch) {
    stamp = stamp && eden_guest_gpu_source && VKA_ENV("DM_VK_GUEST_STAMP", 1);
    prefetch = prefetch && eden_guest_prefetch && VKA_ENV("DM_VK_GUEST_PREFETCH", 1);
    if (!mem || !n || (!stamp && !prefetch)) return;
    for (uint64_t o = 0; o < n; ) {
        size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)mem + o, (size_t)(n - o), &len);
        if (!len) break;   // (not the guest's memory)
        if (b) { if (stamp) eden_guest_gpu_source(b, len); if (prefetch) (void)eden_guest_prefetch(b, len); }
        o += len;
    }
}
static uint64_t flt_ns(uint64_t on) { unsigned long long f[4] = {0}; if (on && eden_guest_thread_faults) eden_guest_thread_faults(f); return f[1]; }   // (EglantinePS5) this thread's time in the memory service's faults so far (NT_FSCAN, NT_FFIRST: of the format scans' and first contents' time)
static inline uint64_t nt_t0(void) { return atomic_load_explicit(&vka_hitch_on, memory_order_relaxed) ? now_ns() : 0; }   // 0: not timed (the end does nothing)
static inline void nt_end(int k, uint64_t t0) { if (t0) atomic_fetch_add_explicit(&g_nt[k], now_ns() - t0, memory_order_relaxed); }
static inline void nt_add(int k, uint64_t n) { atomic_fetch_add_explicit(&g_nt[k], n, memory_order_relaxed); }
static void flt_add(const unsigned long long f0[8]) {   // the calling thread's faults since f0 (flt_take)
    unsigned long long f1[8] = {0}; flt_take(f1);
    static const int k[8] = {NT_FLT, NT_FLTNS, NT_UNP, NT_UNPNS, NT_FU, NT_FUNS, NT_FB, NT_FBNS};
    for (int i = 0; i < 8; i++) nt_add(k[i], f1[i] - f0[i]);
}
static void bview_made(uint64_t t0) { nt_end(NT_BVIEW, t0); nt_add(NT_NBVIEW, 1); }   // (astc_block_view: a block view made, timed while the report is on)
// EglantinePS5 (DM_VK_UPLOAD_COPY_BATCH, live, default 1; 0: a call per piece, as before): an upload's pieces (levels and layers) that lie in one staging buffer go to the
// image in one vkCmdCopyBufferToImage with a region each. RADV's copy brackets every call with its meta state save and restore (radv_meta_begin / radv_meta_end: the
// pipeline, descriptors and 256 bytes of push constants bound again), so a texture of ten levels paid it ten times; the regions, each its own blit, are as before
static int copy_batch_on(void) { return VKA_ENV("DM_VK_UPLOAD_COPY_BATCH", 1) != 0; }
static void cp_record(VkCommandBuffer cb, VkBuffer b, VkImage img, uint32_t n, const VkBufferImageCopy *rg) {   // (timed and counted for the burst line)
    const uint64_t t0 = nt_t0();
    vk.vkCmdCopyBufferToImage(cb, b, img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    nt_end(NT_CP, t0); nt_add(NT_NCP, 1); nt_add(NT_NRG, n);
}
enum { CP_PEND = 64 };
typedef struct { VkBufferImageCopy rg[CP_PEND]; uint32_t n; VkBuffer b; VkImage img; uint64_t bytes; } cp_pend;   // copies not recorded yet, of one buffer into img (bytes: since the last batch point)
static void cp_flush(VkCommandBuffer cb, cp_pend *p) { if (p->n && cb) cp_record(cb, p->b, p->img, p->n, p->rg); p->n = 0; }

