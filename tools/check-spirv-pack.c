// Host check of nvn_spirv_pack.h (DM_VK_SPEC_PACK): what spk_get gives back is what spk_put was given. usage: tools/check-spirv-pack.sh [module.spv ..]
#include <stdio.h>
#include <stdlib.h>
#include "../Eglantine/src/video_core/nvn_direct/nvn_spirv_pack.h"
static uint32_t rnd(void) { static uint64_t s = 88172645463325252ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 16); }
static int same(const uint32_t* w, size_t n) {
    uint8_t* p = malloc(spk_bound(n)); uint32_t* b = malloc(n * 4 + 4); b[n] = 0x5a5a5a5a;
    spk_put(w, n, p);
    const int ok = spk_get(p, spk_bound(n), b, n) && !memcmp(b, w, n * 4) && b[n] == 0x5a5a5a5a && !spk_get(p, spk_bound(n) - 4, b, n);
    // damaged input: refused or other words, never outside the buffers (run with -fsanitize=address)
    for (int k = 0; k < 4; k++) { p[rnd() % spk_bound(n)] ^= (uint8_t)(1 + rnd() % 255); (void)spk_get(p, spk_bound(n), b, n); if (b[n] != 0x5a5a5a5a) return 0; }
    free(p); free(b);
    return ok;
}
int main(int argc, char** argv) {
    int bad = 0, n = 0;
    for (int i = 1; i < argc; i++) {
        FILE* f = fopen(argv[i], "rb"); if (!f) { perror(argv[i]); return 1; }
        fseek(f, 0, SEEK_END); const long z = ftell(f); rewind(f);
        uint32_t* w = malloc((size_t)z + 4); if (fread(w, 1, (size_t)z, f) != (size_t)z) return 1;
        fclose(f); n++; if (!same(w, (size_t)z / 4)) { bad++; printf("different: %s\n", argv[i]); }
        free(w);
    }
    for (int t = 0; t < 20000; t++) {   // modules of random words, instruction lengths that do not fit, no words at all
        uint32_t w[200]; const size_t k = rnd() % 200;
        for (size_t i = 0; i < k; i++) w[i] = t & 1 ? rnd() : (rnd() % 6) << 16 | rnd() % 64;
        if (k > 3 && t & 2) w[3] = rnd() % 100;
        n++; if (!same(w, k)) { bad++; printf("different: random %d (%zu words)\n", t, k); }
    }
    uint8_t c[64] = {0}; uint64_t a[2], b[2]; spk_hash(c, 63, a);
    for (int i = 0; i < 63 * 8; i++) { c[i / 8] ^= (uint8_t)(1 << i % 8); spk_hash(c, 63, b); if (a[0] == b[0] || a[1] == b[1]) { bad++; printf("hash: bit %d not seen\n", i); } c[i / 8] ^= (uint8_t)(1 << i % 8); }
    spk_hash(c, 62, b); if (a[0] == b[0]) { bad++; printf("hash: length not seen\n"); }
    printf("%d modules, %d wrong\n", n, bad);
    return bad != 0;
}
