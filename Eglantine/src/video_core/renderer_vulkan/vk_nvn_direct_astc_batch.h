// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// EglantinePS5 (DM_VK_ASTC_BATCH): the plan of a batch of small ASTC levels (vk_nvn_direct_astc.cpp FlushBatch): which
// dispatches decode and encode them, the table those dispatches read (host_shaders/astc_batch.glsl), where each level's
// BC blocks go in the slots' buffer and the copies from there into the images. Nothing here touches Vulkan, so a test
// on another driver (lavapipe) plans with the same code the host records from.

#include <algorithm>
#include <cstdint>
#include <vector>

namespace Vulkan::AstcBatch {

/// astc_decoder_texel.comp's entry (ASTC_BATCH): the first workgroup, the workgroups a row, texel_end x and y,
/// block_size, x_shift, block_height, block_height_mask, native_tiling, partition_base, the level's first and end
/// 16 bytes in the bound buffer, its slot; three words unused.
constexpr uint32_t DecodeWords = 16;
/// bc_encoder.comp's and bc7_encoder.comp's: the first workgroup, the workgroups a row, width, height, the target
/// (bc3), out_offset (8 bytes), the slot; then (ASTC_DIRECT) 0, or 1 + the level's view in its dispatch's array.
constexpr uint32_t EncodeWords = 8;
/// A GOB row is 512 bytes (GobShift): a level's block_size is gobs_x << (GobShift + block_height_log2).
constexpr uint32_t GobShift = 9;
/// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE): the views a direct encode dispatch binds (astc_batch.glsl's
/// ASTC_DIRECT_VIEWS, its binding 4): levels written through their views go in dispatches of at most this many.
constexpr uint32_t DirectViews = 24;

/// A level waiting in a slot, as the plan needs it.
struct Level {
    bool decode;              ///< its decode is the batch's (false: decoded into its slot already, or transcoded)
    bool encode;              ///< its encode is the batch's (false: transcoded: its BC blocks are in its slot already)
    uint32_t decoder;         ///< the decode program (its levels go in one dispatch)
    uint32_t group_side;      ///< the program's blocks a workgroup side (1 or 2)
    uint64_t source;          ///< the buffer of its ASTC blocks (a handle): one dispatch reads one buffer
    uint64_t source_offset;   ///< its blocks there (a multiple of 16)
    uint64_t source_size;
    uint32_t width, height;
    uint32_t block_width, block_height, block_height_log2, gobs_x, native_tiling, partition_base;
    uint32_t encoder;         ///< the encode program
    uint32_t target;          ///< nvn_direct_astc_level::bc3's low byte
    uint32_t target_bytes;    ///< a BC block's bytes (8 or 16)
    uint32_t slot;            ///< the RGBA8 layer it is decoded into, and its region of the BC buffer
    uint64_t image;           ///< the image it is copied into (a handle), its level and layer
    uint32_t level, layer;
    /// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE): a view of its level and layer with a texel a block (a handle; 0: none),
    /// through which its encode writes the BC blocks straight into the image instead of the BC buffer: no copy
    uint64_t view = 0;
};

/// A dispatch over the entries [first, first + count) of the table (in entries of its program's words): groups
/// workgroups, folded into rows of row (the dispatch is row x rows x 1). An encode dispatch that writes levels
/// through their views binds Plan::views [views_first, views_first + views_count) (none: it writes the BC buffer only).
struct Dispatch {
    uint32_t program;
    uint64_t source;
    uint32_t first, count, row, rows, groups;
    uint32_t views_first = 0, views_count = 0;
};

/// A copy region: bytes from offset in the BC buffer, layers of level from layer on.
struct Region {
    uint64_t offset;
    uint32_t row_length, image_height;
    uint32_t level, layer, layers;
    uint32_t width, height;
};

/// A copy call into one image: regions [first, first + count) of Plan::regions.
struct Copy {
    uint64_t image;
    uint32_t first, count;
};

struct Plan {
    std::vector<uint32_t> table;      ///< the decode entries, then the encode entries
    uint32_t encode_first = 0;        ///< the first encode entry, in EncodeWords units
    std::vector<Dispatch> decodes;
    std::vector<Dispatch> encodes;
    std::vector<uint64_t> out_offset; ///< each level's BC blocks in the BC buffer (bytes)
    std::vector<Region> regions;
    std::vector<Copy> copies;
    uint32_t decode_groups = 0, encode_groups = 0; ///< all the dispatches' workgroups
    std::vector<uint8_t> direct;      ///< each level: written through its view (no copy)
    std::vector<uint64_t> views;      ///< the direct encode dispatches' views, in their order
    uint32_t direct_levels = 0;
};

inline uint32_t DivCeil(uint32_t a, uint32_t b) {
    return (a + b - 1) / b;
}

/// The plan of levels (in the order they were recorded). slot_bytes: a slot's region of the BC buffer (a level that
/// was transcoded has its blocks at slot * slot_bytes; when one has, every level keeps that place, else the levels'
/// blocks are packed one after the other, 16-byte aligned, so the layers of a level that follow each other in the
/// list are one region). max_row: the dispatches' widest row (maxComputeWorkGroupCount[0]). copy_batch: the levels of
/// an image that follow each other in the list go in one copy call (DM_VK_UPLOAD_COPY_BATCH), max_regions at most.
/// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE) max_views: at most this many levels a direct encode dispatch (0: every level
/// is copied); a level with a view that is encoded here (not transcoded) and whose level and layer of its image no
/// other level of the list writes is written through its view: no place in the BC buffer, no copy. (Two writes of one
/// level and layer keep the order the copies give them: both are copied.)
inline void MakePlan(const std::vector<Level>& levels, uint64_t slot_bytes, uint32_t max_row, bool copy_batch,
                     uint32_t max_regions, Plan& plan, uint32_t max_views = 0) {
    plan.table.clear();
    plan.decodes.clear();
    plan.encodes.clear();
    plan.out_offset.assign(levels.size(), 0);
    plan.regions.clear();
    plan.copies.clear();
    plan.decode_groups = 0;
    plan.encode_groups = 0;
    plan.views.clear();
    plan.direct_levels = 0;
    const uint32_t n = static_cast<uint32_t>(levels.size());
    // The levels written through their views
    plan.direct.assign(n, 0);
    for (uint32_t i = 0; i < n && max_views != 0; ++i) {
        const Level& l = levels[i];
        if (l.view == 0 || !l.encode) {
            continue;
        }
        bool alone = true;
        for (uint32_t j = 0; j < n && alone; ++j) {
            alone = j == i || levels[j].image != l.image || levels[j].level != l.level || levels[j].layer != l.layer;
        }
        plan.direct[i] = alone ? 1 : 0;
        plan.direct_levels += alone ? 1 : 0;
    }
    // The BC blocks' places
    const bool slotted = std::any_of(levels.begin(), levels.end(), [](const Level& l) { return !l.encode; });
    uint64_t packed = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const Level& l = levels[i];
        if (slotted) {
            plan.out_offset[i] = slot_bytes * l.slot;
            continue;
        }
        if (plan.direct[i]) {
            continue;
        }
        plan.out_offset[i] = packed;
        const uint64_t bytes = uint64_t{DivCeil(l.width, 4)} * DivCeil(l.height, 4) * l.target_bytes;
        packed += (bytes + 15) & ~uint64_t{15};
    }
    // A dispatch for each program (and input buffer), in the order the first level of each came; its levels in theirs
    std::vector<uint32_t> order;
    order.reserve(n);
    const auto group = [&](bool decode, std::vector<Dispatch>& dispatches) {
        order.clear();
        dispatches.clear();
        std::vector<bool> taken(n, false);
        for (uint32_t i = 0; i < n; ++i) {
            const Level& l = levels[i];
            if (taken[i] || !(decode ? l.decode : l.encode)) {
                continue;
            }
            const uint32_t program = decode ? l.decoder : l.encoder;
            const uint64_t source = decode ? l.source : 0;
            Dispatch dispatch{program, source, static_cast<uint32_t>(order.size()), 0, 0, 0, 0};
            for (uint32_t j = i; j < n; ++j) {
                const Level& m = levels[j];
                if (taken[j] || !(decode ? m.decode : m.encode) || (decode ? m.decoder : m.encoder) != program ||
                    (decode ? m.source : 0) != source) {
                    continue;
                }
                taken[j] = true;
                order.push_back(j);
                ++dispatch.count;
            }
            dispatches.push_back(dispatch);
        }
    };
    // The decode entries
    group(true, plan.decodes);
    const std::vector<uint32_t> decode_order = order;
    plan.table.assign(decode_order.size() * DecodeWords, 0);
    for (Dispatch& dispatch : plan.decodes) {
        uint32_t groups = 0;
        for (uint32_t k = dispatch.first; k < dispatch.first + dispatch.count; ++k) {
            const Level& l = levels[decode_order[k]];
            const uint32_t blocks_x = DivCeil(l.width, l.block_width);
            const uint32_t blocks_y = DivCeil(l.height, l.block_height);
            const uint32_t row = DivCeil(blocks_x, l.group_side);
            const uint32_t x_shift = GobShift + l.block_height_log2;
            uint32_t* const e = &plan.table[k * DecodeWords];
            e[0] = groups;
            e[1] = row;
            e[2] = l.width;
            e[3] = l.height;
            e[4] = static_cast<uint32_t>(uint64_t{l.gobs_x} << x_shift);
            e[5] = x_shift;
            e[6] = l.block_height_log2;
            e[7] = (1U << l.block_height_log2) - 1;
            e[8] = l.native_tiling;
            e[9] = l.partition_base;
            e[10] = static_cast<uint32_t>(l.source_offset / 16);
            e[11] = static_cast<uint32_t>((l.source_offset + l.source_size) / 16);
            e[12] = l.slot;
            groups += row * DivCeil(blocks_y, l.group_side);
        }
        dispatch.groups = groups;
        dispatch.row = std::max(1U, std::min(groups, max_row));
        dispatch.rows = DivCeil(groups, dispatch.row);
        plan.decode_groups += groups;
    }
    // The encode entries, after them (a decode entry is two encode entries' words)
    plan.encode_first = static_cast<uint32_t>(decode_order.size()) * (DecodeWords / EncodeWords);
    group(false, plan.encodes);
    // (DM_VK_ASTC_DIRECT_WRITE: an encoder's levels cut into dispatches of at most max_views levels written through
    // their views, in the same order: each dispatch binds its own views)
    if (plan.direct_levels != 0) {
        std::vector<Dispatch> cut;
        for (const Dispatch& dispatch : plan.encodes) {
            Dispatch part{dispatch.program, dispatch.source, dispatch.first, 0, 0, 0, 0};
            uint32_t views = 0;
            for (uint32_t k = dispatch.first; k < dispatch.first + dispatch.count; ++k) {
                if (plan.direct[order[k]] && views == max_views) {
                    cut.push_back(part);
                    part = Dispatch{dispatch.program, dispatch.source, k, 0, 0, 0, 0};
                    views = 0;
                }
                views += plan.direct[order[k]];
                ++part.count;
            }
            cut.push_back(part);
        }
        plan.encodes = std::move(cut);
    }
    plan.table.resize(plan.table.size() + order.size() * EncodeWords, 0);
    for (Dispatch& dispatch : plan.encodes) {
        dispatch.first += plan.encode_first;
        dispatch.views_first = static_cast<uint32_t>(plan.views.size());
        uint32_t groups = 0;
        for (uint32_t k = dispatch.first; k < dispatch.first + dispatch.count; ++k) {
            const uint32_t i = order[k - plan.encode_first];
            const Level& l = levels[i];
            const uint32_t row = DivCeil(DivCeil(l.width, 4), 8);
            uint32_t* const e = &plan.table[k * EncodeWords];
            e[0] = groups;
            e[1] = row;
            e[2] = l.width;
            e[3] = l.height;
            e[4] = l.target;
            e[5] = static_cast<uint32_t>(plan.out_offset[i] / 8);
            e[6] = l.slot;
            if (plan.direct[i]) {
                plan.views.push_back(l.view);
                e[7] = ++dispatch.views_count;
            }
            groups += row * DivCeil(DivCeil(l.height, 4), 8);
        }
        dispatch.groups = groups;
        dispatch.row = std::max(1U, std::min(groups, max_row));
        dispatch.rows = DivCeil(groups, dispatch.row);
        plan.encode_groups += groups;
    }
    // The copies of the levels not written through a view: the levels of an image that follow each other in one call,
    // a region each, or one region for the layers of a level that follow each other in the list and in the buffer;
    // never two regions of one level and layer in a call
    std::vector<uint32_t> copied;
    copied.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
        if (!plan.direct[i]) {
            copied.push_back(i);
        }
    }
    const uint32_t m = static_cast<uint32_t>(copied.size());
    for (uint32_t c = 0; c < m;) {
        const uint64_t image = levels[copied[c]].image;
        Copy copy{image, static_cast<uint32_t>(plan.regions.size()), 0};
        do {
            const uint32_t i = copied[c];
            const Level& l = levels[i];
            const uint32_t bc_x = DivCeil(l.width, 4);
            const uint32_t bc_y = DivCeil(l.height, 4);
            const uint64_t layer_bytes = uint64_t{bc_x} * bc_y * l.target_bytes;
            if (copy.count != 0) {
                Region& last = plan.regions.back();
                if (copy_batch && last.level == l.level && last.layer + last.layers == l.layer &&
                    last.width == l.width && last.height == l.height &&
                    last.offset + layer_bytes * last.layers == plan.out_offset[i]) {
                    ++last.layers;
                    ++c;
                    continue;
                }
            }
            plan.regions.push_back(Region{plan.out_offset[i], bc_x * 4, bc_y * 4, l.level, l.layer, 1, l.width, l.height});
            ++copy.count;
            ++c;
        } while (copy_batch && c < m && copy.count < max_regions && levels[copied[c]].image == image &&
                 std::none_of(plan.regions.begin() + copy.first, plan.regions.end(), [&](const Region& r) {
                     const Level& next = levels[copied[c]];
                     return r.level == next.level && next.layer >= r.layer && next.layer < r.layer + r.layers;
                 }));
        plan.copies.push_back(copy);
    }
}

} // namespace Vulkan::AstcBatch
