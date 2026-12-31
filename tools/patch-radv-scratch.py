#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The shader compiler's memory goes to the heap's scratch arenas.

RADV's compiler allocates and frees tens of GB a session: NIR through ralloc, ACO through its
monotonic buffers (EDEN_HEAP_FLOW: ralloc_size 23 GB by a racing game's load peak, 37 GB by the
end). It did so in the same per-thread arenas as the objects each build leaves behind (the
driver's shaders, their debug info, set layouts, prologs), so one of those kept every arena the
compiler's peak had filled: 2.3 GB held for under 1 GB in use after a cold load, and a racing
game's heap growing with every track that compiled new pipelines, never given back
(the author's measurements; the author's measurements, finding 4).

ralloc's malloc/realloc/free and ACO's monotonic buffers now call eden_heap_scratch_malloc,
eden_heap_scratch_realloc and eden_heap_scratch_free (headless/heap_arenas.inc, "Scratch arenas"):
arenas of their own, which hold nothing once the builds are done and go back at the next trim.
The symbols are weak: without them (a build without the port's heap) the calls are libc's.
Patches the build export, never the Mesa checkout.

Long-lived ralloc contexts. Not every ralloc block belongs to a build. Cold runs kept 153-217
scratch arenas (306-434 MiB) for 1-3 MiB of blocks from the end of the load to the end of the run
(bench-t-4p, bench-t-1p, bench-t2-3p; warm runs 5-6): ralloc blocks made on the compile threads
that live as long as the driver, a few in each arena the compiler's peak had used, each keeping its
arena. The ones read in the code: the GLSL type cache (glsl_types.c: every new array, struct or
explicit-layout type a translated shader brings, in 2 KiB linear chunks, and its hash tables), a
graphics pipeline library's context (radv_pipeline_graphics.c; with RETAIN_LINK_TIME_OPTIMIZATION
its copies of the stages' SPIR-V too), and the tables of the pipeline cache's object set
(vk_pipeline_cache.c) and of the driver's prolog/epilog caches (radv_shader.c), which grow on the
thread that adds to them. These contexts are now made by ralloc_eden_long_lived_context: its block
and every block allocated under it (a child of a child too) take the ordinary heap (malloc), and a
block is freed or resized by the allocator it came from (a flag in its header, in the header's
padding on 64-bit). EDEN_HEAP_SCRATCH_LONG_LIVED=0 in env.txt: ordinary contexts, as before.
What still keeps scratch arenas shows with EDEN_HEAP_SCRATCH_PIN=1 (headless/heap_arenas.inc).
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
MARK = 'EglantinePS5 scratch arenas'

RALLOC_HELPERS = '''#include "ralloc.h"

/* ''' + MARK + ''' (tools/patch-radv-scratch.py): the compiler's blocks in the heap's scratch
 * arenas, which go back once the builds using them are done (headless/heap_arenas.inc). */
extern void *eden_heap_scratch_malloc(size_t size) __attribute__((weak));
extern void *eden_heap_scratch_realloc(void *address, size_t size) __attribute__((weak));
extern void eden_heap_scratch_free(void *address) __attribute__((weak));
static inline void *
ralloc_scratch_malloc(size_t size)
{
   return eden_heap_scratch_malloc ? eden_heap_scratch_malloc(size) : malloc(size);
}
static inline void *
ralloc_scratch_realloc(void *address, size_t size)
{
   return eden_heap_scratch_realloc ? eden_heap_scratch_realloc(address, size) : realloc(address, size);
}
static inline void
ralloc_scratch_free(void *address)
{
   if (eden_heap_scratch_free)
      eden_heap_scratch_free(address);
   else
      free(address);
}
'''

# After the header's definition: a block's allocator is in its header (eden_long_lived).
RALLOC_LONG_LIVED = '''#define PTR_FROM_HEADER(info) (((char *) info) + sizeof(ralloc_header))

/* ''' + MARK + ''' (tools/patch-radv-scratch.py): blocks of a context made by
 * ralloc_eden_long_lived_context, and of every context under it, live as long as the driver (the
 * GLSL type cache, a pipeline library's context, the tables of long-lived sets). They take the
 * ordinary heap: in the scratch arenas each kept its arena from going back. */
static inline unsigned char
ralloc_eden_long_lived(const void *ctx)
{
   return ctx != NULL && get_header(ctx)->eden_long_lived;
}
static inline void *
ralloc_eden_malloc(const void *ctx, size_t size)
{
   return ralloc_eden_long_lived(ctx) ? malloc(size) : ralloc_scratch_malloc(size);
}
static inline void *
ralloc_eden_realloc(ralloc_header *old, size_t size)
{
   return old->eden_long_lived ? realloc(old, size) : ralloc_scratch_realloc(old, size);
}
static inline void
ralloc_eden_free(ralloc_header *info)
{
   if (info->eden_long_lived)
      free(info);
   else
      ralloc_scratch_free(info);
}
'''

RALLOC_LONG_LIVED_CONTEXT = '''/* ''' + MARK + ''': a context whose blocks, and its descendants', are allocated with malloc
 * (ralloc_eden_malloc). EDEN_HEAP_SCRATCH_LONG_LIVED=0: an ordinary context. */
void *
ralloc_eden_long_lived_context(const void *ctx)
{
   static int setting = -1;
   if (setting < 0) {
      const char *value = getenv("EDEN_HEAP_SCRATCH_LONG_LIVED");
      setting = value == NULL || value[0] != '0';
   }
   if (!setting)
      return ralloc_context(ctx);
   ralloc_header *info = malloc(align64(sizeof(ralloc_header), alignof(ralloc_header)));
   if (unlikely(info == NULL))
      return NULL;
   memset(info, 0, sizeof(*info));
   info->eden_long_lived = 1;
   add_child(ctx != NULL ? get_header(ctx) : NULL, info);
#ifndef NDEBUG
   info->canary = CANARY;
   info->size = 0;
#endif
   return PTR_FROM_HEADER(info);
}

void *
rzalloc_size(const void *ctx, size_t size)
'''

LONG_LIVED_DECL = '''void *ralloc_context(const void *ctx);

/* ''' + MARK + ''' (tools/patch-radv-scratch.py): a context for blocks that outlive the
 * builds (malloc'd, as everything allocated under it, not the compiler's scratch arenas). */
void *ralloc_eden_long_lived_context(const void *ctx);
'''

ACO_HELPERS = '''#include <unordered_set>

/* ''' + MARK + ''' (tools/patch-radv-scratch.py): ACO's monotonic buffers in the heap's scratch
 * arenas, which go back once the builds using them are done (headless/heap_arenas.inc). */
extern "C" void *eden_heap_scratch_malloc(size_t size) __attribute__((weak));
extern "C" void eden_heap_scratch_free(void *address) __attribute__((weak));
/* The largest step a buffer grows by (14 MiB: 16 with what the heap adds to a mapping of its own). */
static constexpr size_t ACO_SCRATCH_BLOCK = size_t(14) << 20;
static inline void*
aco_scratch_malloc(size_t size)
{
   return eden_heap_scratch_malloc ? eden_heap_scratch_malloc(size) : malloc(size);
}
static inline void
aco_scratch_free(void* address)
{
   if (eden_heap_scratch_free)
      eden_heap_scratch_free(address);
   else
      free(address);
}
'''

edits = {
    'src/util/ralloc.c': [
        ('#include "ralloc.h"\n', RALLOC_HELPERS),
        ('   void (*destructor)(void *);\n};\n',
         '   void (*destructor)(void *);\n\n'
         '   /* ' + MARK + ': 1 = malloc\'d (ralloc_eden_long_lived_context), 0 = a scratch block. */\n'
         '   unsigned char eden_long_lived;\n};\n'),
        ('#define PTR_FROM_HEADER(info) (((char *) info) + sizeof(ralloc_header))\n', RALLOC_LONG_LIVED),
        ('   void *block = malloc(align64(size + sizeof(ralloc_header),\n',
         '   void *block = ralloc_eden_malloc(ctx, align64(size + sizeof(ralloc_header),\n'),
        ('   info->destructor = NULL;\n\n   parent = ctx != NULL ? get_header(ctx) : NULL;\n',
         '   info->destructor = NULL;\n   info->eden_long_lived = ralloc_eden_long_lived(ctx);\n\n'
         '   parent = ctx != NULL ? get_header(ctx) : NULL;\n'),
        ('void *\nrzalloc_size(const void *ctx, size_t size)\n', RALLOC_LONG_LIVED_CONTEXT),
        ('   info = realloc(old, align64(size + sizeof(ralloc_header),\n',
         '   info = ralloc_eden_realloc(old, align64(size + sizeof(ralloc_header),\n'),
        ('      info->destructor(PTR_FROM_HEADER(info));\n\n   free(info);\n',
         '      info->destructor(PTR_FROM_HEADER(info));\n\n   ralloc_eden_free(info);\n'),
    ],
    'src/util/ralloc.h': [
        ('void *ralloc_context(const void *ctx);\n', LONG_LIVED_DECL),
    ],
    # The GLSL type cache: process-wide, kept while the driver is (a type is made on the compile
    # thread that first needs it).
    'src/compiler/glsl_types.c': [
        ('      glsl_type_cache.mem_ctx = ralloc_context(NULL);\n',
         '      /* ' + MARK + ': its types outlive the builds that made them. */\n'
         '      glsl_type_cache.mem_ctx = ralloc_eden_long_lived_context(NULL);\n'),
    ],
    # A graphics pipeline library's context: kept as long as the library.
    'src/amd/vulkan/radv_pipeline_graphics.c': [
        ('   pipeline->mem_ctx = ralloc_context(NULL);\n',
         '   /* ' + MARK + ': kept as long as the library. */\n'
         '   pipeline->mem_ctx = ralloc_eden_long_lived_context(NULL);\n'),
    ],
    # The pipeline cache's set of objects: its table grows on the thread that adds a pipeline's shaders.
    'src/vulkan/runtime/vk_pipeline_cache.c': [
        ('#include "util/set.h"\n',
         '#include "util/set.h"\n#include "util/ralloc.h" /* ' + MARK + ' */\n'),
        ('      cache->object_cache = _mesa_set_create(NULL, object_key_hash,\n',
         '      /* ' + MARK + ': the set and its tables under a long-lived context, freed with it. */\n'
         '      cache->object_cache = _mesa_set_create(ralloc_eden_long_lived_context(NULL), object_key_hash,\n'),
        ('      _mesa_set_destroy(cache->object_cache, NULL);\n',
         '      void *eden_ctx = ralloc_parent(cache->object_cache);\n'
         '      _mesa_set_destroy(cache->object_cache, NULL);\n'
         '      ralloc_free(eden_ctx); /* ' + MARK + ' */\n'),
    ],
    # The device's prolog/epilog caches: their tables grow on the thread that records a draw needing a new one.
    'src/amd/vulkan/radv_shader.c': [
        ('   _mesa_set_init(&cache->entries, NULL, cache->ops->hash, cache->ops->equals);\n',
         '   /* ' + MARK + ': its tables under a long-lived context, freed at the finish. */\n'
         '   _mesa_set_init(&cache->entries, ralloc_eden_long_lived_context(NULL), cache->ops->hash, cache->ops->equals);\n'),
        ('   _mesa_set_fini(&cache->entries, NULL);\n',
         '   void *eden_ctx = cache->entries.mem_ctx;\n'
         '   _mesa_set_fini(&cache->entries, NULL);\n'
         '   ralloc_free(eden_ctx); /* ' + MARK + ' */\n'),
    ],
    'src/amd/compiler/aco_util.h': [
        ('#include <unordered_set>\n', ACO_HELPERS),
    ],
}

# Inside ACO's monotonic_buffer_resource only: every malloc of a Buffer and every free of one.
ACO_CLASS = ('class monotonic_buffer_resource final {', '\n};\n')
ACO_CLASS_EDITS = [
    ('(Buffer*)malloc(', '(Buffer*)aco_scratch_malloc(', 3),
    ('free(buffer);', 'aco_scratch_free(buffer);', 3),
    ('free(buf);', 'aco_scratch_free(buf);', 1),
    # A buffer grows by ACO_SCRATCH_BLOCK at most: doubled without an end, the live sets of a vertex shader of
    # 190,000 SPIR-V words asked for 1 GiB in one piece (2 GiB the next time) with 0.5 GiB held already, and five such
    # shaders are compiled at a time. (An allocation larger than a block still gets one of its size.)
    ('      } while (total_size - sizeof(Buffer) < size);\n      Buffer* next = buffer;\n',
     '      } while (total_size - sizeof(Buffer) < size);\n'
     '      total_size = MIN2(total_size, MAX2(ACO_SCRATCH_BLOCK, size + alignment + sizeof(Buffer)));\n'
     '      Buffer* next = buffer;\n', 1),
    ('      } while (total_size - sizeof(Buffer) < size);\n      buffer = ',
     '      } while (total_size - sizeof(Buffer) < size);\n'
     '      total_size = MIN2(total_size, ACO_SCRATCH_BLOCK); /* the rest comes in further blocks */\n      buffer = ', 1),
]

changed = False
for relative, replacements in edits.items():
    path = source / relative
    text = path.read_text()
    if MARK in text:
        continue
    for old, new in replacements:
        if text.count(old) != 1:
            raise SystemExit(f'{relative}: pinned anchor changed: {old.splitlines()[0]!r}')
        text = text.replace(old, new)
    if relative.endswith('aco_util.h'):
        start = text.index(ACO_CLASS[0])
        end = text.index(ACO_CLASS[1], start)
        body = text[start:end]
        for old, new, count in ACO_CLASS_EDITS:
            if body.count(old) != count:
                raise SystemExit(f'{relative}: monotonic_buffer_resource changed: {old!r} '
                                 f'found {body.count(old)} times, expected {count}')
            body = body.replace(old, new)
        text = text[:start] + body + text[end:]
    path.write_text(text)
    changed = True

if changed:
    print(f'{MARK}: patched {source}')
