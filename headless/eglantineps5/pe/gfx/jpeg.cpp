// EglantinePS5 - JPEG files as launcher images, through stb_image (private to this file).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG 1
#define STBI_NO_STDIO
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <stb_image.h>
#pragma GCC diagnostic pop

#include "pe/gfx/image.hpp"

#include <cstdio>

namespace pe::gfx
{

bool load_jpeg(const std::string &path, Image *image)
{
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
        return false;
    std::vector<std::uint8_t> bytes;
    std::uint8_t chunk[65536];
    for (std::size_t got; (got = std::fread(chunk, 1, sizeof(chunk), file)) > 0 && bytes.size() < (16u << 20);)
        bytes.insert(bytes.end(), chunk, chunk + got);
    std::fclose(file);
    int width = 0, height = 0, channels = 0;
    std::uint8_t *pixels =
        stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, &channels, 4);
    if (pixels == nullptr)
        return false;
    image->width = width;
    image->height = height;
    image->rgba.assign(pixels, pixels + static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    stbi_image_free(pixels);
    return true;
}

} // namespace pe::gfx
