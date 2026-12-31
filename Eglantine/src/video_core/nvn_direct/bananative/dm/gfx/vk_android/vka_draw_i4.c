// SPDX-License-Identifier: MIT
// EglantinePS5: a fourth instance of vka_draw.c (the fourth worker, DM_VK_PAR_W4) (parallel translation, DM_VK_PAR; vka_exec.c "Runs of pure command lists"). The same code compiled
// again with its exported names renamed (_i4): every file-scope and function-local static of the draw path (the open render pass R, the pending
// clears, the dynamic-state / vertex-buffer / push-descriptor elision, the walk and write scratch, the descriptor pools and the pixel-shader set cache,
// the memos) is this instance's own, so a run of command lists can be translated with it apart from the main instance's state.
#define vka_skip_report vka_skip_report_i4
#define vka_rt_size_report vka_rt_size_report_i4
#define vka_draw_force vka_draw_force_i4
#define vka_dstate_reset vka_dstate_reset_i4
#define vka_state_op vka_state_op_i4
#define vka_state_op_known vka_state_op_known_i4
#define vka_state_run vka_state_run_i4
#define vka_dyn_invalidate vka_dyn_invalidate_i4
#define vka_draw_sub_begin vka_draw_sub_begin_i4
#define vka_dpool_count vka_dpool_count_i4
#define vka_rp_end vka_rp_end_i4
#define vka_pass_keep vka_pass_keep_i4
#define vka_rp_game_barrier vka_rp_game_barrier_i4
#define vka_rp_bar_stats vka_rp_bar_stats_i4
#define vka_rp_is_open vka_rp_is_open_i4
#define vka_rp_open_for vka_rp_open_for_i4
#define vka_rp_split_ok vka_rp_split_ok_i4
#define vka_draw_cb_switch vka_draw_cb_switch_i4
#define vka_rp_prep_clear vka_rp_prep_clear_i4
#define vka_rp_clear vka_rp_clear_i4
#define vka_tbuf_retire vka_tbuf_retire_i4
#define vka_drv_memo_stats vka_drv_memo_stats_i4
#define vka_fsc_stats vka_fsc_stats_i4
#define vka_destroy_count_install vka_destroy_count_install_i4
#define vka_draw_prof vka_draw_prof_i4
#define vka_mesh_emu_on vka_mesh_emu_on_i4
#define vka_draw vka_draw_i4
#define vka_set_nvn2 vka_set_nvn2_i4
#define vka_nvn2 vka_nvn2_i4
#define vka_dispatch vka_dispatch_i4
#define vka_draw_stats vka_draw_stats_i4
#define vka_draw_destroy vka_draw_destroy_i4
#define placeholder placeholder_i4
#define vka_n_rp vka_n_rp_i4
#define vka_skip_line vka_skip_line_i4
#define VULKAN_NVN_DIRECT_SHADING_RATE_COMP_SPV VULKAN_NVN_DIRECT_SHADING_RATE_COMP_SPV_i4   // (the shading-rate shader's words, defined by the header it includes)
// The recording memos of this instance (vka_tex.c vka_tmemo): vka.h's prototypes first, then the calls redirected
#include "vka.h"
struct vka_tmemo; extern struct vka_tmemo *vka_tmemo_i4;   // (made with the worker: vka_tex.c vka_tmemo_i4_make)
VkImageView vka_tex_id_view_rec_m(struct vka_tmemo *M, int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled);
int vka_tex_id_pending_rec_m(struct vka_tmemo *M, int id, uint8_t dim);
int vka_tex_id_pending_rec_tm(struct vka_tmemo *M, int id, uint8_t dim, vka_tref *t);
VkImageView vka_tex_id_view_rec_tm(struct vka_tmemo *M, const vka_tref *t, int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled);
VkSampler vka_samp_id_rec_m(struct vka_tmemo *M, int id);
#define vka_tex_id_view_rec(...) vka_tex_id_view_rec_m(vka_tmemo_i4, __VA_ARGS__)
#define vka_tex_id_pending_rec(...) vka_tex_id_pending_rec_m(vka_tmemo_i4, __VA_ARGS__)
#define vka_tex_id_pending_rec_t(...) vka_tex_id_pending_rec_tm(vka_tmemo_i4, __VA_ARGS__)
#define vka_tex_id_view_rec_t(...) vka_tex_id_view_rec_tm(vka_tmemo_i4, __VA_ARGS__)
#define vka_samp_id_rec(...) vka_samp_id_rec_m(vka_tmemo_i4, __VA_ARGS__)
void vka_tex_pf_m(struct vka_tmemo *M, int id, uint8_t dim, int sid);   // (EglantinePS5, DM_VK_DRAW_PF: vka_draw_pf.h)
#define vka_tex_pf(...) vka_tex_pf_m(vka_tmemo_i4, __VA_ARGS__)
void vka_tex_feedback_m(struct vka_tmemo *M, vka_img *const *ims, const uint32_t *levels, int n);
int vka_tex_id_in_pass_m(struct vka_tmemo *M, int id);
#define vka_tex_feedback(...) vka_tex_feedback_m(vka_tmemo_i4, __VA_ARGS__)
#define vka_tex_id_in_pass(...) vka_tex_id_in_pass_m(vka_tmemo_i4, __VA_ARGS__)
// (EglantinePS5: the in-pass check and the target of a binding from this instance's memo, vka_tex.c "Null views and pass targets in the memo")
int vka_tex_id_in_pass_rec_m(struct vka_tmemo *M, int id, uint8_t dim);
int vka_tex_id_target_rec_m(struct vka_tmemo *M, int id, uint8_t dim);
#define vka_tex_id_in_pass_rec(...) vka_tex_id_in_pass_rec_m(vka_tmemo_i4, __VA_ARGS__)
#define vka_tex_id_target_rec(...) vka_tex_id_target_rec_m(vka_tmemo_i4, __VA_ARGS__)
#define VKA_BGEN_INST 4   // (EglantinePS5: this instance's number in its driver segment input generations, vka_draw.c bgen_new)
#define VKA_NO_ENC 1   // (stage 2: the instance records on a worker thread, into its own command buffers: no encoder ring)
#include "vka_draw.c"
