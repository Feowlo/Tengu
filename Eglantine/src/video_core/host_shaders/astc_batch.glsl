// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// EglantinePS5 (DM_VK_ASTC_BATCH, vk_nvn_direct_astc.cpp FlushBatch): one dispatch of the ASTC decoder
// (astc_decoder_texel.comp) or of a BC encoder (bc_encoder.comp, bc7_encoder.comp) over every level of a batch that
// takes the same program, where each level had a dispatch of its own. Included by those files when they are compiled
// with -DASTC_BATCH (host_shaders/CMakeLists.txt); without it they are what they were.
// A level is an entry of the table (renderer_vulkan/vk_nvn_direct_astc_batch.h): its first word is the dispatch's
// workgroup where the level's start, the second its workgroups a row, then what the level's own dispatch had in its
// push constants. The dispatch's workgroups are the levels' one after the other, folded into rows of batch_row: a
// workgroup finds its level from its index and runs as workgroup batch_group of the level's own dispatch did.

layout(binding = 3, std430) readonly restrict buffer BatchTable {
    uint batch_table[];
};

layout(push_constant) uniform BatchPushConstants {
    uint batch_first;  // the dispatch's first entry
    uint batch_count;  // its entries
    uint batch_row;    // its workgroups a row (the dispatch's x)
    uint batch_groups; // its workgroups: those past them (the last row's rest) do nothing
};

uvec2 batch_group; // this workgroup in its level's own dispatch
uint batch_entry;  // its level's entry: the first word
int batch_layer;   // the slot: the layer of the RGBA8 slots the level is decoded into

#ifdef ASTC_DIRECT
// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE, the encoders only): the dispatch's levels written straight into their images,
// each through a view of its level and layer with a texel a BC block (R32G32B32A32_UINT, or R32G32_UINT for the 8-byte
// blocks: the format is the view's, written without one), where the encode would put the block in the BC buffer for a
// copy. An entry's last word says which: 0 the buffer, else 1 + the level's view here (one for all of a workgroup).
// ASTC_DIRECT_VIEWS is vk_nvn_direct_astc_batch.h's DirectViews.
#define ASTC_DIRECT_VIEWS 24
layout(binding = 4) uniform writeonly restrict uimage2D direct_blocks[ASTC_DIRECT_VIEWS];
uint direct_view;
#endif

// The workgroup's level (entries of `words` words): false for a workgroup past the levels'
bool batch_find(const uint words)
{
    const uint group = gl_WorkGroupID.y * batch_row + gl_WorkGroupID.x;
    if (group >= batch_groups)
        return false;
    uint lo = batch_first;
    uint hi = batch_first + batch_count - 1u;
    while (lo < hi)
    {
        const uint mid = (lo + hi + 1u) >> 1u;
        if (batch_table[mid * words] <= group)
            lo = mid;
        else
            hi = mid - 1u;
    }
    batch_entry = lo * words;
    const uint local = group - batch_table[batch_entry];
    const uint row = batch_table[batch_entry + 1u];
    batch_group = uvec2(local % row, local / row);
    return true;
}
