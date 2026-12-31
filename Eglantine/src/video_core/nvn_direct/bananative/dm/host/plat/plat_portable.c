// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// Platform layer, the services whose implementation is plain C on every host but Apple's (Lichii: moved out of plat_android.c, unchanged, for plat_windows.c to share)
#include "../dm.h"

// Open addressing, keys never NULL; the callers hold their own lock (as with CFDictionary)
// EglantinePS5: live counts the keys; used counts the slots that ever held one since the table was last rebuilt (keys and removed keys' marks)
struct plat_ptrmap { const void **k; void **v; size_t cap, used, live; };
#define TOMB ((const void *)1)
static size_t ph(const void *k, size_t cap) { uint64_t x = (uint64_t)(uintptr_t)k; x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return (size_t)x & (cap - 1); }
plat_ptrmap_t *plat_ptrmap_create(void) {
    plat_ptrmap_t *m = calloc(1, sizeof *m); if (!m) return NULL;
    m->cap = 64; m->k = calloc(m->cap, sizeof *m->k); m->v = calloc(m->cap, sizeof *m->v);
    if (!m->k || !m->v) die("pointer map allocation failed");
    return m;
}
void *plat_ptrmap_get(plat_ptrmap_t *m, const void *k) {
    for (size_t i = ph(k, m->cap), n = 0; n < m->cap && m->k[i]; i = (i + 1) & (m->cap - 1), n++) if (m->k[i] == k) return m->v[i];
    return NULL;
}
// EglantinePS5: the table doubles only when keys fill half of it; filled by the marks of removed keys it is rebuilt at its size. It doubled every time: a table whose
// keys come and go (the programs' keys, hle_nvn.c g_pk: a racing game makes and finalizes programs all through a race) grew with every key it ever held
// (a table of 16,384 slots was made 1.5 h into soakheap2), and its lookups walked the marks
static void pm_grow(plat_ptrmap_t *m) {
    plat_ptrmap_t o = *m; if (o.live * 2 >= o.cap) m->cap *= 2; m->used = 0; m->live = 0;
    m->k = calloc(m->cap, sizeof *m->k); m->v = calloc(m->cap, sizeof *m->v);
    if (!m->k || !m->v) die("pointer map allocation failed");
    for (size_t i = 0; i < o.cap; i++) if (o.k[i] && o.k[i] != TOMB) plat_ptrmap_set(m, o.k[i], o.v[i]);
    free(o.k); free(o.v);
}
void plat_ptrmap_set(plat_ptrmap_t *m, const void *k, void *v) {
    if ((m->used + 1) * 4 > m->cap * 3) pm_grow(m);
    size_t i = ph(k, m->cap), tomb = SIZE_MAX;
    for (; m->k[i]; i = (i + 1) & (m->cap - 1)) {
        if (m->k[i] == k) { m->v[i] = v; return; }
        if (m->k[i] == TOMB && tomb == SIZE_MAX) tomb = i;
    }
    if (tomb != SIZE_MAX) i = tomb; else m->used++;
    m->k[i] = k; m->v[i] = v; m->live++;
}
void plat_ptrmap_remove(plat_ptrmap_t *m, const void *k) {
    for (size_t i = ph(k, m->cap), n = 0; n < m->cap && m->k[i]; i = (i + 1) & (m->cap - 1), n++) if (m->k[i] == k) { m->k[i] = TOMB; m->v[i] = NULL; m->live--; return; }
}
void plat_ptrmap_stat(plat_ptrmap_t *m, size_t *live, size_t *cap) { *live = m->live; *cap = m->cap; }

// ---- SHA-256 (FIPS 180-4) ----
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; unsigned nbuf; } sha_state;
_Static_assert(sizeof(sha_state) <= sizeof(plat_sha256_t), "plat_sha256_t holds the state");
static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))
static void sha_block(sha_state *s, const uint8_t *p) {
    uint32_t w[64], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3, s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10;
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i], t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
// EglantinePS5 (boot time, DM_SHA_NI, default 1; 0 = the C rounds only): the SHA-256 of every shader the game sets or puts in a code
// pool (its key: hle_nvn.c, nvn_recompile.c) ran in the C rounds above on the game's own thread: in a racing game's boot 7% of
// guest core 0's busy time while it was the boot's only busy core (bench-bs-1p). The PS5's Zen 2 has the SHA extensions: whole blocks
// go through them, several times faster. Checked once against the C rounds (and left off if they ever differ).
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
#include <cpuid.h>
#include <immintrin.h>
__attribute__((target("sha,sse4.1,ssse3"))) static void sha_blocks_ni(uint32_t h[8], const uint8_t *p, size_t blocks) {
    const __m128i swap = _mm_set_epi64x(0x0c0d0e0f08090a0bll, 0x0405060700010203ll);
    __m128i tmp = _mm_loadu_si128((const __m128i *)&h[0]), s1 = _mm_loadu_si128((const __m128i *)&h[4]);
    tmp = _mm_shuffle_epi32(tmp, 0xB1);        // CDAB
    s1 = _mm_shuffle_epi32(s1, 0x1B);          // EFGH
    __m128i s0 = _mm_alignr_epi8(tmp, s1, 8);  // ABEF
    s1 = _mm_blend_epi16(s1, tmp, 0xF0);       // CDGH
    for (; blocks; blocks--, p += 64) {
        const __m128i abef = s0, cdgh = s1;
        __m128i w[16];
        for (int i = 0; i < 16; i++) {
            if (i < 4) w[i] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(p + 16 * i)), swap);
            else w[i] = _mm_sha256msg2_epu32(_mm_add_epi32(_mm_sha256msg1_epu32(w[i - 4], w[i - 3]), _mm_alignr_epi8(w[i - 1], w[i - 2], 4)), w[i - 1]);
            __m128i m = _mm_add_epi32(w[i], _mm_loadu_si128((const __m128i *)&K[4 * i]));
            s1 = _mm_sha256rnds2_epu32(s1, s0, m);
            m = _mm_shuffle_epi32(m, 0x0E);
            s0 = _mm_sha256rnds2_epu32(s0, s1, m);
        }
        s0 = _mm_add_epi32(s0, abef); s1 = _mm_add_epi32(s1, cdgh);
    }
    tmp = _mm_shuffle_epi32(s0, 0x1B);         // FEBA
    s1 = _mm_shuffle_epi32(s1, 0xB1);          // DCHG
    s0 = _mm_blend_epi16(tmp, s1, 0xF0);       // DCBA
    s1 = _mm_alignr_epi8(s1, tmp, 8);          // HGFE
    _mm_storeu_si128((__m128i *)&h[0], s0); _mm_storeu_si128((__m128i *)&h[4], s1);
}
static int sha_ni_on(void) {
    static _Atomic int on = -1;
    int v = on;
    if (v >= 0) return v;
    const char *e = getenv("DM_SHA_NI");
    unsigned a = 0, b = 0, c = 0, d = 0, c1 = 0;
    v = !(e && e[0] == '0') && __get_cpuid(1, &a, &b, &c1, &d) && (c1 >> 19 & 1) && (c1 >> 9 & 1) && __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b >> 29 & 1);
    if (v) {   // the same state from both on a few blocks of varied bytes
        uint8_t blk[64 * 3]; for (int i = 0; i < (int)sizeof blk; i++) blk[i] = (uint8_t)(i * 167 + 13);
        uint32_t x[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}, y[8];
        sha_state ref; memcpy(ref.h, x, sizeof x); memcpy(y, x, sizeof x);
        for (int i = 0; i < 3; i++) sha_block(&ref, blk + 64 * i);
        sha_blocks_ni(y, blk, 3);
        v = !memcmp(ref.h, y, sizeof y);
    }
    on = v;
    return v;
}
static void sha_blocks(sha_state *s, const uint8_t *p, size_t blocks) {
    if (blocks && sha_ni_on()) { sha_blocks_ni(s->h, p, blocks); return; }
    for (; blocks; blocks--, p += 64) sha_block(s, p);
}
#else
static void sha_blocks(sha_state *s, const uint8_t *p, size_t blocks) { for (; blocks; blocks--, p += 64) sha_block(s, p); }
#endif
void plat_sha256_init(plat_sha256_t *c) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    sha_state *s = (sha_state *)c; memcpy(s->h, iv, sizeof iv); s->len = 0; s->nbuf = 0;
}
void plat_sha256_update(plat_sha256_t *c, const void *data, size_t n) {
    sha_state *s = (sha_state *)c; const uint8_t *p = data; s->len += n;
    if (s->nbuf) { size_t k = 64 - s->nbuf < n ? 64 - s->nbuf : n; memcpy(s->buf + s->nbuf, p, k); s->nbuf += (unsigned)k; p += k; n -= k; if (s->nbuf == 64) { sha_blocks(s, s->buf, 1); s->nbuf = 0; } }
    if (n >= 64) { const size_t blocks = n / 64; sha_blocks(s, p, blocks); p += 64 * blocks; n -= 64 * blocks; }
    if (n) { memcpy(s->buf, p, n); s->nbuf = (unsigned)n; }
}
void plat_sha256_final(uint8_t out[32], plat_sha256_t *c) {
    sha_state *s = (sha_state *)c; uint64_t bits = s->len * 8; uint8_t pad[72] = {0x80};
    size_t k = s->nbuf < 56 ? 56 - s->nbuf : 120 - s->nbuf;
    for (int i = 0; i < 8; i++) pad[k + i] = (uint8_t)(bits >> (56 - 8 * i));
    plat_sha256_update(c, pad, k + 8);
    for (int i = 0; i < 8; i++) { out[4 * i] = (uint8_t)(s->h[i] >> 24); out[4 * i + 1] = (uint8_t)(s->h[i] >> 16); out[4 * i + 2] = (uint8_t)(s->h[i] >> 8); out[4 * i + 3] = (uint8_t)s->h[i]; }
}
void plat_sha256(const void *p, size_t n, uint8_t out[32]) { plat_sha256_t c; plat_sha256_init(&c); plat_sha256_update(&c, p, n); plat_sha256_final(out, &c); }

// ---- Sorting ----
static void msort(uint8_t *a, uint8_t *t, size_t n, size_t sz, int (*cmp)(const void *, const void *)) {
    if (n < 2) return;
    size_t h = n / 2; msort(a, t, h, sz, cmp); msort(a + h * sz, t, n - h, sz, cmp);
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) { if (cmp(a + j * sz, a + i * sz) < 0) memcpy(t + k++ * sz, a + j++ * sz, sz); else memcpy(t + k++ * sz, a + i++ * sz, sz); }   // equal keys keep their order
    while (i < h) memcpy(t + k++ * sz, a + i++ * sz, sz);
    while (j < n) memcpy(t + k++ * sz, a + j++ * sz, sz);
    memcpy(a, t, n * sz);
}
int plat_sort_stable(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    uint8_t *t = malloc(n * size ? n * size : 1); if (!t) return -1;
    msort(base, t, n, size, cmp); free(t); return 0;
}
