// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// EglantinePS5: NVIDIA's NvRm interop in direct mode, between the front end (hle_nvn.c) and Lichii
// (core/nvn_hook.cpp). A game's video player (NVIDIA's multimedia library in the game's SDK) has
// the console's decoder write its frames into an NVN texture: it asks the texture for its NvRm
// surface (nvnTextureGetNvRmSurfaceNVX: size, format, layout, the nvmap handle of its pool and its
// offset there), maps that handle on its NVDEC and VIC channels, gives VIC an NvRm sync of the
// GPU's work (nvnSyncGetNvRmSyncNVX) and has the GPU wait for VIC's (nvnSyncInitializeFromNvRmSyncNVX).
// The NvRm syncs are objects of the game's own NvRm library: the conversions run the game's NVN
// driver's code for them (found by its lookup, nvn_hook.cpp), on a sync in that driver's layout.
//
// Kept out of nvn_direct.h, which is part of the shader translations' stamp: nothing here changes
// a translation.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Lichii's side. Any member may be NULL: the interop then answers as the console's driver does
/// when it cannot (no surface handle, a failed conversion).
typedef struct nvn_direct_nvrm {
    /// An nvmap handle of the game's nvdrv session over its pool memory [address, address + size)
    /// (guest addresses, page aligned), as the console's driver makes one for each pool; 0 on
    /// failure. nvmap_drop gives it back (the pool is finalized). VIC's writes through it reach
    /// nvn_direct_video_written.
    uint32_t (*nvmap_create)(void* context, uint64_t address, uint64_t size);
    void (*nvmap_drop)(void* context, uint32_t handle);
    /// Whether host1x syncpoint id has reached value (as the guest sees it).
    int (*syncpoint_reached)(void* context, uint32_t id, uint32_t value);
    /// The game's NVN driver's own function of name, 0 unknown (only the names
    /// NVN_DIRECT_NVRM_DRIVER_NAMES lists are looked up, when the game resolves them).
    uint64_t (*driver_function)(void* context, const char* name);
    void* context;
} nvn_direct_nvrm;

/// The NVN names whose calls run the driver's own code (the hook looks them up in the driver).
#define NVN_DIRECT_NVRM_GET_SYNC "nvnSyncGetNvRmSyncNVX"
#define NVN_DIRECT_NVRM_INIT_SYNC "nvnSyncInitializeFromNvRmSyncNVX"

/// Given once a boot, with nvn_direct_init (the struct is copied).
void nvn_direct_nvrm_init(const nvn_direct_nvrm* nvrm);

/// A guest call the NVN call this thread just ran owes the game (as nvn_direct_guest_call, with a
/// stack copy and its own result): the hook runs function with x0-x3 once the call returns, with
/// stack_bytes of stack copied below the guest's stack pointer first (x[i] for each bit i of
/// stack_args is that copy's guest address), and hands the caller x0 as result says:
/// NVN_DIRECT_NVRM_RESULT_CALL the NVN call's own, _GUEST the guest function's, _DONE
/// nvn_direct_nvrm_call_done's.
#define NVN_DIRECT_NVRM_STACK 64
enum { NVN_DIRECT_NVRM_RESULT_CALL = 0, NVN_DIRECT_NVRM_RESULT_GUEST = 1, NVN_DIRECT_NVRM_RESULT_DONE = 2 };
typedef struct nvn_direct_nvrm_call {
    uint64_t function;
    uint64_t x[4];
    uint32_t stack_bytes, stack_args, result, done_kind;
    uint64_t done_arg;
    uint8_t stack[NVN_DIRECT_NVRM_STACK];
} nvn_direct_nvrm_call;

/// 1 and *call when the calling thread's last NVN call owes one (it is owed no longer), else 0.
int nvn_direct_nvrm_call_take(nvn_direct_nvrm_call* call);

/// A call with NVN_DIRECT_NVRM_RESULT_DONE returned x0, its stack copy as the guest function left
/// it (bytes of stack): what the NVN call's caller gets as x0. Runs on the calling guest thread.
uint64_t nvn_direct_nvrm_call_done(uint32_t kind, uint64_t arg, uint64_t x0, const uint8_t* stack,
                                   uint32_t bytes);

/// A video engine (VIC) wrote guest memory [address, address + size) through a pool's nvmap
/// handle: the textures over it are uploaded again, as after a CPU write. Any thread.
void nvn_direct_video_written(uint64_t address, uint64_t size);

/// The host is about to fill guest memory [address, address + size), and calls
/// nvn_direct_cpu_written over the same range once it did: the pages' write tracking is taken off
/// in one step (nvn_tracking.c). Any thread.
void nvn_direct_host_fill_begin(uint64_t address, uint64_t size);

#ifdef __cplusplus
}
#endif
