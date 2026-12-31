// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/common_types.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys::SystemArchive {

VirtualFile SynthesizeSystemArchive(u64 title_id);

// The Switch 2's Mii model archive, 0400000000000849, from the Switch 1 one's RomFS (null when not installed). Made once.
constexpr u64 MiiModelId = 0x0100000000000802;
constexpr u64 Nx2MiiModelId = 0x0400000000000849;
VirtualFile SynthesizeNx2MiiModel(const VirtualFile& nx_romfs);

} // namespace FileSys::SystemArchive
