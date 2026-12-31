#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Less work for the same code on very large shaders (RADV's NIR optimisation).

an adventure game's network shaders took 2-7 s each on the console (e6be82d835fbe4d3, 184,663 SPIR-V
words: 6956 ms, a dispatch that cannot be skipped), a digging game's of the same size 0.4 s.
Compiled on a PC with this driver (drm-shim, navi10), the time is spread over every pass of the
optimisation loop: the matrix multiply our translation writes once as a function is pasted at each
of its 144-768 calls before anything is optimised, and the loop then goes over 100,000-170,000
instructions 9 or 10 times, twice. From the third round on nothing changes but nir_opt_loop and
nir_opt_dead_cf undoing each other, until patch-radv-opt-cap.py's round 8 stops that.

 - The functions are optimised once before they are pasted (EDEN_RADV_FN_PREOPT rounds, default 2;
   0: not). The code that comes out is the same, but for one instruction in one of the five below.
 - A compute shader of EDEN_RADV_BIG_INSTRS NIR instructions or more (default 20000; 0: none) gets
   nir_opt_if and nir_opt_loop in its first 2 rounds only and at most 3 rounds, then one round the
   second time (radv_compile_cs). Graphics shaders are left as they were (none that large measured).

Five kept shaders, CPU time before -> after: 364 -> 186, 1586 -> 608, 2000 -> 991, 3556 -> 1584 and
461 -> 233 ms; instructions +0.1 to +1.3 %, the driver's estimate of the GPU's time a wave +0.2 % at
most, of its latency +0.7 % at most. Every pass left out is an optimisation: what the shader computes is the same.
Patch the build export, never the Mesa source checkout.
"""
import hashlib
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
fingerprint = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()

if sys.argv[1:2] == ['--check']:
    stamp = Path(sys.argv[2])
    raise SystemExit(0 if stamp.is_file() and stamp.read_text().strip() == fingerprint else 1)
if sys.argv[1:2] == ['--digest']:
    print(fingerprint)
    raise SystemExit(0)

source = (Path(sys.argv[1]) if len(sys.argv) > 1 else
          root.parent / 'mihawk-vulkan-review/.deps/work/radv-src')
path = source / 'src/amd/vulkan/radv_shader.c'
compute = source / 'src/amd/vulkan/radv_pipeline_compute.c'
text, cs = path.read_text(), compute.read_text()
marker = 'EglantinePS5 big shaders'
if marker in text:
    print('patch-radv-big-shader: already applied')
    raise SystemExit(0)


def replace(where, old, new, what):
    assert where.count(old) == 1, what + ' changed (patch-radv-opt-cap.py goes first)'
    return where.replace(old, new)


head = '''static bool
eden_opt_again(unsigned *rounds, int64_t start, const struct nir_shader *shader)
{'''
text = replace(text, head, f'''/* {marker} (tools/patch-radv-big-shader.py). */
static int
eden_big_setting(const char *name, int fallback)
{{
   const char *v = getenv(name);
   return v && *v ? atoi(v) : fallback;
}}
bool radv_ps5_eden_big_shader(const struct nir_shader *shader); /* (radv_pipeline_compute.c too) */
bool
radv_ps5_eden_big_shader(const struct nir_shader *shader)
{{
   static int limit = -1;
   if (limit < 0)
      limit = eden_big_setting("EDEN_RADV_BIG_INSTRS", 20000);
   if (limit <= 0)
      return false;
   int count = 0;
   nir_foreach_function_impl (impl, (struct nir_shader *)shader) {{
      nir_foreach_block (block, impl) {{
         count += exec_list_length(&block->instr_list);
         if (count >= limit)
            return true;
      }}
   }}
   return false;
}}
static __thread unsigned eden_big_rounds, eden_big_if_rounds; /* the shader this thread optimises; 0: no limit of its own */
/* The functions before nir_inline_functions copies each to its calls. */
static void
eden_preopt_functions(struct nir_shader *nir)
{{
   static int rounds = -1;
   if (rounds < 0)
      rounds = eden_big_setting("EDEN_RADV_FN_PREOPT", 2);
   unsigned functions = 0;
   nir_foreach_function_impl (impl, nir)
      functions++;
   if (rounds <= 0 || functions < 2)
      return;
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   for (int i = 0; i < rounds; i++) {{
      NIR_PASS(_, nir, nir_opt_copy_prop);
      NIR_PASS(_, nir, nir_opt_remove_phis);
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_opt_cse);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, nir_opt_algebraic);
   }}
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_dce);
}}
''' + head, 'eden_opt_again')
text = replace(text, '''   ++*rounds;
''', '''   ++*rounds;
   if (eden_big_rounds && *rounds >= eden_big_rounds)
      return false;
''', 'the round count')
text = replace(text, '''   return limit == 0 || rounds < (unsigned)limit;
''', '''   if (eden_big_if_rounds && rounds >= eden_big_if_rounds)
      return false;
   return limit == 0 || rounds < (unsigned)limit;
''', 'eden_opt_if_now')
text = replace(text, '''   unsigned eden_rounds = 0;
''', '''   unsigned eden_rounds = 0;
   const bool eden_big = shader->info.stage == MESA_SHADER_COMPUTE && radv_ps5_eden_big_shader(shader);
   eden_big_rounds = eden_big ? 3 : 0;
   eden_big_if_rounds = eden_big ? 2 : 0;
''', 'the loop start')
text = replace(text, '''      progress = false;
      NIR_PASS(progress, nir, nir_inline_functions);
      if (progress) {
         NIR_PASS(_, nir, nir_opt_copy_prop_vars);
         NIR_PASS(_, nir, nir_opt_copy_prop);
      }
      NIR_PASS(_, nir, nir_opt_deref);

      /* Pick off''', '''      eden_preopt_functions(nir);
      progress = false;
      NIR_PASS(progress, nir, nir_inline_functions);
      if (progress) {
         NIR_PASS(_, nir, nir_opt_copy_prop_vars);
         NIR_PASS(_, nir, nir_opt_copy_prop);
      }
      NIR_PASS(_, nir, nir_opt_deref);

      /* Pick off''', 'the inlining')
cs = replace(cs, '''   radv_optimize_nir(cs_stage->nir, cs_stage->key.optimisations_disabled);
''', '''   /* (EglantinePS5 big shaders: once over; radv_shader_spirv_to_nir's loop did the work) */
   radv_optimize_nir(cs_stage->nir, cs_stage->key.optimisations_disabled || radv_ps5_eden_big_shader(cs_stage->nir));
''', 'radv_compile_cs')
cs = replace(cs, '''struct radv_shader_binary *
radv_compile_cs(''', '''bool radv_ps5_eden_big_shader(const struct nir_shader *shader); /* radv_shader.c (EglantinePS5) */
struct radv_shader_binary *
radv_compile_cs(''', 'radv_compile_cs')
path.write_text(text)
compute.write_text(cs)
print('patch-radv-big-shader: applied')
