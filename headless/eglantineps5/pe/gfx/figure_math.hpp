// EglantinePS5 - The few sums a figure needs: places, matrices, its camera.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/figure_tuning.hpp"

#include <array>
#include <cmath>
#include <cstddef>

namespace pe::gfx::figure_math
{

using Vec3 = std::array<float, 3>;
using Mat4 = std::array<float, 16>; // columns, as OpenGL has them

inline float dot(const Vec3 &a, const Vec3 &b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline Mat4 multiply(const float *a, const float *b)
{
    Mat4 out{};
    for (std::size_t i = 0; i < 4; ++i)
        for (std::size_t j = 0; j < 4; ++j)
            for (std::size_t k = 0; k < 4; ++k)
                out[i * 4 + j] += a[k * 4 + j] * b[i * 4 + k];
    return out;
}

// The camera of the approved pictures (figure_tuning.hpp).
struct Camera
{
    Vec3 across, up, toward;
};

inline Camera camera()
{
    constexpr float kDegree = 3.14159265f / 180.0f;
    using namespace figure_tuning;
    const float turn = kTurn * kDegree, raise = kRaise * kDegree;
    Camera c{};
    c.toward = {std::sin(turn) * std::cos(raise), std::sin(raise), std::cos(turn) * std::cos(raise)};
    c.across = {std::cos(turn), 0.0f, -std::sin(turn)};
    c.up = {c.toward[1] * c.across[2] - c.toward[2] * c.across[1], c.toward[2] * c.across[0] - c.toward[0] * c.across[2],
            c.toward[0] * c.across[1] - c.toward[1] * c.across[0]};
    return c;
}

} // namespace pe::gfx::figure_math
