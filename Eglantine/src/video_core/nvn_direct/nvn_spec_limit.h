// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EglantinePS5: the most scratch memory a translation made ahead of its draw may take (nvn_direct_shader_source::scratch_limit).
// DM_VK_SPEC_SCRATCH_MIB (live, default 256; 0: no limit). A game's pixel shaders of 154-520 KiB of code (0.56-1.84 million SPIR-V words)
// took 0.8-5 GiB and 5-40 s each, two at a time, for a translation that was always over SPEC_MAX_WORDS and put away; the driver compiling
// large vertex shaders beside them found no memory, and 2 of 9 first starts ended there. No translation of these stages that was kept
// took 100 MiB (19 games, 2026-12-29). Compute shaders have a larger bound of their own (DM_VK_SPEC_CS_MAX_WORDS) and no limit here.
static size_t spec_scratch_limit(int stage) {
    const int most = stage == 5 ? 0 : VKA_ENV("DM_VK_SPEC_SCRATCH_MIB", 256);
    return most > 0 ? (size_t)most << 20 : 0;
}
