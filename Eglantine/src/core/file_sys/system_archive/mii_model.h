// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys::SystemArchive {

VirtualDir MiiModel();

// The Switch 2's counterpart of MiiModel, 0400000000000849 (nn::mii in a Switch 2 title mounts it and opens
// OunceTexture*.dat and Shape*.dat). Made from the files of an installed Switch 1 MiiModel (0100000000000802) when
// there is one; blank textures and shapes, as MiiModel's, for null.
VirtualDir MiiModelNx2(const VirtualDir& nx);

} // namespace FileSys::SystemArchive
