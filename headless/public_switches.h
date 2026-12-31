// SPDX-License-Identifier: GPL-3.0-or-later
// (EglantinePS5) env.txt in a published build: the switches that look into a running game (dumps of its programs,
// memory and draws, traces of its calls, switches changed while it runs) are for test builds alone. Every other one
// is read as before.
#pragma once
#include <string_view>

namespace Eden::PublicSwitches {
inline bool Allowed([[maybe_unused]] std::string_view name) {
#ifndef MKW_DIAGNOSTIC_INPUT
    for (const std::string_view start :
         {"DM_VK_DISPATCH_LOOK", "DM_VK_DISPATCH_RING", "DM_VK_DRAW_HIDE", "DM_VK_DRAW_TRACE", "DM_VK_GS_DUMP", "DM_VK_NANSCAN",
          "DM_VK_PASS_DUMP", "DM_VK_POOL_DUMP", "DM_VK_RTDUMP", "DM_NVN_GUEST_DUMP", "DM_NVN_GUEST_TRACE", "EDEN_BREAK_MODULE", "EDEN_DUMP_SPIRV",
          "EDEN_JIT_CODE_DUMP", "EDEN_LIVE_SWITCHES", "EDEN_NVN_HISTORY_TRACE", "EDEN_NX2_CRASH_DUMP", "EDEN_NX2_DEBUG_DIR", "EDEN_NX2_DEBUG_SERVER",
          "EDEN_NX2_DUMP", "EDEN_NX2_FRAME_DUMP", "EDEN_NX2_MESH_EMULATION_DUMP", "EDEN_NX2_MME_DUMP",
          "EDEN_NX2_PB_DUMP", "EDEN_NX2_SHADER_DUMP", "EDEN_NX2_TEXTURE_DUMP", "EDEN_NX2_VDEC_DUMP", "EDEN_NX2_VDEC_TRACE",
          "EDEN_SPACE_DO", "EDEN_WAIT_TRACE"})
        if (name.starts_with(start)) return false;
#endif
    return true;
}
} // namespace Eden::PublicSwitches
