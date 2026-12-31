// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: MIT

#pragma once

#include <vector>

#include "common/common_types.h"

namespace Tegra::Texture::ASTC {

/// The tables of host_shaders/astc_decoder_texel.comp (its lut[] buffer), one 32-bit word an entry:
/// the fixed tables at the shader's LUT_* offsets, then the partition table of each 2D block size
/// (a byte a texel for the 1024 seeds, four to a word).
std::vector<u32> MakeDecoderLuts();

/// Where MakeDecoderLuts' words hold the partition table of a block size (the shader's
/// partition_base); 0 for a size that is not one of ASTC's 14.
u32 DecoderPartitionBase(u32 block_width, u32 block_height);

} // namespace Tegra::Texture::ASTC
