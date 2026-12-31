// EglantinePS5 - Reads a figure: a binary glTF file made by the characters' own tools.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Only what those files hold is read, and every number in them is checked before it is used: a
// damaged file is refused with a reason, never followed. Nothing here needs OpenGL.

#pragma once

#include "pe/gfx/image.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pe::gfx
{

struct FigureFile
{
    // As the shaders read it. (The PS5's OpenGL takes whole numbers of 8 and 32 bits as they are;
    // 16-bit ones it would convert on the CPU for every drawing.)
    struct Point
    {
        std::array<float, 3> place;
        std::array<std::int8_t, 4> direction;
        std::array<std::uint16_t, 2> colour; // place in the colour picture, 0..65535
        std::array<std::uint16_t, 2> light;  // and in the picture of directions
        std::array<std::uint8_t, 4> bones;
        std::array<std::uint8_t, 4> shares;
        std::array<std::uint8_t, 4> toon; // where shade ends, where light begins, own shadow, kind
        std::uint32_t piece;
    };
    struct Bone
    {
        int parent = -1; // always one before it
        std::array<float, 3> at{};
        std::array<float, 16> back{}; // from the figure into the bone
    };
    // A face's change: where points go when it is fully on.
    struct Shape
    {
        std::string name;
        std::vector<std::uint32_t> points;
        std::vector<std::array<float, 3>> by;
    };
    enum class Path : std::uint8_t
    {
        turn,
        shift,
        shapes,
    };
    struct Track
    {
        Path path = Path::turn;
        std::uint32_t bone = 0;
        std::uint32_t times = 0; // which list of Move::times
        std::vector<float> values;
    };
    struct Move
    {
        std::string name;
        bool loop = false;
        bool add = false; // differences from the figure at rest, laid on whatever else it does (else a whole pose)
        float seconds = 0.0f;
        std::vector<std::vector<float>> times;
        std::vector<Track> tracks;
    };

    std::vector<Point> points; // the body's, then the face's
    std::size_t face_first = 0;
    std::vector<std::uint32_t> order; // three to a triangle: the figure, then what lies on it
    std::size_t top_first = 0;        // where the marks, eyes and brows begin
    std::vector<Bone> bones;
    std::vector<Shape> shapes;
    std::vector<Move> moves;
    Image colour;         // the middle tone, and the face's pictures
    Image tones;          // the rows in which the tones differ: shade, middle, light under each other
    Image direction;      // of the surface (rgb) and its own shadow (alpha)
    float unit = 1.0f;    // the length the look's widths are given in, in metres
    std::array<float, 3> sun{0.0f, 1.0f, 0.0f};
    std::array<float, 3> ink{}, hair_ink{};

    const Move *move(std::string_view name) const;
};

// False when the file is not a figure, with the reason in *error.
bool read_figure(std::span<const std::uint8_t> bytes, FigureFile *figure, std::string *error);
bool load_figure(const std::string &path, FigureFile *figure, std::string *error);

// A PNG as an image (figure_png.cpp); false when it is damaged or larger than `most` a side.
bool read_png(std::span<const std::uint8_t> bytes, int most, Image *image);

} // namespace pe::gfx
