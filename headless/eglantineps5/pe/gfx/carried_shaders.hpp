// EglantinePS5 - The shaders of what a figure carries: her trophies in the figure's own pictures, and the light's view.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace pe::gfx::carried_shaders
{

// Every trophy of a level is one mesh drawn many times: its matrix comes with each.
inline constexpr const char *kPiece = R"(
layout(location = 0) in vec3 a_place;
layout(location = 1) in vec3 a_direction;
layout(location = 2) in uvec4 a_what; // colour, part, 1: always in the dark
layout(location = 3) in vec4 a_x;     // the matrix' rows
layout(location = 4) in vec4 a_y;
layout(location = 5) in vec4 a_z;
layout(location = 6) in float a_first; // the number of its first part
uniform mat4 u_view;
vec3 placed()
{
    vec4 p = vec4(a_place, 1.0);
    return vec3(dot(a_x, p), dot(a_y, p), dot(a_z, p));
}
)";

// What figure_shaders.hpp kFigureVertex gives on, for its fragment shader.
inline constexpr const char *kPieceVertex = R"(
uniform vec4 u_way;
out vec2 v_colour, v_light;
out vec3 v_direction, v_x, v_y, v_z, v_at;
out vec4 v_toon;
out float v_far;
flat out uint v_piece;
void main()
{
    vec3 p = placed();
    v_at = p;
    v_x = v_y = v_z = vec3(0.0);
    v_direction = vec3(dot(a_x.xyz, a_direction), dot(a_y.xyz, a_direction), dot(a_z.xyz, a_direction));
    v_colour = vec2(float(a_what.x) / 255.0, 0.0);
    v_light = vec2(0.0);
    v_toon = a_what.z == 1u ? vec4(0.99, 1.0, 0.0, 192.0 / 255.0) : vec4(0.26, a_what.x == 16u ? 0.0 : 0.80, 1.0, 192.0 / 255.0);
    v_piece = uint(a_first) + a_what.y;
    v_far = u_way.w - dot(u_way.xyz, p);
    gl_Position = u_view * vec4(p, 1.0);
}
)";

// The light's view: only how far everything is from it.
inline constexpr const char *kPieceShadeVertex = R"(
void main()
{
    gl_Position = u_view * vec4(placed(), 1.0);
}
)";
inline constexpr const char *kFigureShadeVertex = R"(
void main()
{
    gl_Position = u_view * (bones() * vec4(a_place, 1.0));
}
)";
inline constexpr const char *kShadeFragment = R"(
out vec4 o_far;
void main()
{
    o_far = put(vec2(gl_FragCoord.z, 0.0));
}
)";

} // namespace pe::gfx::carried_shaders
