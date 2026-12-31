// EglantinePS5 - RGBA images for textures: TGA files, box downsampling, and the resizing and
// blurring of a game's background art.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pe::gfx
{

struct Image
{
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba; // straight alpha, top row first
    bool empty() const
    {
        return width <= 0 || height <= 0;
    }
};

// Reads an uncompressed true-colour TGA (24 or 32 bit, either row order): the
// format of the launcher's own art and of the covers extracted from games.
bool load_tga(const std::string &path, Image *image);

// Reads a JPEG (jpeg.cpp).
bool load_jpeg(const std::string &path, Image *image);

// The app's background picture as the pages show it: blurred, its bright parts brought down until
// white text on the brightest of them keeps 4.5:1 (kSoftLuminance), the darker ones and the
// colours left nearly as they are.
inline constexpr float kSoftLuminance = 0.16f; // the brightest it gets (relative luminance)
Image soft_backdrop(const Image &picture);

// Two blurred copies of a picture in one small one, for paint that melts at its sides (draw_list.hpp PictureLook): the
// upper half a little blurred, the lower one until only colours are left.
Image blur_pair(const Image &picture);

// Half the size in each direction, averaging 2x2 blocks (alpha-weighted).
Image halve(const Image &image);

// Writes an uncompressed TGA, top row first: 24-bit (alpha dropped) or 32-bit. The file is
// written beside the path first and renamed, so a reader never sees half of it.
bool save_tga(const std::string &path, const Image &image, bool alpha = false);

// The picture cut at its middle to the shape of width x height and scaled to it (area average
// when smaller, bilinear when larger): a game's art filling the screen.
Image fill_resize(const Image &image, int width, int height);

// A background made from a square cover, for a game without wide art: the cover filling the
// shape, blurred until no detail (or pixel) of it is left, darkened toward the menu's text and
// kept in its own colours. Small (the blur leaves nothing a larger copy would show); the GPU
// stretches it over the screen.
Image blurred_backdrop(const Image &cover, int width = 640, int height = 360);

} // namespace pe::gfx
