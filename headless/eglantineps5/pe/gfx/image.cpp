// EglantinePS5 - RGBA images for textures: TGA files, box downsampling, and the resizing and
// blurring of a game's background art.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/image.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <cstdio>

namespace pe::gfx
{

bool load_tga(const std::string &path, Image *image)
{
    *image = Image{};
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
        return false;
    unsigned char header[18]{};
    bool ok = std::fread(header, 1, sizeof(header), file) == sizeof(header);
    const int width = header[12] | (header[13] << 8);
    const int height = header[14] | (header[15] << 8);
    const int bytes = header[16] / 8;
    // No colour map, uncompressed true colour, at most 8192 pixels a side.
    ok = ok && header[1] == 0 && header[2] == 2 && (bytes == 3 || bytes == 4) && width > 0 &&
         height > 0 && width <= 8192 && height <= 8192;
    ok = ok && std::fseek(file, header[0], SEEK_CUR) == 0; // image ID field
    std::vector<std::uint8_t> raw;
    if (ok)
    {
        raw.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                   static_cast<std::size_t>(bytes));
        ok = std::fread(raw.data(), 1, raw.size(), file) == raw.size();
    }
    std::fclose(file);
    if (!ok)
        return false;

    const bool top_first = (header[17] & 0x20) != 0;
    image->width = width;
    image->height = height;
    image->rgba.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    for (int y = 0; y < height; ++y)
    {
        const int source_row = top_first ? y : height - 1 - y;
        const std::uint8_t *in =
            raw.data() + static_cast<std::size_t>(source_row) * static_cast<std::size_t>(width) *
                             static_cast<std::size_t>(bytes);
        std::uint8_t *out =
            image->rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4;
        for (int x = 0; x < width; ++x, in += bytes, out += 4)
        {
            out[0] = in[2];
            out[1] = in[1];
            out[2] = in[0];
            out[3] = bytes == 4 ? in[3] : 255;
        }
    }
    return true;
}

Image halve(const Image &image)
{
    Image result;
    result.width = image.width / 2;
    result.height = image.height / 2;
    if (result.empty())
        return Image{};
    result.rgba.resize(static_cast<std::size_t>(result.width) *
                       static_cast<std::size_t>(result.height) * 4);
    const std::size_t stride = static_cast<std::size_t>(image.width) * 4;
    for (int y = 0; y < result.height; ++y)
    {
        const std::uint8_t *row = image.rgba.data() + static_cast<std::size_t>(y) * 2 * stride;
        std::uint8_t *out =
            result.rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(result.width) * 4;
        for (int x = 0; x < result.width; ++x, out += 4)
        {
            const std::uint8_t *block[4] = {row + static_cast<std::size_t>(x) * 8,
                                            row + static_cast<std::size_t>(x) * 8 + 4,
                                            row + stride + static_cast<std::size_t>(x) * 8,
                                            row + stride + static_cast<std::size_t>(x) * 8 + 4};
            unsigned alpha = 0;
            unsigned color[3] = {0, 0, 0};
            for (const std::uint8_t *pixel : block)
            {
                alpha += pixel[3];
                for (int channel = 0; channel < 3; ++channel)
                    color[channel] += static_cast<unsigned>(pixel[channel]) * pixel[3];
            }
            for (int channel = 0; channel < 3; ++channel)
                out[channel] =
                    static_cast<std::uint8_t>(alpha != 0 ? (color[channel] + alpha / 2) / alpha : 0);
            out[3] = static_cast<std::uint8_t>((alpha + 2) / 4);
        }
    }
    return result;
}

bool save_tga(const std::string &path, const Image &image, bool alpha)
{
    if (image.empty() || image.width > 65535 || image.height > 65535 ||
        image.rgba.size() != static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4)
        return false;
    const int bytes = alpha ? 4 : 3;
    const unsigned char header[18] = {0,
                                      0,
                                      2,
                                      0,
                                      0,
                                      0,
                                      0,
                                      0,
                                      0,
                                      0,
                                      0,
                                      0,
                                      static_cast<unsigned char>(image.width & 0xff),
                                      static_cast<unsigned char>(image.width >> 8),
                                      static_cast<unsigned char>(image.height & 0xff),
                                      static_cast<unsigned char>(image.height >> 8),
                                      static_cast<unsigned char>(bytes * 8),
                                      static_cast<unsigned char>(alpha ? 0x28 : 0x20)};
    const std::string staged = path + ".new";
    std::FILE *file = std::fopen(staged.c_str(), "wb");
    if (file == nullptr)
        return false;
    bool ok = std::fwrite(header, 1, sizeof(header), file) == sizeof(header);
    std::vector<std::uint8_t> row(static_cast<std::size_t>(image.width) * bytes);
    for (int y = 0; ok && y < image.height; ++y)
    {
        const std::uint8_t *in = image.rgba.data() + static_cast<std::size_t>(y) * image.width * 4;
        std::uint8_t *out = row.data();
        for (int x = 0; x < image.width; ++x, in += 4, out += bytes)
        {
            out[0] = in[2];
            out[1] = in[1];
            out[2] = in[0];
            if (alpha)
                out[3] = in[3];
        }
        ok = std::fwrite(row.data(), 1, row.size(), file) == row.size();
    }
    ok = std::fclose(file) == 0 && ok;
    if (!ok || std::rename(staged.c_str(), path.c_str()) != 0)
    {
        (void)std::remove(staged.c_str());
        return false;
    }
    return true;
}

namespace
{

// Floating-point RGBA (alpha premultiplied) for the filters below.
struct Plane
{
    int width = 0;
    int height = 0;
    std::vector<float> data; // 4 per pixel
    float *at(int x, int y)
    {
        return data.data() + (static_cast<std::size_t>(y) * width + x) * 4;
    }
};

Plane to_plane(const Image &image, int x0, int y0, int width, int height)
{
    Plane plane{width, height, std::vector<float>(static_cast<std::size_t>(width) * height * 4)};
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            const std::uint8_t *in = image.rgba.data() + (static_cast<std::size_t>(y + y0) * image.width + x + x0) * 4;
            float *out = plane.at(x, y);
            const float a = in[3] / 255.0f;
            for (int c = 0; c < 3; ++c)
                out[c] = in[c] / 255.0f * a;
            out[3] = a;
        }
    return plane;
}

// A tiny ordered dither (half a step at most) against bands in smooth gradients.
float dither(int x, int y)
{
    static constexpr float kBayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    return (kBayer[y & 3][x & 3] + 0.5f) / 16.0f - 0.5f;
}

Image to_image(Plane &plane, bool dithered)
{
    Image image;
    image.width = plane.width;
    image.height = plane.height;
    image.rgba.resize(static_cast<std::size_t>(plane.width) * plane.height * 4);
    for (int y = 0; y < plane.height; ++y)
        for (int x = 0; x < plane.width; ++x)
        {
            const float *in = plane.at(x, y);
            std::uint8_t *out = image.rgba.data() + (static_cast<std::size_t>(y) * plane.width + x) * 4;
            const float a = std::clamp(in[3], 0.0f, 1.0f);
            const float noise = dithered ? dither(x, y) : 0.0f;
            for (int c = 0; c < 3; ++c)
            {
                const float value = a > 0.0f ? in[c] / a : 0.0f;
                out[c] = static_cast<std::uint8_t>(std::clamp(value * 255.0f + 0.5f + noise, 0.0f, 255.0f));
            }
            out[3] = static_cast<std::uint8_t>(a * 255.0f + 0.5f);
        }
    return image;
}

// One direction of a resize: each output pixel the average of the source span it covers (a
// smaller picture), or the two source pixels around its centre (a larger one).
Plane resize_axis(const Plane &in, int size, bool horizontal)
{
    const int from = horizontal ? in.width : in.height;
    const int across = horizontal ? in.height : in.width;
    Plane out{horizontal ? size : in.width, horizontal ? in.height : size,
              std::vector<float>(static_cast<std::size_t>(size) * across * 4)};
    const double scale = static_cast<double>(from) / size;
    for (int i = 0; i < size; ++i)
    {
        // Which source pixels, with what weight.
        std::vector<std::pair<int, float>> taps;
        if (scale > 1.0)
        {
            const double a = i * scale, b = (i + 1) * scale;
            for (int s = static_cast<int>(a); s < from && s < b; ++s)
            {
                const double weight = std::min<double>(b, s + 1) - std::max<double>(a, s);
                if (weight > 0.0)
                    taps.emplace_back(s, static_cast<float>(weight / scale));
            }
        }
        else
        {
            const double centre = (i + 0.5) * scale - 0.5;
            const int s0 = std::clamp(static_cast<int>(std::floor(centre)), 0, from - 1);
            const int s1 = std::min(s0 + 1, from - 1);
            const float t = static_cast<float>(std::clamp(centre - s0, 0.0, 1.0));
            taps.emplace_back(s0, 1.0f - t);
            taps.emplace_back(s1, t);
        }
        for (int j = 0; j < across; ++j)
        {
            float sum[4] = {0, 0, 0, 0};
            for (const auto &[s, weight] : taps)
            {
                const float *p = in.data.data() +
                                 (horizontal ? (static_cast<std::size_t>(j) * in.width + s)
                                             : (static_cast<std::size_t>(s) * in.width + j)) *
                                     4;
                for (int c = 0; c < 4; ++c)
                    sum[c] += p[c] * weight;
            }
            float *o = out.data.data() +
                       (horizontal ? (static_cast<std::size_t>(j) * size + i) : (static_cast<std::size_t>(i) * in.width + j)) *
                           4;
            for (int c = 0; c < 4; ++c)
                o[c] = sum[c];
        }
    }
    return out;
}

Plane resize(const Plane &in, int width, int height)
{
    return resize_axis(resize_axis(in, width, true), height, false);
}

// A box blur of `radius` pixels each way, the edges held: three of them are close to a Gaussian.
void box_blur(Plane &plane, int along, int across)
{
    std::vector<float> line;
    for (int pass = 0; pass < 2; ++pass)
    {
        const bool horizontal = pass == 0;
        const int radius = horizontal ? along : across;
        const int length = horizontal ? plane.width : plane.height;
        const int lines = horizontal ? plane.height : plane.width;
        line.resize(static_cast<std::size_t>(length) * 4);
        for (int l = 0; l < lines; ++l)
        {
            const auto pixel = [&](int i) { return horizontal ? plane.at(i, l) : plane.at(l, i); };
            for (int i = 0; i < length; ++i)
                std::copy_n(pixel(i), 4, line.data() + static_cast<std::size_t>(i) * 4);
            float sum[4] = {0, 0, 0, 0};
            for (int k = -radius; k <= radius; ++k)
                for (int c = 0; c < 4; ++c)
                    sum[c] += line[static_cast<std::size_t>(std::clamp(k, 0, length - 1)) * 4 + c];
            const float scale = 1.0f / static_cast<float>(2 * radius + 1);
            for (int i = 0; i < length; ++i)
            {
                float *out = pixel(i);
                for (int c = 0; c < 4; ++c)
                    out[c] = sum[c] * scale;
                const int leaving = std::clamp(i - radius, 0, length - 1);
                const int entering = std::clamp(i + radius + 1, 0, length - 1);
                for (int c = 0; c < 4; ++c)
                    sum[c] += line[static_cast<std::size_t>(entering) * 4 + c] - line[static_cast<std::size_t>(leaving) * 4 + c];
            }
        }
    }
}

void box_blur(Plane &plane, int radius)
{
    box_blur(plane, radius, radius);
}

// The middle of the picture with the shape of width x height.
void crop_to(const Image &image, int width, int height, int *x0, int *y0, int *w, int *h)
{
    *w = image.width;
    *h = image.height;
    if (static_cast<long long>(image.width) * height > static_cast<long long>(image.height) * width)
        *w = std::max(1, static_cast<int>(static_cast<long long>(image.height) * width / height));
    else
        *h = std::max(1, static_cast<int>(static_cast<long long>(image.width) * height / width));
    *x0 = (image.width - *w) / 2;
    *y0 = (image.height - *h) / 2;
}

} // namespace

Image fill_resize(const Image &image, int width, int height)
{
    if (image.empty() || width <= 0 || height <= 0)
        return Image{};
    int x0, y0, w, h;
    crop_to(image, width, height, &x0, &y0, &w, &h);
    Plane plane = to_plane(image, x0, y0, w, h);
    if (w != width || h != height)
        plane = resize(plane, width, height);
    return to_image(plane, false);
}

Image blurred_backdrop(const Image &cover, int width, int height)
{
    if (cover.empty() || width <= 0 || height <= 0)
        return Image{};
    int x0, y0, w, h;
    crop_to(cover, width, height, &x0, &y0, &w, &h);
    // Small first: what is left of the cover is its colours and their places.
    const int small_width = 48, small_height = std::max(1, 48 * height / width);
    Plane plane = resize(to_plane(cover, x0, y0, w, h), small_width, small_height);
    for (int pass = 0; pass < 3; ++pass)
        box_blur(plane, 3);
    // Darker, a little more saturated (darkening greys colours out), toward the picture's average
    // so no bright spot stays.
    float mean[3] = {0, 0, 0};
    const float count = static_cast<float>(plane.width * plane.height);
    for (int y = 0; y < plane.height; ++y)
        for (int x = 0; x < plane.width; ++x)
            for (int c = 0; c < 3; ++c)
                mean[c] += plane.at(x, y)[c] / count;
    for (int y = 0; y < plane.height; ++y)
        for (int x = 0; x < plane.width; ++x)
        {
            float *p = plane.at(x, y);
            float rgb[3];
            for (int c = 0; c < 3; ++c)
                rgb[c] = p[c] * 0.7f + mean[c] * 0.3f;
            const float grey = rgb[0] * 0.2126f + rgb[1] * 0.7152f + rgb[2] * 0.0722f;
            for (int c = 0; c < 3; ++c)
                p[c] = std::clamp((grey + (rgb[c] - grey) * 1.3f) * 0.7f, 0.0f, 1.0f);
            p[3] = 1.0f;
        }
    // Larger, and blurred again there: no trace of the small picture's pixels.
    plane = resize(plane, width, height);
    for (int pass = 0; pass < 3; ++pass)
        box_blur(plane, std::max(2, width / 64));
    return to_image(plane, true);
}

Image blur_pair(const Image &picture)
{
    if (picture.empty())
        return {};
    constexpr int kWide = 256, kTall = 144;
    Plane some = resize(to_plane(picture, 0, 0, picture.width, picture.height), kWide, kTall);
    Plane much = resize(some, kWide / 4, kTall / 4);
    for (int pass = 0; pass < 2; ++pass)
        box_blur(some, 1);
    for (int pass = 0; pass < 3; ++pass)
        box_blur(much, 1);
    much = resize(much, kWide, kTall);
    box_blur(much, 2);
    some.data.insert(some.data.end(), much.data.begin(), much.data.end());
    some.height *= 2;
    return to_image(some, true);
}

Image soft_backdrop(const Image &picture)
{
    if (picture.empty())
        return {};
    Plane plane = to_plane(picture, 0, 0, picture.width, picture.height);
    for (int pass = 0; pass < 3; ++pass)
        box_blur(plane, std::max(1, picture.width / 90));
    const auto linear = [](float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
    const auto encoded = [](float v) { return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; };
    for (std::size_t at = 0; at + 3 < plane.data.size(); at += 4)
    {
        float *p = plane.data.data() + at;
        const float r = linear(std::clamp(p[0], 0.0f, 1.0f)), g = linear(std::clamp(p[1], 0.0f, 1.0f)),
                    b = linear(std::clamp(p[2], 0.0f, 1.0f));
        const float light = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        if (light <= 0.0f)
            continue;
        const float wanted = kSoftLuminance * (1.0f - std::exp(-light / kSoftLuminance));
        const float scale = wanted / light;
        p[0] = encoded(std::min(1.0f, r * scale));
        p[1] = encoded(std::min(1.0f, g * scale));
        p[2] = encoded(std::min(1.0f, b * scale));
    }
    return to_image(plane, true);
}

} // namespace pe::gfx
