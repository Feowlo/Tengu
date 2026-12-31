#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The texture view memo's slots (vka_tex.c vm_slot_m, DM_VK_TEX_MEMO_HASH): bindings of neighbouring IDs keep their entries.

  python3 -I tools/check-tex-memo-hash.py [--cc clang-18]

Compiles the slot code out of vka_tex.c. Checked: the slot asked for again right after it was filled is the binding's; two
bindings whose ID and shape have the same sum no longer put each other out; over materials that bind 2D textures and 2D arrays
from one run of IDs the misses fall from the 11-15 % of the logs (=0, the old hash) to under 1 %.
"""
import argparse, os, re, subprocess, sys, tempfile
from pathlib import Path
SOURCE = Path(__file__).resolve().parent.parent / 'Eglantine/src/video_core/nvn_direct/bananative/dm/gfx/vk_android/vka_tex.c'
MAIN = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static int g_on; static int env(int d) { (void)d; return g_on; }
#define VKA_ENV(k, d) env(d)
enum { VM_BITS = 15 };
typedef struct { int id; uint8_t dim; void *im; } vmemo;
typedef struct { uint64_t miss_other; vmemo vm[1u << VM_BITS]; } vka_tmemo;
@CODE@
static int look(vka_tmemo *M, int id, uint8_t dim) {   // 1 = a miss, filled as vka_tex_id_view_rec_m fills
    vmemo *m = vm_slot_m(M, id, dim);
    if (m->im && m->id == id && m->dim == dim) return 0;
    M->miss_other++; *m = (vmemo){id, dim, M};
    if (vm_slot_m(M, id, dim) != m) { puts("FAILED: the entry just written is not the binding's"); exit(1); }
    return 1;
}
int main(int c, char **v) {
    g_on = atoi(v[1]); (void)c; vka_tmemo *M = calloc(1, sizeof *M); int pair = 0, np = 0;
    for (int id = 300; id < 30000; id += 13) { np++; look(M, id, 1); look(M, id - 8, 9); pair += look(M, id, 1); }
    M = calloc(1, sizeof *M); enum { NM = 1200 }; static int first[NM], n[NM]; static uint8_t dim[NM][10]; int cur = 300; unsigned s = 1;
    #define R(k) ((s = s * 1103515245u + 12345u) >> 8) % (k)
    for (int m = 0; m < NM; m++) { first[m] = cur; n[m] = 6 + (int)(R(5)); for (int j = 0; j < n[m]; j++) dim[m][j] = R(100) < 15 ? 9 : 1; cur += n[m] + (int)(R(3)); }
    long miss = 0, all = 0;
    for (int f = 0; f < 12; f++) for (int d = 0; d < 9000; d++) { const int m = (int)(R(NM)); for (int j = 0; j < n[m]; j++) { const int x = look(M, first[m] + j, dim[m][j]); if (f) { miss += x; all++; } } }
    printf("%.2f %.2f\n", 100.0 * pair / np, 100.0 * (double)miss / (double)all);
    return 0;
}
'''


def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--cc', default='clang-18'); a = ap.parse_args()
    # (vka_tex.c with its parts, tex/*.inc, put in where they are included)
    t = re.sub(r'#include "(tex/\w+\.inc)"[^\n]*', lambda m: (SOURCE.parent / m[1]).read_text(encoding='utf-8'), SOURCE.read_text(encoding='utf-8'))
    m = re.search(r'static inline unsigned vm_hash\(.*?\nstatic inline int vm_valid', t, re.S)
    if not m or 'enum { VM_BITS = 15 };' not in t:
        raise SystemExit('check-tex-memo-hash: the slot code not found in vka_tex.c')
    with tempfile.TemporaryDirectory() as d:
        src, exe = os.path.join(d, 'h.c'), os.path.join(d, 'h')
        Path(src).write_text(MAIN.replace('@CODE@', m[0].rsplit('\n', 1)[0]), encoding='utf-8')
        subprocess.run([a.cc, '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover', src, '-o', exe], check=True)
        got = {}
        for on in (0, 1):
            r = subprocess.run(['prlimit', '--core=1:1', exe, str(on)], capture_output=True, text=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
            if r.returncode:
                raise SystemExit(f'check-tex-memo-hash: failed: {r.stdout}{r.stderr[-800:]}')
            got[on] = [float(x) for x in r.stdout.split()]
            print(f'DM_VK_TEX_MEMO_HASH={on}: pairs of one sum that put each other out {got[on][0]:.0f} %; materials: {got[on][1]:.2f} % of the lookups miss')
    if got[0][0] < 99 or got[1][0] > 0 or got[1][1] > 1 or got[1][1] > got[0][1] / 5:
        raise SystemExit('check-tex-memo-hash: FAILED')


if __name__ == '__main__':
    sys.exit(main())
