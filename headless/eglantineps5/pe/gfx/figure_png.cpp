// EglantinePS5 - PNG pictures inside a figure, through stb_image (private to this file).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG 1
#define STBI_NO_STDIO
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <stb_image.h>
#pragma GCC diagnostic pop

#include "pe/gfx/figure_file.hpp"

#include <climits>

namespace pe::gfx
{

bool read_png(std::span<const std::uint8_t> bytes, int most, Image *image)
{
    *image = Image{};
    int width = 0, height = 0, channels = 0;
    if (bytes.empty() || bytes.size() > static_cast<std::size_t>(INT_MAX))
        return false;
    const int size = static_cast<int>(bytes.size());
    // The size first: nothing is unpacked for a picture that is too large.
    if (!stbi_info_from_memory(bytes.data(), size, &width, &height, &channels) || width <= 0 || height <= 0 ||
        width > most || height > most)
        return false;
    std::uint8_t *pixels = stbi_load_from_memory(bytes.data(), size, &width, &height, &channels, 4);
    if (pixels == nullptr)
        return false;
    image->width = width;
    image->height = height;
    image->rgba.assign(pixels, pixels + static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    stbi_image_free(pixels);
    return true;
}

} // namespace pe::gfx
