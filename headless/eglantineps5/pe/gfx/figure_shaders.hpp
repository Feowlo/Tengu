// EglantinePS5 - The shaders of a figure: seven steps from a model to an ink drawing.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// 1 figure  where each point's colour is, its light, its distance and piece
// 2 even    light runs together inside one colour, across then down
// 3 tone    light cut into three tones: shade, middle, light
// 4 top     marks, eyes and brows over it
// 5 edge    where a line begins: a step in distance, or two pieces meeting
// 6 near    the nearest such place, across then down (beside it the nearest thin line: those run on into an outline)
// 7 ink     the lines over the paint, averaged to half the size
//
// The working pictures are RGBA8 and RG8, whatever they hold (kPack): the PS5's OpenGL reads those as they were drawn, but
// copies a picture of any other format (RG16, R16F) after each step, and a figure of 2000 points took it 45 ms.
// They are four bytes a point or fewer. `b` holds the distance (x, 16 bits between u_deep.x and
// u_deep.x + u_deep.y) and piece * 8 + kind + 1 (y; 0: nothing there). Kinds: 0 cloth, 1 hair, 2 face, 3 skin,
// 4 thin things, 5 a headband, 6 a trophy (its colour is a number of u_palette). A line's place takes 32 bits: way
// across and down (7 each), hair ink, "both sides", half its width (6) and the nearer surface's distance (10).

#pragma once

namespace pe::gfx::figure_shaders
{

// Two numbers from 0 to 1 in four bytes, 16 bits each; and a light, or "nothing here" (-1), in two.
inline constexpr const char *kPack = R"(
vec4 put(vec2 v)
{
    vec2 n = floor(clamp(v, 0.0, 1.0) * 65535.0 + 0.5), high = floor(n / 256.0);
    return vec4(high.x, n.x - high.x * 256.0, high.y, n.y - high.y * 256.0) / 255.0;
}
vec2 get(vec4 t)
{
    vec4 n = floor(t * 255.0 + 0.5);
    return vec2(n.x * 256.0 + n.y, n.z * 256.0 + n.w) / 65535.0;
}
vec4 put_light(float l)
{
    return l < 0.0 ? vec4(0.0) : put(vec2((clamp(l, 0.0, 1.0) * 65534.0 + 1.0) / 65535.0, 0.0));
}
float get_light(vec4 t)
{
    vec2 n = floor(t.xy * 255.0 + 0.5);
    return (n.x * 256.0 + n.y - 1.0) / 65534.0;
}
)";

inline constexpr const char *kBones = R"(
layout(location = 0) in vec3 a_place;
layout(location = 1) in vec3 a_direction;
layout(location = 2) in vec2 a_colour;
layout(location = 3) in vec2 a_light;
layout(location = 4) in uvec4 a_bones;
layout(location = 5) in vec4 a_shares;
layout(location = 6) in vec4 a_toon;
layout(location = 7) in uint a_piece;
uniform sampler2D u_bones;
uniform mat4 u_view;
uniform vec4 u_way; // toward the camera, and the middle's distance along it
mat4 bone(uint i)
{
    int x = int(i) * 4;
    return mat4(texelFetch(u_bones, ivec2(x, 0), 0), texelFetch(u_bones, ivec2(x + 1, 0), 0),
                texelFetch(u_bones, ivec2(x + 2, 0), 0), texelFetch(u_bones, ivec2(x + 3, 0), 0));
}
mat4 bones()
{
    return bone(a_bones.x) * a_shares.x + bone(a_bones.y) * a_shares.y + bone(a_bones.z) * a_shares.z +
           bone(a_bones.w) * a_shares.w;
}
)";

inline constexpr const char *kFigureVertex = R"(
out vec2 v_colour, v_light;
out vec3 v_direction, v_x, v_y, v_z, v_at;
out vec4 v_toon;
out float v_far;
flat out uint v_piece;
void main()
{
    mat4 m = bones();
    vec4 p = m * vec4(a_place, 1.0);
    v_at = p.xyz;
    v_x = m[0].xyz;
    v_y = m[1].xyz;
    v_z = m[2].xyz;
    v_direction = mat3(m) * a_direction;
    v_colour = a_colour;
    v_light = a_light;
    v_toon = a_toon;
    v_piece = a_piece;
    v_far = u_way.w - dot(u_way.xyz, p.xyz);
    gl_Position = u_view * p;
}
)";

inline constexpr const char *kFigureFragment = R"(
in vec2 v_colour, v_light;
in vec3 v_direction, v_x, v_y, v_z, v_at;
in vec4 v_toon;
in float v_far;
flat in uint v_piece;
uniform sampler2D u_direction;
uniform vec3 u_sun;
uniform vec2 u_deep;
// One that carries (figure 1): what lies in the shadow of what is worked out in each picture, from the light's view.
uniform float u_shaded;
uniform sampler2D u_shade; // (how far from the light, in a corner of this size)
uniform ivec2 u_shade_size;
uniform mat4 u_shade_view;
layout(location = 0) out vec4 o_a;
layout(location = 1) out vec4 o_b;
layout(location = 2) out vec4 o_light;
float lit(vec3 p) // 0..1 of the light's rays that arrive, over about 8 mm
{
    vec3 at = (u_shade_view * vec4(p, 1.0)).xyz * 0.5 + 0.5;
    ivec2 end = u_shade_size - 1;
    vec2 on = at.xy * vec2(end + 1) - 0.5, part = fract(on);
    ivec2 first = ivec2(floor(on));
    float sum = 0.0;
    for (int y = -1; y <= 2; ++y)
        for (int x = -1; x <= 2; ++x)
        {
            float share = (x < 0 ? 1.0 - part.x : x > 1 ? part.x : 1.0) * (y < 0 ? 1.0 - part.y : y > 1 ? part.y : 1.0);
            sum += get(texelFetch(u_shade, clamp(first + ivec2(x, y), ivec2(0), end), 0)).x > at.z - 0.0012 ? share : 0.0;
        }
    return sum / 9.0;
}
void main()
{
    float code = floor(v_toon.w * 255.0 / 16.0 + 0.5), kind = floor(code / 2.0);
    vec3 way = v_direction;
    float own = v_toon.z;
    if (code > kind * 2.0 + 0.5)
    {
        vec4 fine = textureLod(u_direction, v_light, 0.0);
        way = mat3(v_x, v_y, v_z) * (fine.xyz * 2.0 - 1.0);
        own = v_toon.z >= 0.999 && v_toon.y == 0.0 ? 1.0 : fine.w;
    }
    // (Her face and hair keep what they have; cloth marked as calm has only its own shade: no stains crawl over it.)
    if (u_shaded > 0.5)
    {
        own = v_toon.z;
        bool calm = (int(v_toon.w * 255.0 + 0.5) & 7) == 1;
        if (!calm && kind != 1.0 && kind != 2.0)
        {
            float share = lit(v_at + normalize(way) * 0.003);
            own = kind == 6.0 ? (0.35 + 0.65 * share) * own : min(own, share);
        }
        else if (!calm && code > kind * 2.0 + 0.5)
            own = 1.0;
    }
    float l = max(dot(normalize(way), u_sun), 0.0) * own;
    float low = v_toon.x, high = v_toon.y;
    l = high <= 0.0 ? 1.0 : l < low ? l / low / 3.0 : l < high ? (1.0 + (l - low) / (high - low)) / 3.0 :
        (2.0 + (l - high) / max(1.0 - high, 0.01)) / 3.0;
    o_a = put(v_colour);
    o_b = put(vec2((v_far - u_deep.x) / u_deep.y, (float(v_piece) * 8.0 + kind + 1.0) / 65535.0));
    o_light = put_light(l);
}
)";

inline constexpr const char *kWholeVertex = R"(
void main()
{
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
)";

inline constexpr const char *kEvenFragment = R"(
uniform sampler2D u_a, u_b, u_light;
uniform ivec2 u_step;
uniform float u_soft, u_near; // how far, in points; the largest step in distance
out vec4 o_light;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy), end = textureSize(u_b, 0) - 1;
    vec2 here = get(texelFetch(u_b, p, 0));
    if (here.y == 0.0)
    {
        o_light = put_light(-1.0);
        return;
    }
    if (mod(floor(here.y * 65535.0 + 0.5), 8.0) == 7.0) // metal: its light is not cloth's
    {
        o_light = texelFetch(u_light, p, 0);
        return;
    }
    vec2 colour = get(texelFetch(u_a, p, 0));
    float hop = max(1.0, floor(u_soft / 3.5 + 0.5)), sum = get_light(texelFetch(u_light, p, 0)), all = 1.0;
    for (int side = -1; side <= 1; side += 2)
    {
        float far = here.x;
        for (int i = 1; i <= 9; ++i)
        {
            ivec2 q = p + u_step * side * int(float(i) * hop);
            if (any(lessThan(q, ivec2(0))) || any(greaterThan(q, end)))
                break;
            vec2 there = get(texelFetch(u_b, q, 0));
            if (there.y == 0.0 || abs(there.x - far) > u_near * max(1.0, hop * 0.6) ||
                distance(get(texelFetch(u_a, q, 0)), colour) > 0.004)
                break;
            far = there.x;
            float d = float(i) * hop / u_soft, share = exp(-0.5 * d * d);
            sum += share * get_light(texelFetch(u_light, q, 0));
            all += share;
        }
    }
    o_light = put_light(sum / all);
}
)";

inline constexpr const char *kToneFragment = R"(
uniform sampler2D u_a, u_b, u_light, u_colour, u_tones;
uniform vec3 u_palette[51]; // the trophies' colours, each in shade, middle and light
out vec4 o_paint;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    float l = get_light(texelFetch(u_light, p, 0));
    if (l < 0.0)
        discard;
    vec2 at = get(texelFetch(u_a, p, 0));
    if (mod(floor(get(texelFetch(u_b, p, 0)).y * 65535.0 + 0.5), 8.0) == 7.0)
    {
        o_paint = vec4(u_palette[int(at.x * 255.0 + 0.5) * 3 + (l >= 2.0 / 3.0 ? 2 : l >= 1.0 / 3.0 ? 1 : 0)], 1.0);
        return;
    }
    // The tones' picture: the rows in which they differ, three times under each other.
    float rows = float(textureSize(u_tones, 0).y) / 3.0, y = at.y * float(textureSize(u_colour, 0).y);
    if (y < rows)
    {
        float tone = l >= 2.0 / 3.0 ? 2.0 : l >= 1.0 / 3.0 ? 1.0 : 0.0;
        at.y = (clamp(y, 0.5, rows - 0.5) + tone * rows) / (rows * 3.0);
        o_paint = vec4(textureLod(u_tones, at, 0.0).rgb, 1.0);
    }
    else
        o_paint = vec4(textureLod(u_colour, at, 0.0).rgb, 1.0);
}
)";

inline constexpr const char *kTopVertex = R"(
out vec2 v_colour;
void main()
{
    vec4 p = bones() * vec4(a_place, 1.0);
    v_colour = a_colour;
    gl_Position = u_view * vec4(p.xyz + u_way.xyz * 0.0006, 1.0);
}
)";

inline constexpr const char *kTopFragment = R"(
in vec2 v_colour;
uniform sampler2D u_colour;
out vec4 o_paint;
void main()
{
    vec4 c = textureLod(u_colour, v_colour, 0.0);
    if (c.a < 0.02)
        discard;
    o_paint = vec4(c.rgb * c.a, c.a);
}
)";

inline constexpr const char *kEdgeFragment = R"(
uniform sampler2D u_b;
uniform vec2 u_deep;                 // the first distance and the whole depth, in the look's unit
uniform float u_px, u_weight, u_reach; // points to a unit, the lines' weight, the widest half line
uniform vec2 u_loose;                  // pieces from..to whose folds get a line later than others (wide sleeves)
out vec4 o_line;
vec3 look(ivec2 p, ivec2 end) // distance, piece, kind (-1: nothing)
{
    vec2 b = get(texelFetch(u_b, clamp(p, ivec2(0), end), 0));
    float code = floor(b.y * 65535.0 + 0.5), piece = floor(code / 8.0);
    return code < 0.5 ? vec3(99.0, 0.0, -1.0) : vec3(u_deep.x + b.x * u_deep.y, piece, code - piece * 8.0 - 1.0);
}
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy), end = textureSize(u_b, 0) - 1;
    vec3 here = look(p, end), front = vec3(99.0, 0.0, -1.0);
    bool outside = here.z < 0.0, meet = false;
    float far = outside ? 15.0 : here.x, kind = here.z, meet_far = 0.0, meet_kind = -1.0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0)
                continue;
            vec3 there = look(p + ivec2(x, y), end);
            if (there.z < 0.0)
                continue;
            if (there.x < front.x)
                front = there;
            if (!outside && (x == 0 || y == 0) && there.y < here.y)
            {
                meet = true;
                meet_far = there.x;
                meet_kind = there.z;
            }
        }
    o_line = vec4(0.0);
    if (front.z < 0.0)
        return;
    float jump = far - front.x, other = front.z, wide = 0.0;
    bool hair = kind == 1.0, other_hair = other == 1.0, hair_ink = false, both = false;
    if (jump > 0.022)
    {
        if (kind == 2.0 && other == 2.0)
            return;
        if (!outside && front.y == here.y && jump < (here.y >= u_loose.x && here.y <= u_loose.y ? 0.062 : 0.040))
            return;
        wide = (0.0022 + 0.0088 * log(min(jump, 0.6) / 0.022) / log(0.6 / 0.022)) * u_weight;
        if (other_hair && !hair && !outside && kind != 5.0)
        {
            wide = 0.0016;
            hair_ink = true;
        }
        else if (other_hair && hair)
        {
            if (front.y == here.y)
                return;
            wide = 0.0017;
            hair_ink = true;
        }
        else if (other_hair && outside)
        {
            // Round single locks the line is thin, round the whole head it is not.
            float around = 0.0;
            for (int i = 0; i < 8; ++i)
            {
                float turn = float(i) * 0.7854;
                around += look(p + ivec2(round(vec2(cos(turn), sin(turn)) * 0.012 * u_px)), end).z >= 0.0 ? 1.0 : 0.0;
            }
            wide *= 0.72 * clamp((around - 0.6) / 2.4, 0.22, 1.0);
        }
        else if (kind == 3.0 && other == 3.0)
            wide = 0.0019;
        else if (kind == 3.0 && other == 2.0)
            wide = max(wide * 0.8, 0.0042 * u_weight);
        else if (other == 6.0)
            wide = min(wide, kind == 6.0 ? 0.0024 : 0.0034);
        else if (kind == 6.0)
            wide = min(wide, 0.0044);
        else if (other == 4.0)
            wide *= 0.5;
        else if (kind == 3.0)
            wide = min(wide, 0.0024);
    }
    else if (kind == 3.0 && other == 2.0 && jump > 0.003)
        wide = 0.0042 * u_weight;
    else if (meet)
    {
        bool meet_hair = meet_kind == 1.0;
        if (abs(meet_far - far) > 0.05)
            return;
        if ((hair && !meet_hair && meet_kind != 5.0 && far <= meet_far + 0.004) ||
            (meet_hair && !hair && kind != 5.0 && meet_far <= far + 0.004) || (kind == 2.0 && meet_kind == 2.0))
            return;
        wide = 0.0019;
        if (hair && meet_hair)
        {
            wide = 0.0013;
            hair_ink = true;
        }
        else if (hair || meet_hair)
            wide = 0.0015;
        else if (kind == 3.0 || meet_kind == 3.0)
            wide *= 0.8;
        both = true;
    }
    if (wide <= 0.0)
        return;
    float share = clamp(floor(max(wide * u_px, 0.75) / u_reach * 63.0 + 0.5), 1.0, 63.0);
    float deep = floor(clamp((front.x - u_deep.x) / u_deep.y, 0.0, 1.0) * 1023.0 + 0.5);
    o_line = put(vec2((64.0 * 128.0 + 64.0) * 4.0 + (hair_ink ? 2.0 : 0.0) + (both ? 1.0 : 0.0), share * 1024.0 + deep) / 65535.0);
}
)";

// A line's place out of its 32 bits.
inline constexpr const char *kLine = R"(
struct Line
{
    vec2 way;
    float wide, deep; // wide 0: none
    bool hair, both;
};
Line line(vec2 packed_line)
{
    float a = floor(packed_line.x * 65535.0 + 0.5), b = floor(packed_line.y * 65535.0 + 0.5);
    float ways = floor(a / 4.0), bits = a - ways * 4.0, x = floor(ways / 128.0), wide = floor(b / 1024.0);
    return Line(vec2(x, ways - x * 128.0) - 64.0, wide / 63.0 * u_reach, (b - wide * 1024.0) / 1023.0, bits >= 2.0,
                mod(bits, 2.0) > 0.5);
}
// The nearest thin line between two pieces, in two bytes: 15 points each way at most, and half its width (0: none).
vec4 put_thin(vec2 way, float wide)
{
    return max(abs(way.x), abs(way.y)) > 15.0 ? vec4(0.0) : put(vec2((((way.x + 16.0) * 32.0 + way.y + 16.0) * 64.0 + floor(wide / u_reach * 63.0 + 0.5)) / 65535.0, 0.0));
}
vec3 thin_line(vec4 t)
{
    float a = floor(get(vec4(t.xy, 0.0, 0.0)).x * 65535.0 + 0.5), ways = floor(a / 64.0), x = floor(ways / 32.0);
    return a < 0.5 ? vec3(0.0) : vec3(x - 16.0, ways - x * 32.0 - 16.0, (a - ways * 64.0) / 63.0 * u_reach);
}
)";

inline constexpr const char *kNearFragment = R"(
uniform sampler2D u_line, u_thin; // u_thin: down only, what was found across
uniform ivec2 u_step;
uniform int u_far;
layout(location = 0) out vec4 o_line;
layout(location = 1) out vec4 o_thin;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy), end = textureSize(u_line, 0) - 1;
    float best = -1.0e9, best_thin = -1.0e9;
    vec2 found = vec2(0.0), way = vec2(0.0);
    vec3 thin = vec3(0.0);
    for (int i = -u_far; i <= u_far; ++i)
    {
        ivec2 q = p + u_step * i;
        if (any(lessThan(q, ivec2(0))) || any(greaterThan(q, end)))
            continue;
        vec2 there = get(texelFetch(u_line, q, 0));
        if (there.y == 0.0)
            continue;
        Line l = line(there);
        vec2 to = l.way + vec2(u_step * i);
        float in_line = l.wide - length(to);
        if (in_line > best)
        {
            best = in_line;
            found = there;
            way = to;
        }
        vec3 t = u_step.y == 0 ? (l.both && !l.hair ? vec3(0.0, 0.0, l.wide) : vec3(0.0)) : thin_line(texelFetch(u_thin, q, 0));
        t.xy += vec2(u_step * i);
        in_line = t.z - length(t.xy);
        if (t.z > 0.0 && in_line > best_thin)
        {
            best_thin = in_line;
            thin = t;
        }
    }
    o_line = vec4(0.0);
    if (found.y > 0.0)
    {
        float a = floor(found.x * 65535.0 + 0.5);
        way = clamp(way, -63.0, 63.0) + 64.0;
        o_line = put(vec2(((way.x * 128.0 + way.y) * 4.0 + mod(a, 4.0)) / 65535.0, found.y));
    }
    o_thin = thin.z > 0.0 ? put_thin(thin.xy, thin.z) : vec4(0.0);
}
)";

inline constexpr const char *kInkFragment = R"(
uniform sampler2D u_paint, u_line, u_b, u_thin;
uniform vec3 u_ink, u_hair_ink;
uniform vec2 u_deep;
uniform float u_px;
out vec4 o_color;
vec4 inked(ivec2 p)
{
    vec4 c = texelFetch(u_paint, p, 0);
    vec2 packed_line = get(texelFetch(u_line, p, 0));
    if (packed_line.y == 0.0)
        return c;
    Line e = line(packed_line);
    vec2 b = get(texelFetch(u_b, p, 0));
    float code = mod(floor(b.y * 65535.0 + 0.5), 8.0);
    // Where an outline is nearest, the thin lines go on under it (not over hair and skin).
    if (!e.both && b.y > 0.0 && code != 2.0 && code != 4.0)
    {
        vec3 t = thin_line(texelFetch(u_thin, p, 0));
        float thin = t.z > 0.0 ? clamp(t.z - length(t.xy) + 0.5, 0.0, 1.0) : 0.0;
        c = c * (1.0 - thin) + vec4(u_ink, 1.0) * thin;
    }
    vec2 way = -e.way;
    float l = length(way), far = b.y == 0.0 ? 99.0 : b.x * u_deep.y, wide = e.wide;
    if (code == 4.0)
        wide = min(wide, 0.0024 * u_px);
    if (!e.both)
    {
        if (!e.hair)
            wide *= 1.0 + 0.28 * (l > 0.0 ? dot(way, vec2(0.55, -0.75)) / l : 0.0);
        if (far - e.deep * u_deep.y < 0.012 && l > 1.6)
            return c;
    }
    float a = clamp(wide - l + 0.5, 0.0, 1.0);
    return c * (1.0 - a) + vec4(e.hair ? u_hair_ink : u_ink, 1.0) * a;
}
void main()
{
    // Top row first, as the launcher's other pictures are.
    ivec2 p = ivec2(gl_FragCoord.xy);
    p.y = textureSize(u_paint, 0).y / 2 - 1 - p.y;
    p *= 2;
    vec4 c = (inked(p) + inked(p + ivec2(1, 0)) + inked(p + ivec2(0, 1)) + inked(p + ivec2(1, 1))) * 0.25;
    o_color = c.a > 0.0 ? vec4(c.rgb / c.a, c.a) : vec4(u_ink, 0.0);
}
)";

} // namespace pe::gfx::figure_shaders
