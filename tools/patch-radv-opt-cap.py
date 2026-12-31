#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A cap on RADV's NIR optimisation loop (radv_optimize_nir).

The loop runs its passes again for as long as any of them made progress. On some large compute
shaders (an adventure game's movie playback, 75,000 SPIR-V words) it never
stopped: copy propagation, dead code elimination and the array-variable passes kept making
"progress" for minutes, the replay thread waited on that pipeline, and the game showed a black
screen with no crash. The loop now stops after 48 rounds or 2 seconds (whichever comes first) and
says so on stderr; what is left unoptimised still compiles correctly, only less tightly.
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
text = path.read_text()
marker = 'EglantinePS5 optimisation cap'
if marker in text:
    print('patch-radv-opt-cap: already applied')
    raise SystemExit(0)

head = '''void
radv_optimize_nir(struct nir_shader *shader, bool optimize_conservatively)
{'''
assert text.count(head) == 1, 'radv_optimize_nir changed upstream'
helper = f'''/* {marker} (tools/patch-radv-opt-cap.py): the loop below stops after 48 rounds or 2 s; a
 * large compute shader kept it going for minutes (a black screen while the replay waited). */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static int64_t
eden_opt_now_ns(void)
{{
   struct timespec now;
   clock_gettime(CLOCK_MONOTONIC, &now);
   return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}}
static bool
eden_opt_again(unsigned *rounds, int64_t start, const struct nir_shader *shader)
{{
   /* EDEN_RADV_OPT_ROUNDS / EDEN_RADV_OPT_MS (env.txt): other limits, for measuring what a longer
    * optimisation buys (0: no limit of that kind). */
   static int max_rounds = -1, max_ms = -1;
   if (max_rounds < 0) {{
      const char *r = getenv("EDEN_RADV_OPT_ROUNDS"), *m = getenv("EDEN_RADV_OPT_MS");
      max_rounds = r && *r ? atoi(r) : 48;
      max_ms = m && *m ? atoi(m) : 2000;
   }}
   ++*rounds;
   const int64_t ms = (eden_opt_now_ns() - start) / 1000000;
   if ((max_rounds == 0 || *rounds < (unsigned)max_rounds) && (max_ms == 0 || ms < max_ms))
      return true;
   fprintf(stderr, "[radv] optimisation loop stopped after %u rounds and %lld ms (stage %d)\\n",
           *rounds, (long long)ms, (int)shader->info.stage);
   return false;
}}

'''
text = text.replace(head, helper + head)

old_set = '''   struct set *skip = _mesa_pointer_set_create(NULL);
   do {
      progress = false;

      NIR_LOOP_PASS(progress, skip, shader, nir_split_array_vars, nir_var_function_temp);'''
new_set = '''   struct set *skip = _mesa_pointer_set_create(NULL);
   unsigned eden_rounds = 0;
   const int64_t eden_start = eden_opt_now_ns();
   do {
      progress = false;

      NIR_LOOP_PASS(progress, skip, shader, nir_split_array_vars, nir_var_function_temp);'''
assert text.count(old_set) == 1, 'radv_optimize_nir loop start changed upstream'
text = text.replace(old_set, new_set)

old_end = '''   } while (progress && !optimize_conservatively);
   _mesa_set_destroy(skip, NULL);'''
new_end = '''   } while (progress && !optimize_conservatively && eden_opt_again(&eden_rounds, eden_start, shader));
   _mesa_set_destroy(skip, NULL);'''
assert text.count(old_end) == 1, 'radv_optimize_nir loop end changed upstream'
text = text.replace(old_end, new_end)
# EDEN_RADV_OPT_TRACE=1 (env.txt): from round 40 on, the passes that made progress in each round go to stderr
# (which of them keeps the loop going). Every NIR_LOOP_PASS(progress, ...) of the loop body reports itself.
import re
trace_helper = """/* EglantinePS5 (tools/patch-radv-opt-cap.py): EDEN_RADV_OPT_TRACE=1 says which passes made progress
 * in each round from round 40 on. */
static void
eden_opt_note(unsigned rounds, const char *pass)
{
   static int on = -1;
   if (on < 0) {
      const char *v = getenv("EDEN_RADV_OPT_TRACE");
      on = v && *v && *v != '0';
   }
   if (on && rounds >= 40)
      fprintf(stderr, "[radv] optimisation round %u: %s made progress\\n", rounds, pass);
}

"""
text = text.replace(head, trace_helper + head)
body_start = text.index('   unsigned eden_rounds = 0;')
body_end = text.index('eden_opt_again(&eden_rounds, eden_start, shader));', body_start)
body = text[body_start:body_end]
pattern = re.compile(r'NIR_LOOP_PASS(_NOT_IDEMPOTENT)?\(progress, skip, shader, (\w+)((?:, [^;\n]*)?)\);')
count = 0
def wrap(m):
    global count
    count += 1
    kind, name, rest = m.group(1) or '', m.group(2), m.group(3)
    return ('{ bool eden_p = false; NIR_LOOP_PASS%s(eden_p, skip, shader, %s%s); '
            'if (eden_p) { progress = true; eden_opt_note(eden_rounds, "%s"); } }' % (kind, name, rest, name))
body = pattern.sub(wrap, body)
assert count >= 15, 'NIR_LOOP_PASS lines changed upstream (%d wrapped)' % count
text = text[:body_start] + body + text[body_end:]
# The loop passes keep their own progress flags: traced after their calls.
for flag, name in (('opt_loop_progress', 'nir_opt_loop'), ('unroll_progess', 'nir_opt_loop_unroll')):
    call = 'NIR_LOOP_PASS_NOT_IDEMPOTENT(%s, skip, shader, %s);' % (flag, name)
    assert text.count(call) == 1, name + ' call changed upstream'
    text = text.replace(call, call + ' if (%s) eden_opt_note(eden_rounds, "%s");' % (flag, name))
# nir_opt_if only in the first EDEN_RADV_OPT_IF_ROUNDS rounds (default 8; 0: every round, as upstream). With the
# trace on, an adventure game's compute shaders showed it rewriting their loop every round (nir_opt_if, then dead
# code, dead control flow, CSE and constant folding each time): the shader grew round after round, the loop never
# ended (270 rounds in 60 s) and what the cap stopped was slow on the GPU (41 ms a frame at the title).
opt_if = 'NIR_LOOP_PASS_NOT_IDEMPOTENT(eden_p, skip, shader, nir_opt_if'
assert text.count(opt_if) == 1, 'nir_opt_if call changed upstream'
start = text.index(opt_if)
block_start = text.rindex('{ bool eden_p = false; ', 0, start)
text = text[:block_start] + 'if (eden_opt_if_now(eden_rounds)) ' + text[block_start:]
if_helper = """/* EglantinePS5 (tools/patch-radv-opt-cap.py): nir_opt_if in the first EDEN_RADV_OPT_IF_ROUNDS rounds only. */
static bool
eden_opt_if_now(unsigned rounds)
{
   static int limit = -1;
   if (limit < 0) {
      const char *v = getenv("EDEN_RADV_OPT_IF_ROUNDS");
      limit = v && *v ? atoi(v) : 8;
   }
   return limit == 0 || rounds < (unsigned)limit;
}

"""
text = text.replace(head, if_helper + head)
# nir_opt_loop the same way: the trace showed it, not nir_opt_if, changing the loop of an adventure game's compute
# shaders every round (207 of 207 traced rounds), with dead code, dead control flow, CSE, phi precision and
# constant folding cleaning up after it each time.
loop_call = 'NIR_LOOP_PASS_NOT_IDEMPOTENT(opt_loop_progress, skip, shader, nir_opt_loop);'
assert text.count(loop_call) == 1, 'nir_opt_loop call changed upstream'
loop_end = text.index('\n', text.index(loop_call))
line = text[text.index(loop_call):loop_end]
text = text.replace(line, 'if (eden_opt_if_now(eden_rounds)) { ' + line + ' }')
path.write_text(text)
print('patch-radv-opt-cap: applied')
