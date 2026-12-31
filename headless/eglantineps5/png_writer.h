// SPDX-License-Identifier: GPL-3.0-or-later
// miniz's PNG writer (third_party/miniz, linked for the save data's zips). Declared here rather
// than through miniz.h, whose zlib names would meet the emulator's own.
#pragma once
#include <cstddef>

extern "C" void* tdefl_write_image_to_png_file_in_memory_ex(const void* image, int width, int height, int channels,
                                                            std::size_t* length, unsigned int level, int flip);
extern "C" void mz_free(void* address);
