#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""ACO's scheduler may plan a small-workgroup compute shader for fewer waves and more registers.

ACO's scheduler (aco_scheduler.cpp, schedule_program) moves memory and LDS instructions away from
their uses so that their latencies overlap, and every such move keeps a value alive for longer: it
stops at a register budget. The budget comes from a wave count: "sacrifice some waves and use more
VGPRs" down to a floor of 4 waves a SIMD in wave64, 8 in wave32 (wave_minimum), so a wave32 shader
is scheduled inside 128 VGPRs (126 after the two the scheduler keeps back) even though it may
address 256.

an adventure game's neural-network compute shaders (software HMMA, 576 calls a loop pass, 16
ds_bpermute each) already need 124 VGPRs before scheduling: the scheduler had 2 registers to work
with (Pre-Sched VGPRs 124, VGPRs 128 in the shader's statistics), so almost every move that would
have put two LDS or buffer reads in flight together failed on pressure (move_fail_pressure). The
dispatch is 120 groups of one wave on 72 SIMDs: the eight waves a SIMD the 128 registers are kept
for never exist, and each wave waits for every read on its own.

For compute shaders whose workgroup is at most 64 invocations (one or two waves, the guest's
32-lane warps), the floor is 2 waves a SIMD in wave64 and 4 in wave32: the same upstream rule
(the shader's demand plus 12 registers per 256 a wave) then picks the budget, 6 waves and 158
VGPRs for the shader above instead of 8 and 126. A shader that needs few registers is not touched
by this: its target stays above the old floor.

Switches (env.txt, read once):
  EDEN_ACO_CS_SCHED=0         upstream's floor, as before
  EDEN_ACO_CS_SCHED_WAVES=N   the wave count to plan for, instead of the rule's (wave32: 4 gives
                              the scheduler all 256 VGPRs, 5 gives 192, 6 gives 160)
  EDEN_ACO_CS_SCHED_MAX_WG=N  the largest workgroup taken (default 64 invocations)
  EDEN_ACO_CS_SCHED_LOG=1     one stderr line a shader taken: registers before and after, waves
The three that change code are part of the driver's cache identity (radv_device_get_cache_uuid),
so a run with another setting compiles again instead of taking the other setting's shaders.

Not measured on the console when written: A/B it there (EDEN_ACO_CS_SCHED=0 against unset, and
_WAVES=4). Fewer waves a SIMD cost throughput where a dispatch has many more waves than SIMDs.
Patches the build export, never the Mesa checkout.
"""
from pathlib import Path
import hashlib
import sys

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
MARK = 'EglantinePS5 cs sched'

edits = {
    'src/amd/compiler/aco_scheduler.cpp': [
        # the switches, read once
        ('''} /* end namespace */

void
schedule_program(Program* program)
{
''',
         '''} /* end namespace */

/* ''' + MARK + ''' (tools/patch-radv-cs-sched.py): a compute shader with a small workgroup may be
 * scheduled for fewer waves a SIMD than upstream's floor, so the scheduler has registers to
 * overlap memory and LDS reads with. */
struct eden_cs_sched_opts {
   bool on;
   bool log;
   int waves;
   unsigned max_workgroup;
};

static const eden_cs_sched_opts&
eden_cs_sched()
{
   static const eden_cs_sched_opts opts = [] {
      eden_cs_sched_opts o;
      const char* v = getenv("EDEN_ACO_CS_SCHED");
      o.on = v && *v == '1';   /* EglantinePS5: off unless asked (an adventure game: no change, 4.7 ms either way) */
      v = getenv("EDEN_ACO_CS_SCHED_LOG");
      o.log = v && *v && *v != '0';
      v = getenv("EDEN_ACO_CS_SCHED_WAVES");
      o.waves = v && *v ? atoi(v) : 0;
      v = getenv("EDEN_ACO_CS_SCHED_MAX_WG");
      const int max_workgroup = v && *v ? atoi(v) : 64;
      o.max_workgroup = max_workgroup > 0 ? max_workgroup : 0;
      return o;
   }();
   return opts;
}

void
schedule_program(Program* program)
{
'''),
        # the floor
        ('''   const int wave_minimum = std::max<int>(program->min_waves, 4 * wave_factor);
''',
         '''   int wave_minimum = std::max<int>(program->min_waves, 4 * wave_factor);
   /* ''' + MARK + ''': half the floor for a small-workgroup compute shader */
   const eden_cs_sched_opts& eden = eden_cs_sched();
   const bool eden_small_cs = eden.on && program->stage == compute_cs && !program->is_callee &&
                              program->workgroup_size != UINT_MAX &&
                              program->workgroup_size <= eden.max_workgroup;
   if (eden_small_cs)
      wave_minimum = std::max<int>(program->min_waves, 2 * wave_factor);
'''),
        # the target
        ('''   int target_waves = std::max(wave_minimum, program->dev.physical_vgprs / vgpr_demand);
''',
         '''   int target_waves = std::max(wave_minimum, program->dev.physical_vgprs / vgpr_demand);
   if (eden_small_cs && eden.waves > 0)
      target_waves = std::max(wave_minimum, eden.waves);
'''),
        # what it did
        ('''   update_vgpr_sgpr_demand(program, new_demand);

   /* Validate live variable information */
''',
         '''   update_vgpr_sgpr_demand(program, new_demand);

   if (eden_small_cs && eden.log) {
      fprintf(stderr,
              "[aco] cs sched: workgroup %u, VGPRs %d -> %d (budget %d), planned for %d waves, has %u\\n",
              program->workgroup_size, (int)demand.vgpr, (int)new_demand.vgpr,
              (int)ctx.mv.max_registers.vgpr, target_waves, (unsigned)program->num_waves);
   }

   /* Validate live variable information */
'''),
        ('''#include <algorithm>
#include <vector>
''',
         '''#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <vector>
'''),
    ],
    'src/amd/vulkan/radv_physical_device.c': [
        ('''#include "util/disk_cache.h"
''',
         '''#include <stdlib.h>
#include <string.h>
#include "util/disk_cache.h"
'''),
        # the switches that change code name the cache
        ('''   _mesa_blake3_final(&ctx, blake3);

   memcpy(uuid, blake3, VK_UUID_SIZE);
   return 0;
}
''',
         '''   {
      /* ''' + MARK + ''' (tools/patch-radv-cs-sched.py): the scheduler switches change the code
       * a shader compiles to. Unset, the identity is as without them. */
      static const char *const eden_names[] = {"EDEN_ACO_CS_SCHED", "EDEN_ACO_CS_SCHED_WAVES",
                                               "EDEN_ACO_CS_SCHED_MAX_WG"};
      for (unsigned i = 0; i < ARRAY_SIZE(eden_names); i++) {
         const char *value = getenv(eden_names[i]);
         if (value && *value) {
            _mesa_blake3_update(&ctx, eden_names[i], strlen(eden_names[i]));
            _mesa_blake3_update(&ctx, value, strlen(value) + 1);
         }
      }
   }

   _mesa_blake3_final(&ctx, blake3);

   memcpy(uuid, blake3, VK_UUID_SIZE);
   return 0;
}
'''),
    ],
}

for relative, replacements in edits.items():
    path = source / relative
    text = path.read_text()
    if MARK in text:
        continue
    for old, new in replacements:
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed ({text.count(old)}x): {old[:60]!r}')
        text = text.replace(old, new)
    path.write_text(text)
print('RADV: small-workgroup compute shaders are scheduled for fewer waves and more registers '
      '(EDEN_ACO_CS_SCHED)')
