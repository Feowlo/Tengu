// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_CS_REF_MB): a compute program's SPIR-V by reference. Its pipeline lies made in the store (vka_pso_csstore.inc), so of the words only
// what finds that pipeline is needed: the module's content (mod_cid) and the driver's identifier of it (VK_EXT_shader_module_identifier: the driver's key of
// a pipeline made from the identifier is that of one made from the module). It stands where the words stood: in nvn_direct_shader.spirv (told by its first
// word, which SPIR-V's never is) and in a library module of codec VKA_CODEC_REF
#pragma once
#include "vka_shlib.h"
enum { VKA_REF_MAGIC = 0x46455243, VKA_CODEC_REF = 0x52 };
typedef struct {
    uint32_t magic, flags;   // flags: the library entry's, read from the words when they were there
    uint64_t cid, hash;      // mod_cid; the recompiler's own hash of the words (big_hash)
    uint32_t words, idn; uint8_t id[32];
} vka_cs_ref;
_Static_assert(sizeof(vka_cs_ref) == 64, "a reference is 16 words");
static inline const vka_cs_ref *vka_words_ref(const uint32_t *w, size_t n) { return w && n == sizeof(vka_cs_ref) / 4 && w[0] == VKA_REF_MAGIC ? (const vka_cs_ref *)w : NULL; }
static inline const vka_cs_ref *vka_mod_ref(const vka_shlib *L, const dmsh_vk_module *m) { return L && m && m->codec == VKA_CODEC_REF && L->blob ? (const vka_cs_ref *)(L->blob + m->off) : NULL; }
