// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// vka_pso_csref.inc, a part of vka_pso.c (included by vka_pso_csstore.inc): compute programs by reference (vka_cs_ref.h).
static PFN_vkGetShaderModuleIdentifierEXT cs_id_fn(void) {   // NULL: the device was made without VK_EXT_shader_module_identifier
    static _Atomic(PFN_vkGetShaderModuleIdentifierEXT) fn; static _Atomic(VkDevice) of;
    if (atomic_load(&of) != V.dev) { atomic_store(&fn, (PFN_vkGetShaderModuleIdentifierEXT)vk.vkGetDeviceProcAddr(V.dev, "vkGetShaderModuleIdentifierEXT")); atomic_store(&of, V.dev); }
    return atomic_load(&fn);
}
// (rc_ahead_make) shader s, whose pipeline was just made ahead, by reference: 1 = *r is filled but for its hash; 0: its pipeline is not in the store
int vka_cs_ref_of(const vka_shader *s, vka_cs_ref *r) {
    const VkShaderModule mod = s->mods[DMSH_VK_MOD_BASE]; const uint64_t cid = mod ? mod_cid(s, DMSH_VK_MOD_BASE) : 0;
    const PFN_vkGetShaderModuleIdentifierEXT fn = cid && cst_has(cid) ? cs_id_fn() : NULL;
    if (!fn) return 0;
    VkShaderModuleIdentifierEXT id = {VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT}; fn(V.dev, mod, &id);
    if (!id.identifierSize || id.identifierSize > sizeof r->id) return 0;
    memset(r, 0, sizeof *r);
    r->magic = VKA_REF_MAGIC; r->flags = s->e->flags; r->cid = cid; r->words = sh_words(s); r->idn = id.identifierSize; memcpy(r->id, id.identifier, id.identifierSize);
    return 1;
}
// Library L's one compute program, by reference, gets its pipeline from the store here and now (made once and given back): only then a dispatch may take the
// reference. The entry stays until the teardown, so the dispatch's own creation finds it too
int vka_cs_ref_ready(const vka_shlib *L, uint64_t key) {
    const dmsh_vk_entry *const e = vka_shlib_find(L, key);
    if (!e || e->stage != DMSH_VK_STAGE_CS || !vka_mod_ref(L, vka_shlib_module(L, e, DMSH_VK_MOD_BASE))) return 0;
    vka_shader s = {.key = key, .lib = L, .e = e, .b = vka_shlib_binds(L, e)}, *sh[VKA_NSTAGE] = {0}; sh[5] = &s;
    vka_layout lay; memset(&lay, 0, sizeof lay); VkPipeline p = VK_NULL_HANDLE;
    if (!layout_slow(sh, 1, &lay) || !lay.layout) return 0;
    pc_open();
    const int ok = cst_take(&s, &lay, &p);
    if (p) vk.vkDestroyPipeline(V.dev, p, NULL);
    return ok;
}
// Into the store's file
void vka_cs_ref_note(uint64_t slot, uint64_t hash, const uint8_t *z, uint32_t n, uint32_t raw) { cst_note(CST_MAGIC_REF, hash, slot, z, n, raw); }
