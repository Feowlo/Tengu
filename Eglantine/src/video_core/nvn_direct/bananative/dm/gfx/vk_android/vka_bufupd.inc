// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see
// LICENSE in src/video_core/nvn_direct/bananative.
// vka_bufupd.inc, a part of vka_exec.c: the inline buffer update, on the replay thread.
int vka_draw_count_gpu(void) { return V.draw_indirect_count != 0; }   // (EglantinePS5: hle_nvn.c mdi_records)
static void buf_update(const void *data, uint64_t dst, uint64_t n) {   // inline data, in GPU order: through scratch memory
    if (vka_hang_note_near()) vka_hang_note_mem('U', dst, n, 0, data, (size_t)n, NULL);   // (EglantinePS5: a GPU hang's notes, vka.h)
    vka_tex_gw_update(dst, n, data);
    if (!n) return;
    vka_span s = {0}; const int staged = vka_scratch(n, 16, &s);
    if (!staged && ((dst | n) & 3)) { VRED_ONCE("inline buffer update of %llu bytes at %#llx: no scratch memory: skipped", (unsigned long long)n, (unsigned long long)dst); return; }
    if (staged) memcpy(s.ptr, data, n);
    for (uint64_t done = 0; done < n;) {
        VkBuffer b; VkDeviceSize o; uint64_t k = vka_addr_run(dst + done, n - done, &b, &o);
        if (!k && vka_addr_place(dst + done, n - done, VKA_NP_COPY)) k = vka_addr_run(dst + done, n - done, &b, &o);   // (EglantinePS5, DM_VK_PLACE_DRAW)
        if (!k) vka_addr_missing(dst + done, n - done, VKA_NP_COPY, 0);
        if (!k) { VRED_ONCE("inline buffer update at %#llx is not in placed guest RAM", (unsigned long long)(dst + done)); return; }
        if (!staged) {   // (EglantinePS5: no scratch memory: the bytes in the command buffer itself, 64 KiB at a time; the update was lost)
            k = k > 65536 ? 65536 : k & ~3ull; if (!k) return;
            vk.vkCmdUpdateBuffer(g_cb, b, o, k, (const uint8_t *)data + done); done += k; continue;
        }
        VkBufferCopy c = {s.off + done, o, k}; vk.vkCmdCopyBuffer(g_cb, s.buf, b, 1, &c); done += k;
    }
}
