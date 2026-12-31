// EglantinePS5 - A figure's pose: its moves laid over each other, and the matrices they come to.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/figure_file.hpp"
#include "pe/gfx/figure_math.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace pe::gfx::figure_math
{

// The bones' turns and places as a move has them at a time.
struct Pose
{
    std::vector<std::array<float, 4>> turns;
    std::vector<Vec3> places;
    std::vector<float> faces;

    explicit Pose(const FigureFile &file) : turns(file.bones.size(), {0.0f, 0.0f, 0.0f, 1.0f}), faces(file.shapes.size(), 0.0f)
    {
        places.reserve(file.bones.size());
        for (const FigureFile::Bone &bone : file.bones)
            places.push_back(bone.at);
    }

    static void blend(std::array<float, 4> &a, const std::array<float, 4> &b, float t)
    {
        const float side = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3] < 0.0f ? -t : t;
        float length = 0.0f;
        for (std::size_t i = 0; i < 4; ++i)
        {
            a[i] = a[i] * (1.0f - t) + b[i] * side;
            length += a[i] * a[i];
        }
        length = std::sqrt(length);
        for (float &part : a)
            part = length > 1.0e-6f ? part / length : (&part == &a[3] ? 1.0f : 0.0f);
    }

    static std::array<float, 4> composed(const std::array<float, 4> &a, const std::array<float, 4> &b) // a then b, in a's frame
    {
        return {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
                a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
    }

    // `share`: how much of it, over what is there. A move of differences (Move::add) is laid on what is there instead, whole:
    // it starts and ends at nothing. `file`: the figure's, for its places at rest.
    void add(const FigureFile &file, const FigureFile::Move &move, float seconds, float share)
    {
        const float at = move.loop ? std::fmod(std::max(seconds, 0.0f), move.seconds) : std::clamp(seconds, 0.0f, move.seconds);
        for (const FigureFile::Track &track : move.tracks)
        {
            const std::vector<float> &times = move.times[track.times];
            const std::size_t after = static_cast<std::size_t>(std::upper_bound(times.begin(), times.end(), at) - times.begin());
            const std::size_t hi = std::min(after, times.size() - 1), lo = after == 0 ? 0 : after - 1;
            const float gap = times[hi] - times[lo];
            const float t = gap > 0.0f ? (at - times[lo]) / gap : 0.0f;
            const auto value = [&](std::size_t key, std::size_t wide, std::size_t part) { return track.values[key * wide + part]; };
            switch (track.path)
            {
            case FigureFile::Path::turn:
            {
                std::array<float, 4> a{}, b{};
                for (std::size_t i = 0; i < 4; ++i)
                {
                    a[i] = value(lo, 4, i);
                    b[i] = value(hi, 4, i);
                }
                blend(a, b, t);
                if (move.add)
                    turns[track.bone] = composed(turns[track.bone], a);
                else
                    blend(turns[track.bone], a, share);
                break;
            }
            case FigureFile::Path::shift:
                for (std::size_t i = 0; i < 3; ++i)
                {
                    const float there = value(lo, 3, i) * (1.0f - t) + value(hi, 3, i) * t;
                    places[track.bone][i] +=
                        move.add ? there - file.bones[track.bone].at[i] : (there - places[track.bone][i]) * share;
                }
                break;
            case FigureFile::Path::shapes:
                for (std::size_t i = 0; i < faces.size(); ++i)
                    faces[i] = std::max(faces[i], share * (value(lo, faces.size(), i) * (1.0f - t) + value(hi, faces.size(), i) * t));
                break;
            }
        }
    }

    // From the figure at rest to where each bone has gone: four columns a bone.
    void matrices(const FigureFile &file, std::vector<float> *out) const
    {
        const std::size_t count = file.bones.size();
        std::vector<Mat4> world(count);
        out->resize(count * 16);
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto &[x, y, z, w] = turns[i];
            const Mat4 own{1 - 2 * (y * y + z * z), 2 * (x * y + z * w),     2 * (x * z - y * w),     0,
                           2 * (x * y - z * w),     1 - 2 * (x * x + z * z), 2 * (y * z + x * w),     0,
                           2 * (x * z + y * w),     2 * (y * z - x * w),     1 - 2 * (x * x + y * y), 0,
                           places[i][0],            places[i][1],            places[i][2],            1};
            const int parent = file.bones[i].parent;
            world[i] = parent < 0 ? own : multiply(world[static_cast<std::size_t>(parent)].data(), own.data());
            const Mat4 bone = multiply(world[i].data(), file.bones[i].back.data());
            std::copy(bone.begin(), bone.end(), out->begin() + static_cast<std::ptrdiff_t>(i * 16));
        }
    }
};

} // namespace pe::gfx::figure_math
