// EglantinePS5 - OpenGL backend for the 2D draw list.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/gl_batch.hpp"

#include "pe/gfx/gl_program.hpp"
#include "pe/gfx/paint.hpp"

#include <algorithm>
#include <cmath>

namespace pe::gfx
{

namespace
{

constexpr const char *kVertex = R"(
layout(location = 0) in vec4 a_rect;
layout(location = 1) in vec4 a_top;
layout(location = 2) in vec4 a_bottom;
layout(location = 3) in vec4 a_border;
layout(location = 4) in vec4 a_params;
layout(location = 5) in vec4 a_extra;
layout(location = 0) uniform vec4 u_viewport; // scale, offset x, offset y
layout(location = 1) uniform vec2 u_surface;
out vec2 v_local;
out vec2 v_virtual;
out vec2 v_uv;
out vec2 v_st;
flat out vec2 v_half;
flat out vec4 v_top;
flat out vec4 v_bottom;
flat out vec4 v_border;
flat out vec4 v_params;
flat out vec4 v_extra;
const vec2 kCorners[6] = vec2[6](vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0),
                                 vec2(1.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0));
void main()
{
    vec2 corner = kCorners[gl_VertexID];
    int shape = int(a_params.w + 0.5);
    vec2 size = a_rect.zw;
    // Grow shapes by their softness plus one output pixel for anti-aliasing;
    // glyph and image quads map texels exactly and are not grown, and paint's have their room.
    float pad = (shape == 1 || shape == 3 || shape == 11 || shape == 12 || shape >= 14) ? 0.0 : a_params.z + 1.0 / u_viewport.x;
    vec2 local = mix(vec2(-pad), size + vec2(pad), corner);
    // Turned about its middle: a tilted picture, its shadow, a splat.
    float turn = shape == 8 || shape == 13 ? a_params.y : shape == 2 ? a_extra.x : 0.0;
    vec2 virt = a_rect.xy + local;
    if (turn != 0.0)
    {
        vec2 arm = local - 0.5 * size;
        virt = a_rect.xy + 0.5 * size + vec2(cos(turn) * arm.x - sin(turn) * arm.y, sin(turn) * arm.x + cos(turn) * arm.y);
    }
    vec2 unit = local / max(size, vec2(1e-3));
    v_virtual = virt;
    v_local = local - 0.5 * size;
    v_half = 0.5 * size;
    v_st = clamp(unit, 0.0, 1.0);
    v_uv = mix(a_extra.xy, a_extra.zw, unit);
    v_top = a_top;
    v_bottom = a_bottom;
    v_border = a_border;
    v_params = a_params;
    v_extra = a_extra;
    vec2 surface = virt * u_viewport.x + u_viewport.yz;
    vec2 ndc = surface / u_surface * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
}
)";

constexpr const char *kFragment = R"(
layout(location = 0) uniform vec4 u_viewport;
layout(location = 2) uniform sampler2D u_texture;
layout(location = 3) uniform sampler2D u_sheet;
layout(location = 4) uniform sampler2D u_splats;
layout(location = 5) uniform sampler2D u_blur;
in vec2 v_local;
in vec2 v_virtual;
in vec2 v_uv;
in vec2 v_st;
flat in vec2 v_half;
flat in vec4 v_top;
flat in vec4 v_bottom;
flat in vec4 v_border;
flat in vec4 v_params;
flat in vec4 v_extra;
out vec4 frag_color;

float round_box(vec2 p, vec2 b, float r)
{
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

// Four corners that are not alike (draw_list.hpp four_corners).
float four_box(vec2 p, vec2 b, float sizes)
{
    float kind = floor(sizes / 1048576.0), four = sizes - kind * 1048576.0;
    float place = p.y < 0.0 ? (p.x < 0.0 ? 32768.0 : 1024.0) : (p.x < 0.0 ? 1.0 : 32.0);
    float size = min(mod(floor(four / place), 32.0) * 3.0, min(b.x, b.y));
    vec2 q = abs(p) - b;
    if (kind < 0.5)
        return round_box(p, b, size);
    float d = max(q.x, q.y);
    if (size <= 0.0)
        return d;
    if (kind > 3.5)
        return max(d, size - length(q));
    vec2 way = kind < 1.5 ? vec2(1.0) : kind < 2.5 ? vec2(0.7, 1.0) : vec2(1.4, 0.6);
    return max(d, (q.x / way.x + q.y / way.y + size) / length(1.0 / way));
}

// The same with a radius below 0: corners cut off straight (draw_list.hpp cut_corners).
float corner_box(vec2 p, vec2 b, float r)
{
    if (r >= 0.0)
        return round_box(p, b, min(r, min(b.x, b.y)));
    if (r <= -16384.0)
        return four_box(p, b, -r - 16384.0);
    int which = int(floor(-r / 1024.0));
    float size = min(-r - 1024.0 * float(which), min(b.x, b.y));
    vec2 q = abs(p) - b;
    float d = max(q.x, q.y);
    int here = p.y < 0.0 ? (p.x < 0.0 ? 1 : 2) : (p.x < 0.0 ? 8 : 4);
    if ((which & here) != 0)
        d = max(d, (q.x + q.y + size) * 0.70710678);
    return d;
}

float triangle(vec2 p, vec2 p0, vec2 p1, vec2 p2)
{
    vec2 e0 = p1 - p0, e1 = p2 - p1, e2 = p0 - p2;
    vec2 v0 = p - p0, v1 = p - p1, v2 = p - p2;
    vec2 q0 = v0 - e0 * clamp(dot(v0, e0) / dot(e0, e0), 0.0, 1.0);
    vec2 q1 = v1 - e1 * clamp(dot(v1, e1) / dot(e1, e1), 0.0, 1.0);
    vec2 q2 = v2 - e2 * clamp(dot(v2, e2) / dot(e2, e2), 0.0, 1.0);
    float s = sign(e0.x * e2.y - e0.y * e2.x);
    vec2 d = min(min(vec2(dot(q0, q0), s * (v0.x * e0.y - v0.y * e0.x)),
                     vec2(dot(q1, q1), s * (v1.x * e1.y - v1.y * e1.x))),
                 vec2(dot(q2, q2), s * (v2.x * e2.y - v2.y * e2.x)));
    return -sqrt(d.x) * sign(d.y);
}

// Colours are given with straight alpha; blending two of them must weigh each by its alpha, or a
// transparent one (a fill or border of alpha 0) lends its colour to the edge between them: a light
// fringe, which showed as pale arcs at the rounded corners of plates with an invisible edge.
vec4 blend(vec4 a, vec4 b, float t)
{
    vec4 p = mix(vec4(a.rgb * a.a, a.a), vec4(b.rgb * b.a, b.a), t);
    return p.a > 0.0 ? vec4(p.rgb / p.a, p.a) : vec4(0.0);
}

// ---- a character's look (draw_list.hpp ThornLook, ZipLook) ----
// v_border: the middle of its foot, 1 when it points up. v_extra: half its foot, its height, its waist and how high.
float thorn_shape()
{
    vec2 at = v_virtual - v_border.xy;
    float u = v_border.z > 0.5 ? -at.y : at.x, v = abs(v_border.z > 0.5 ? at.x : at.y);
    // Its side is a quadratic curve: the place along it that is u high, and how far off the middle it is there.
    float c = max(u, 0.0), a = v_extra.y - 2.0 * v_extra.w, b = v_extra.w;
    float s = abs(a) < 1e-3 ? c / max(2.0 * b, 1e-3) : (sqrt(max(b * b + a * c, 0.0)) - b) / a;
    s = clamp(s, 0.0, 1.0);
    float off = (1.0 - s) * (1.0 - s) * v_extra.x + 2.0 * s * (1.0 - s) * v_extra.z;
    vec2 way = vec2(2.0 * (1.0 - s) * b + 2.0 * s * (v_extra.y - b), 2.0 * (1.0 - s) * (v_extra.z - v_extra.x) - 2.0 * s * v_extra.z);
    float side = (v - off) * way.x / max(length(way), 1e-3);
    return max(side, max(u - v_extra.y, -u - 1.5));
}
// v_extra: its first and second corner, v_border: the third, and which sides are the polygon's own. The others belong to it and
// the next triangle: both reckon them the same way round, so that a pixel is in exactly one of the two.
float facet_cover(vec2 a, vec2 b, vec2 p, bool own, float px)
{
    bool turned = a.x > b.x || (a.x == b.x && a.y > b.y);
    vec2 from = turned ? b : a, to = turned ? a : b, way = to - from;
    float side = way.x * (p.y - from.y) - way.y * (p.x - from.x);
    if (own)
        return clamp(0.5 + (turned ? -side : side) / max(length(way), 1e-4) / px, 0.0, 1.0);
    return turned ? (side < 0.0 ? 1.0 : 0.0) : (side >= 0.0 ? 1.0 : 0.0);
}
float facet_shape(float px)
{
    int own = int(v_border.z + 0.5);
    // (This pixel's middle exactly: what reaches here through two triangles differs in its last digits.)
    vec2 p = (floor(v_virtual * u_viewport.x + u_viewport.yz) + 0.5 - u_viewport.yz) / u_viewport.x;
    return min(facet_cover(v_extra.xy, v_extra.zw, p, (own & 1) != 0, px),
               min(facet_cover(v_extra.zw, v_border.xy, p, (own & 2) != 0, px), facet_cover(v_border.xy, v_extra.xy, p, (own & 4) != 0, px)));
}
// v_extra: its radius, which one it is, how many fingers. How far out it goes is a smooth curve through a finger and a gap in turn.
float splash_reach(float i, float count, float seed)
{
    i = mod(i, 2.0 * count);
    return mod(i, 2.0) < 0.5 ? 1.13 + 0.065 * sin(i * 2.3 + seed * 3.0) : 0.9285;
}
float splash_shape()
{
    float far = length(v_local), count = v_extra.z, pitch = 3.14159265 / count;
    if (far < 0.8 * v_extra.x)
        return -8.0;
    float u = mod((atan(v_local.y, v_local.x) - v_extra.y) / pitch + 0.5, 2.0 * count), i = floor(u), t = u - i;
    float a = splash_reach(i - 1.0, count, v_extra.y), b = splash_reach(i, count, v_extra.y), c = splash_reach(i + 1.0, count, v_extra.y);
    float reach = 0.5 * (1.0 - t) * (1.0 - t) * a + (0.5 + t * (1.0 - t)) * b + 0.5 * t * t * c;
    float slope = ((t - 1.0) * a + (1.0 - 2.0 * t) * b + t * c) / pitch / reach;
    return (far - v_extra.x * reach) / sqrt(1.0 + slope * slope);
}
// v_extra: its radius, from and to which angle, how many ribs.
vec4 fan_shape(float px)
{
    float far = length(v_local), wide = v_extra.z - v_extra.y, half_turn = 3.14159265;
    float at = mod(atan(v_local.y, v_local.x) - v_extra.y + half_turn - 0.5 * wide, 2.0 * half_turn) - half_turn + 0.5 * wide; // (0..wide in it)
    float each = wide / v_extra.w, rib = clamp(floor(at / each), 0.0, v_extra.w - 1.0);
    // Across a rib's edge the two colours run into each other over a pixel.
    float side = at / each - floor(at / each + 0.5), odd = mod(rib, 2.0);
    float over = clamp(0.5 - abs(side) * each * far / px, 0.0, 0.5);
    bool inside = at > 0.5 * each && at < wide - 0.5 * each;
    vec4 color = mix(v_top, v_bottom, inside ? mix(odd, 1.0 - odd, over) : odd);
    float d = max(far - v_extra.x, max(-at, at - wide) * far);
    color.a *= clamp(0.5 - d / px, 0.0, 1.0);
    return color;
}
// How much of a box `half_size` round `middle` covers this pixel.
float box_cover(vec2 p, vec2 middle, vec2 half_size, float px)
{
    vec2 q = clamp((half_size - abs(p - middle)) / px + 0.5, 0.0, 1.0);
    return q.x * q.y;
}
// v_params: its height, the room at its ends. v_extra: the slider's colour, how far it is.
vec4 zip_shape(float px)
{
    float h = v_params.x, k = h / 24.0, wide = 2.0 * (v_half.x - v_params.y);
    vec2 p = vec2(v_local.x + 0.5 * wide, v_local.y);
    float part = v_extra.w, end = wide * part, pitch = 10.0 * k, thick = h * 0.3;
    vec4 color = vec4(v_border.rgb, 0.0);
    // The open teeth: apart, and closing toward the slider.
    if (part < 1.0 && p.x > end + 12.0 * k)
    {
        float tooth = floor(p.x / pitch), x = tooth * pitch;
        if (x >= end + 16.0 * k && x <= wide - 4.0 * k)
        {
            float gap = min((x - end) / (70.0 * k), 1.0) * h * 0.2 + thick * 0.55;
            color = vec4(v_border.rgb, v_border.a * box_cover(vec2(p.x, abs(p.y)), vec2(x + 2.5 * k, gap + thick * 0.4), vec2(2.5 * k, thick * 0.4), px));
        }
    }
    // Closed: the tape, and the teeth in each other.
    float tape = box_cover(p, vec2(0.5 * end, 0.0), vec2(0.5 * end, thick), px);
    if (tape > 0.0 && end > 0.5)
    {
        float tooth = floor((p.x - 4.0 * k) / pitch), x = 4.0 * k + tooth * pitch;
        float line = 0.0, w = 1.0 * k;
        if (tooth >= 0.0 && x < end - 14.0 * k)
        {
            float t = thick * 0.62;
            line = max(box_cover(p, vec2(x + w * 0.5, -0.5 * t), vec2(w, 0.5 * t), px),
                       max(box_cover(p, vec2(x + 2.5 * k, 0.0), vec2(2.5 * k + w, w), px), box_cover(p, vec2(x + 5.0 * k + w * 0.5, 0.5 * t), vec2(w, 0.5 * t), px)));
        }
        color = blend(color, vec4(mix(v_top.rgb, v_bottom.rgb, line), v_top.a), tape);
    }
    // The slider: six sides; whole at the end of a closed zip.
    float middle = part >= 1.0 ? end - 8.0 * k : clamp(end, 11.0 * k, wide - 13.0 * k) + 1.0 * k;
    vec2 q = abs(p - vec2(middle, 0.0));
    float d = max(q.y - h * 0.46, q.x * 0.89 + q.y * 0.45 - 11.8 * k);
    if (part >= 1.0)
        d = max(d, p.x - end);
    return blend(color, vec4(v_extra.rgb, v_top.a), clamp(0.5 - d / px, 0.0, 1.0));
}
// v_extra: how many, how wide each is, the part lit.
vec4 beats_shape(float px)
{
    vec2 size = 2.0 * v_half - 2.0;
    vec2 p = v_local + vec2(0.5 * size.x, 0.0);
    float count = v_extra.x, w = v_extra.y, pitch = count > 1.0 ? (size.x - w) / (count - 1.0) : size.x;
    float each = clamp(floor((p.x - 0.5 * w) / pitch + 0.5), 0.0, count - 1.0);
    int beat = int(mod(each, 4.0) + 0.5);
    float tall = max(size.y * (beat == 0 ? 1.0 : beat == 2 ? 0.66 : 0.42), w);
    float d = round_box(vec2(p.x - 0.5 * w - each * pitch, p.y), vec2(0.5 * w, 0.5 * tall), 0.5 * w);
    // (The one on the way lights up as the bar comes to it.)
    vec4 color = mix(v_bottom, v_top, clamp(v_extra.z * count - each, 0.0, 1.0));
    color.a *= clamp(0.5 - d / px, 0.0, 1.0);
    return color;
}
float stitched(float px)
{
    float d = corner_box(v_local, v_half, v_params.x);
    float line = clamp(0.5 - d / px, 0.0, 1.0) * clamp(0.5 + (d + v_params.y) / px, 0.0, 1.0);
    vec2 q = abs(v_local) - v_half;
    float size = v_params.x < 0.0 ? mod(-v_params.x, 1024.0) : v_params.x;
    // Along whichever side this is; across a corner along its cut.
    bool slant = q.x + q.y + size > max(q.x, q.y) * 0.5 && min(q.x, q.y) > -size && max(q.x, q.y) < -v_params.y;
    float along = slant ? (v_local.x - v_local.y) * 0.70710678 : q.y > q.x ? v_local.x + v_half.x : v_local.y + v_half.y;
    float at = mod(along, v_extra.y);
    return line * clamp(0.5 + min(at, v_extra.x - at) / px, 0.0, 1.0);
}

// Interleaved gradient noise (Jimenez), -0.5..0.5 of an 8-bit step: faint gradients never band.
float dither()
{
    return (fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5) / 255.0;
}

// ---- paint (draw_list.hpp StrokeLook, CutLook; the sheet's rows: paint.hpp) ----
vec4 sheet(float x, float row)
{
    return texture(u_sheet, vec2(x, (row + 0.5) / 32.0));
}
vec3 unpack(float v)
{
    float a = floor(v / 65536.0), b = floor((v - a * 65536.0) / 256.0);
    return vec3(a, b, v - a * 65536.0 - b * 256.0) / 255.0;
}
float ease(float t)
{
    t = clamp(t, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
// Paint over its own shadow, with straight alpha.
vec4 over_shadow(vec3 rgb, float a, float shade)
{
    float whole = a + shade * (1.0 - a);
    vec3 mixed = (rgb * a + vec3(0.03, 0.02, 0.03) * shade * (1.0 - a)) / max(whole, 1e-4);
    return vec4(mixed, whole * v_top.a);
}

// ---- a picture as the paint (draw_list.hpp PictureLook). v_bottom: where all of it lies. ----
// At `at`; `ends`: how far into the zone before the paint's left and right end this is (0..1), `zone` their lengths:
// there each bristle drags the colours along with it. With `soft` they run together too.
vec3 picture(vec2 at, vec2 ends, vec2 zone, float soft, vec4 hair)
{
    at.x += (0.5 * zone.x * ends.x * ends.x - 0.5 * zone.y * ends.y * ends.y) * (0.55 + 0.35 * soft + (0.50 - 0.35 * soft) * hair.g);
    vec2 uv = (at - v_bottom.xy) / v_bottom.zw;
    uv = 1.0 - abs(1.0 - mod(uv, 2.0)); // beyond it: mirrored
    vec3 rgb = texture(u_texture, uv).rgb;
    float melt = soft * smoothstep(0.0, 0.8, max(ends.x, ends.y));
    if (melt > 0.003)
    {
        // Its blurred copy: a little in the upper half, a lot in the lower (image.hpp blur_pair).
        float y = clamp(uv.y, 0.004, 0.996) * 0.5;
        vec3 some = texture(u_blur, vec2(uv.x, y)).rgb;
        rgb = melt < 0.45 ? mix(rgb, some, melt / 0.45) : mix(some, texture(u_blur, vec2(uv.x, y + 0.5)).rgb, (melt - 0.45) / 0.55);
    }
    return rgb;
}
// How much of the paint is left where it thins out, from `begin` of the zone on, one bristle before the other.
float thinned(vec2 ends, float begin, float soft, vec4 hair)
{
    float t = soft * smoothstep(begin, 1.0, max(ends.x, ends.y));
    float held = clamp(0.5 + 0.8 * hair.b + 0.35 * hair.r, 0.0, 1.0);
    return clamp(1.0 + 0.55 * held - 1.6 * t, 0.0, 1.0);
}

// v_border: where its middle starts, its length and half its width. v_extra: tilt, dry, cap, the
// rows (+32 the sides', +128 the start, +8192 the ribbon, +16384 top to bottom). v_bottom: the colour before, how far the
// new one has flowed, the ribbon's rise, which coat (-1: its own colour). v_params: edge, the look.
// `art`: its paint is a picture. v_top is then the paint round that, v_params.z: rim, soft, rake.
vec4 stroke(float px, bool art)
{
    float rows = v_extra.w;
    bool upright = rows >= 16384.0;
    if (upright)
        rows -= 16384.0;
    bool ribbon = rows >= 8192.0;
    if (ribbon)
        rows -= 8192.0;
    float start = floor(rows / 128.0);
    rows -= 128.0 * start;
    float sides = floor(rows / 32.0);
    float ends = rows - 32.0 * sides;
    vec3 look = unpack(v_params.y) * vec3(0.25, 0.5, 1.0); // ridge, rim, shadow

    vec2 at_px = upright ? (v_virtual - v_border.xy).yx : v_virtual - v_border.xy;
    float along = at_px.x;
    float across = at_px.y - v_extra.x * along;
    float whole = v_border.w, half_width = whole;
    if (ribbon)
    {
        float unit = v_params.z > 0.0 ? 1.0 : whole / 171.0;
        float neck = v_params.z > 0.0 ? v_params.z : 0.37;
        float at = clamp((along / unit - 674.0) / 330.0, 0.0, 1.0);
        across -= v_bottom.z * ease(at);
        float steep = v_bottom.z * 6.0 * at * (1.0 - at) / (330.0 * unit);
        across *= pow(1.0 + steep * steep, -0.36); // as wide across the slope as along the flat
        half_width *= neck + (1.0 - neck) * ease((along / unit - 784.0) / 260.0);
    }
    float brush = min(whole, 140.0);
    vec3 how = art ? unpack(v_params.z) * vec3(64.0, 1.0, 400.0) : vec3(0.0);
    // A little narrower as it runs out.
    half_width -= 0.1 * (ribbon ? half_width : brush) * clamp(along / v_border.z, 0.0, 1.0);

    // Along: the long sides waver.
    vec4 side = sheet(along / brush / 41.0 + start * 0.137, 20.0 + sides) * 2.0 - 1.0;
    float edge = half_width + v_params.x * brush * (across < 0.0 ? side.r : side.g);
    // Across: where each bristle starts and ends.
    float s = clamp(across / edge, -1.25, 1.25);
    vec4 end = sheet(0.5 + s / 2.6, ends);
    float slope = (end.a * 80.0 - 40.0) * v_extra.y / edge * 0.55;
    float back = 0.0;
    if (how.z > 0.0)
    {
        float q = clamp((s + 0.62) / 0.66, 0.0, 1.0);
        back = how.z * q * q * (3.0 - 2.0 * q);
        slope += how.z * 6.0 * q * (1.0 - q) / (0.66 * edge);
    }
    float lean = inversesqrt(1.0 + slope * slope);
    float right = (v_border.z - back - end.r * 1.5 * v_extra.y - along) * lean * 0.8;
    float left = (along - end.b * v_extra.z) * 0.9;
    float d = min(edge - abs(across), left);
    float up = across < 0.0 ? 1.0 : -1.0; // the edge near here looks up (1) or down (-1)
    if (left < edge - abs(across))
        up *= 0.5;
    if (right < d)
    {
        d = right;
        up = -slope * lean * 0.6; // (softer between the bristles: words end near there)
    }
    float a = clamp(d / px + 0.5, 0.0, 1.0);

    float shade = 0.0;
    if (a < 1.0 && look.z > 0.0)
    {
        float low = across - clamp(whole * 0.1, 3.0, 9.0);
        vec4 under = sheet(0.5 + clamp(low / edge, -1.25, 1.25) / 2.6, ends);
        float e = min(edge - abs(low), min(v_border.z - back - under.g * 1.5 * v_extra.y - along, along - under.b * v_extra.z));
        shade = look.z * ease((e + 9.0) / 18.0);
    }
    vec2 zone = vec2(1.0), ends_at = vec2(0.0);
    if (art)
    {
        float far = v_border.z - back;
        zone = mix(vec2(v_extra.z * 0.7, v_extra.y * 0.6), vec2(0.10, 0.26) * v_border.z, how.y);
        ends_at = clamp(vec2(1.0 - along / zone.x, 1.0 - (far - along) / zone.y), 0.0, 1.0);
        if (how.y > 0.0)
            shade *= 1.0 - how.y * smoothstep(0.45, 0.95, max(ends_at.x, ends_at.y));
    }
    if (a <= 0.0)
        return vec4(0.03, 0.02, 0.03, shade * v_top.a);

    // The bristles: their ridges, and where each fetches its colour.
    float lane = ribbon ? across * sqrt(whole / half_width) : across;
    vec4 hair = sheet((lane + 3.0 * side.b) / 512.0 + start * 0.061, 24.0) * 2.0 - 1.0;
    vec3 rgb = v_top.rgb;
    if (!art && v_bottom.w >= 0.0)
    {
        vec2 from = (v_virtual + vec2(105.0 * hair.g * (1.0 + 0.5 * side.a), 34.0 * hair.b)) / vec2(1920.0, 1080.0);
        rgb = texture(u_texture, vec2(from.x, (clamp(from.y, 0.008, 0.992) + v_bottom.w) / 3.0)).rgb;
    }
    if (!art && v_bottom.x >= 0.0)
        rgb = mix(unpack(v_bottom.x), rgb, clamp((v_bottom.y + 90.0 * hair.g - along) / 90.0 + 0.5, 0.0, 1.0));
    float ridge = look.x;
    if (art)
    {
        // The picture lies on the bright paint, which shows all round it, unevenly, and between its last bristles.
        float inner = min(min(edge - abs(across) - how.x * (across < 0.0 ? 0.50 + 0.55 * side.b : 0.95 + 0.7 * side.a),
                              along - (0.55 * end.b + 0.12) * v_extra.z - how.x * (1.1 + 0.8 * hair.g)),
                          (v_border.z - back - end.r * 1.5 * v_extra.y - how.x * max(0.0, 1.8 + 6.5 * hair.b) - along) * 0.7);
        float on = how.x > 0.0 ? clamp(inner / px + 0.5, 0.0, 1.0) : 1.0;
        float under = clamp(how.x / 6.0, 0.0, 1.0); // paint for it to melt into
        if (how.y > 0.0)
        {
            on *= mix(1.0, thinned(ends_at, 0.10, how.y, hair), under);
            a *= thinned(ends_at, mix(0.25, 0.50, under), how.y, hair);
        }
        else if (on < 1.0)
            rgb *= 1.0 - 0.30 * exp(-inner * inner / 14.0);
        if (on > 0.0)
            rgb = mix(rgb, picture(v_virtual, ends_at, zone, how.y, hair), on);
        ridge *= mix(1.0, 0.85 + 0.9 * max(ends_at.x, ends_at.y), on);
    }
    rgb *= 1.0 + ridge * (hair.r + hair.a * (0.7 + 0.6 * side.a));
    // Light on the upper edges, shade on the lower ones: it is thick.
    float lit = exp(-(d - 3.0) * (d - 3.0) / 6.8) * clamp(up * 1.2, 0.0, 1.0);
    float dim = exp(-(d - 2.5) * (d - 2.5) / 12.0) * clamp(-up * 1.2, 0.0, 1.0);
    rgb += (1.0 - rgb) * lit * look.y;
    rgb *= 1.0 - 1.1 * dim * look.y;
    return over_shadow(clamp(rgb + dither(), 0.0, 1.0), a, shade);
}

float beside(vec2 p, vec2 a, vec2 b) // px to the right of the way from a to b
{
    vec2 way = b - a, arm = p - a;
    return (way.x * arm.y - way.y * arm.x) * inversesqrt(max(dot(way, way), 1e-6));
}
// v_border and v_extra: the four corners. v_params: seed, amp. v_bottom.x: the shadow.
float cut_inside(vec2 p)
{
    vec2 at = p - v_border.xy;
    float row = 25.0 + mod(floor(v_params.x), 4.0);
    vec2 flat_cuts = sheet(at.x / 2048.0 + v_params.x * 0.137, row).rg * 4.0 - 2.0;
    vec2 tall_cuts = sheet(at.y / 2048.0 + v_params.x * 0.271, row).ba * 4.0 - 2.0;
    return min(min(beside(p, v_border.xy, v_border.zw) + flat_cuts.x * v_params.y,
                   beside(p, v_extra.xy, v_extra.zw) + flat_cuts.y * v_params.y),
               min(beside(p, v_border.zw, v_extra.xy) + tall_cuts.x * v_params.y,
                   beside(p, v_extra.zw, v_border.xy) + tall_cuts.y * v_params.y));
}
vec4 cut_shape(float px)
{
    float a = clamp(cut_inside(v_virtual) / px + 0.5, 0.0, 1.0), shade = 0.0;
    if (a < 1.0 && v_bottom.x > 0.0)
        shade = v_bottom.x * ease((cut_inside(v_virtual - vec2(0.0, 8.0)) + 11.0) / 22.0);
    return over_shadow(v_top.rgb, a, shade);
}

// The same with a picture for its paint (v_top the paint round it, v_params.z: rim, soft, shadow), bursting into a
// splash at its upper right.
float burst_inside(vec2 p, vec2 rim)
{
    float size = 0.95 * (v_extra.y - v_border.w);
    vec2 at = p - mix(v_border.zw, v_extra.xy, 0.40);
    // (Its field is only good near its edge: a disc fills its middle.)
    float splash = max((texture(u_splats, at / size + 0.5).g - 0.5) * 0.12 * size, 0.125 * size - length(at)) - rim.y;
    float d = cut_inside(p) - rim.x, h = clamp(0.5 + 0.5 * (d - splash) / 14.0, 0.0, 1.0);
    return mix(splash, d, h) + 14.0 * h * (1.0 - h);
}
vec4 painted_cut(float px)
{
    vec3 how = unpack(v_params.z) * vec3(64.0, 1.0, 1.0);
    vec2 p = v_virtual;
    float down = clamp((p.y - v_border.y) / (v_extra.w - v_border.y), 0.0, 1.0);
    float from = mix(v_border.x, v_extra.z, down), to = mix(v_border.z, v_extra.x, down), wide = to - from;
    vec2 zone = vec2(0.09, 0.30) * wide;
    vec2 ends_at = how.y > 0.0 ? clamp(vec2(1.0 - (p.x - from) / zone.x, 1.0 - (to + 0.10 * wide - p.x) / zone.y), 0.0, 1.0) : vec2(0.0);
    float d = burst_inside(p, vec2(0.0)), a = clamp(d / px + 0.5, 0.0, 1.0), shade = 0.0;
    vec4 hair = sheet(p.y / 512.0, 24.0) * 2.0 - 1.0;
    // (Ink has no soft edge: the picture melts into it, and it ends as cut.)
    float melted = how.y > 0.0 ? thinned(ends_at, 0.10, how.y, hair) : 1.0;
    if (a < 1.0)
        shade = how.z * ease((burst_inside(p - vec2(0.0, 8.0), vec2(0.0)) + 11.0) / 22.0);
    vec3 rgb = v_top.rgb;
    // Cut by hand: wider at the foot, narrow round the splash.
    float on = how.x > 0.0 && a > 0.0 ? clamp(burst_inside(p, how.x * vec2(0.45 + 1.1 * down, 0.40)) / px + 0.5, 0.0, 1.0) : 1.0;
    on *= melted;
    if (on > 0.0 && a > 0.0)
        rgb = mix(rgb, picture(p, ends_at, zone, how.y, how.y * hair), on);
    return over_shadow(rgb, a, shade);
}

void main()
{
    float px = 1.0 / u_viewport.x; // virtual units per output pixel
    int shape = int(v_params.w + 0.5);
    vec4 fill = blend(v_top, v_bottom, shape == 7 ? v_st.x : v_st.y);
    vec4 color;
    if (shape == 0 || shape == 7)
    {
        float d = corner_box(v_local, v_half, v_params.x);
        color = fill;
        if (v_params.y > 0.0)
        {
            float inner = clamp(0.5 - (d + v_params.y) / px, 0.0, 1.0);
            color = blend(v_border, fill, inner);
        }
        color.a *= clamp(0.5 - d / px, 0.0, 1.0);
    }
    else if (shape == 1)
    {
        float sdf = texture(u_texture, v_uv).r;
        float distance = (sdf - 0.5) * 2.0 * v_params.x + v_params.y;
        color = vec4(fill.rgb, fill.a * clamp(distance / px + 0.5, 0.0, 1.0));
    }
    else if (shape == 2)
    {
        float d = corner_box(v_local, v_half, v_params.x);
        if (v_params.y > 0.0) // a halo: outside the rect only
            color = vec4(fill.rgb, fill.a * 0.5 * (1.0 - smoothstep(0.0, v_params.z, d)) *
                                       clamp(0.5 + d / px, 0.0, 1.0));
        else
            color = vec4(fill.rgb, fill.a * (1.0 - smoothstep(-v_params.z, v_params.z, d)));
    }
    else if (shape == 11 || shape == 14)
        color = stroke(px, shape == 14);
    else if (shape == 15)
        color = painted_cut(px);
    else if (shape == 12)
        color = cut_shape(px);
    else if (shape == 13)
    {
        vec4 four = texture(u_splats, v_uv);
        int which = int(v_params.x + 0.5);
        float d = ((which == 0 ? four.r : which == 1 ? four.g : which == 2 ? four.b : four.a) - 0.5) * 2.0 * 0.06 * 2.0 * v_half.x;
        color = vec4(fill.rgb, fill.a * clamp(d / px + 0.5, 0.0, 1.0));
    }
    else if (shape == 16)
        color = vec4(fill.rgb, fill.a * clamp(0.5 - thorn_shape() / px, 0.0, 1.0));
    else if (shape == 17)
        color = zip_shape(px);
    else if (shape == 18)
        color = beats_shape(px);
    else if (shape == 19)
        color = vec4(fill.rgb, fill.a * stitched(px));
    else if (shape == 20)
        color = vec4(fill.rgb, fill.a * facet_shape(px));
    else if (shape == 21)
        color = vec4(fill.rgb, fill.a * clamp(0.5 - splash_shape() / px, 0.0, 1.0));
    else if (shape == 22)
        color = fan_shape(px);
    else if (shape == 9)
    {
        // CSS linear-gradient(-45deg, ...) at background-size v_extra.y (x 100 %), positioned at
        // v_extra.x across the box: the box's point in the gradient image, then along its line.
        float d = corner_box(v_local, v_half, v_params.x);
        vec2 box = 2.0 * v_half;
        vec2 image = vec2(box.x * v_extra.y, box.y);
        vec2 p = v_local + v_half - vec2((box.x - image.x) * v_extra.x, 0.0);
        vec2 dir = vec2(-0.70710678, -0.70710678); // -45deg: toward the top left
        float t = 0.5 + dot(p - 0.5 * image, dir) / ((image.x + image.y) * 0.70710678);
        float band = t < v_border.y ? (t - v_border.x) / (v_border.y - v_border.x) :
                                      (v_border.z - t) / (v_border.z - v_border.y);
        float a = v_extra.z * clamp(band, 0.0, 1.0);
        a *= fill.a * clamp(0.5 - d / px, 0.0, 1.0);
        color = vec4(1.0, 1.0, 1.0, a + dither() * step(0.0005, a));
    }
    else if (shape == 10)
    {
        // A ring of a turning gradient: WPF's LinearGradientBrush (0,0 -> 1,1 of the box) with a
        // RotateTransform about its centre (the point is turned back into the brush).
        float d = corner_box(v_local, v_half, v_params.x);
        vec2 u = v_local / (2.0 * v_half);
        float c = cos(v_extra.x), s = sin(v_extra.x);
        vec2 b = vec2(c * u.x + s * u.y, -s * u.x + c * u.y) + 0.5;
        float t = clamp(0.5 * (b.x + b.y), 0.0, 1.0);
        vec4 g = t < v_extra.y ? mix(v_top, v_bottom, t / v_extra.y) :
                                 mix(v_bottom, v_border, (t - v_extra.y) / (1.0 - v_extra.y));
        float ring = clamp(0.5 - d / px, 0.0, 1.0) * clamp(0.5 + (d + v_params.y) / px, 0.0, 1.0);
        color = vec4(g.rgb, g.a * ring + dither() * step(0.0005, g.a * ring));
    }
    else if (shape == 3)
    {
        color = texture(u_texture, v_uv) * fill;
    }
    else if (shape == 8)
    {
        float d = corner_box(v_local, v_half, v_params.x);
        color = texture(u_texture, v_uv) * fill;
        if (v_params.z > 0.0) // in a frame
        {
            color = blend(v_border, color, clamp(0.5 - d / px, 0.0, 1.0));
            d -= v_params.z;
        }
        color.a *= clamp(0.5 - d / px, 0.0, 1.0);
    }
    else if (shape == 4)
    {
        vec2 pa = v_virtual - v_extra.xy;
        vec2 ba = v_extra.zw - v_extra.xy;
        float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6), 0.0, 1.0);
        float d = length(pa - ba * h) - 0.5 * v_params.y;
        color = vec4(fill.rgb, fill.a * clamp(0.5 - d / px, 0.0, 1.0));
    }
    else
    {
        float d = triangle(v_local, vec2(0.0, -v_half.y), vec2(-v_half.x, v_half.y),
                           vec2(v_half.x, v_half.y));
        if (v_params.y > 0.0)
            d = abs(d + 0.5 * v_params.y) - 0.5 * v_params.y;
        color = vec4(fill.rgb, fill.a * clamp(0.5 - d / px, 0.0, 1.0));
    }
    if (color.a <= 0.0)
        discard;
    frag_color = color;
}
)";

} // namespace

GlBatch::~GlBatch()
{
    release();
}

void GlBatch::release()
{
    if (buffer_ != 0)
        glDeleteBuffers(1, &buffer_);
    if (vao_ != 0)
        glDeleteVertexArrays(1, &vao_);
    if (program_ != 0)
        glDeleteProgram(program_);
    delete_texture(sheet_);
    delete_texture(splats_);
    sheet_ = splats_ = 0;
    buffer_ = vao_ = program_ = 0;
    capacity_ = 0;
}

bool GlBatch::init()
{
    program_ = build_program("batch2d", kVertex, kFragment);
    if (program_ == 0)
        return false;
    glGenVertexArrays(1, &vao_);
    glGenBuffers(1, &buffer_);
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, buffer_);
    constexpr GLsizei stride = sizeof(Instance);
    for (GLuint attribute = 0; attribute < 6; ++attribute)
    {
        glEnableVertexAttribArray(attribute);
        glVertexAttribPointer(
            attribute, 4, GL_FLOAT, GL_FALSE, stride,
            reinterpret_cast<const void *>(static_cast<std::uintptr_t>(attribute * 16)));
        glVertexAttribDivisor(attribute, 1);
    }
    glBindVertexArray(0);
    return true;
}

std::uint32_t GlBatch::create_font_texture(const Font &font)
{
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, font.atlas_width(), font.atlas_height(), 0, GL_RED,
                 GL_UNSIGNED_BYTE, font.atlas().data());
    // One level only: mip chains leave ps5-opengl's batched fast path.
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    touch(texture); // (the name may have been another picture's)
    return texture;
}

void GlBatch::sync_font_texture(std::uint32_t texture, const Font &font)
{
    int first = 0;
    int last = 0;
    if (texture == 0 || !font.take_changed_rows(&first, &last))
        return;
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, font.atlas_width(), last - first, GL_RED, GL_UNSIGNED_BYTE,
                    font.atlas().data() + static_cast<std::size_t>(first) * font.atlas_width());
    touch(texture);
}

void GlBatch::touch(std::uint32_t texture)
{
    if (texture != 0 && std::find(touched_.begin(), touched_.end(), texture) == touched_.end())
        touched_.push_back(texture);
}

void GlBatch::take_touched(std::vector<std::uint32_t> *out)
{
    for (const std::uint32_t texture : touched_)
        if (std::find(out->begin(), out->end(), texture) == out->end())
            out->push_back(texture);
    touched_.clear();
}

std::uint32_t GlBatch::create_texture(int width, int height, const std::uint8_t *rgba)
{
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    touch(texture); // (the name may have been another picture's)
    return texture;
}

void GlBatch::delete_texture(std::uint32_t texture)
{
    if (texture != 0)
        glDeleteTextures(1, &texture);
}

void GlBatch::draw(const DrawList &list, const Viewport &viewport, int surface_width,
                   int surface_height, std::span<const Rect> parts)
{
    draw_calls_ = 0;
    const auto &instances = list.instances();
    if (instances.empty())
        return;
    // Orphan, then fill: re-specifying storage avoids waiting on the GPU's
    // reads of the previous frame (ps5-opengl drains on same-size reuse).
    glBindBuffer(GL_ARRAY_BUFFER, buffer_);
    capacity_ = std::max(capacity_, instances.size() + 1);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(capacity_ * sizeof(Instance)), nullptr,
                 GL_STREAM_DRAW);
    glBufferSubData(GL_ARRAY_BUFFER, 0,
                    static_cast<GLsizeiptr>(instances.size() * sizeof(Instance)),
                    instances.data());
    if (!parts.empty())
    {
        // Black over the whole screen, after the others: what every part begins with.
        Instance black{};
        black.rect[0] = -viewport.offset_x / viewport.scale - 8.0f, black.rect[1] = -viewport.offset_y / viewport.scale - 8.0f;
        black.rect[2] = static_cast<float>(surface_width) / viewport.scale + 16.0f;
        black.rect[3] = static_cast<float>(surface_height) / viewport.scale + 16.0f;
        black.color_top[3] = black.color_bottom[3] = 1.0f;
        glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(instances.size() * sizeof(Instance)), sizeof(Instance), &black);
        reach_.clear();
        for (const Run &run : list.runs())
            for (std::uint32_t i = run.first; i < run.first + run.count; ++i)
                reach_.push_back(instance_reach(instances[i], run, viewport.scale));
    }

    glViewport(0, 0, surface_width, surface_height);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glUseProgram(program_);
    glUniform4f(0, viewport.scale, viewport.offset_x, viewport.offset_y, 0.0f);
    glUniform2f(1, static_cast<float>(surface_width), static_cast<float>(surface_height));
    glUniform1i(2, 0);
    glUniform1i(3, 1);
    glUniform1i(4, 2);
    glUniform1i(5, 3);
    if (list.brushed())
    {
        if (sheet_ == 0)
        {
            const Image sheet = paint::sheet(), splats = paint::splats();
            sheet_ = create_texture(sheet.width, sheet.height, sheet.rgba.data());
            glBindTexture(GL_TEXTURE_2D, sheet_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            splats_ = create_texture(splats.width, splats.height, splats.rgba.data());
        }
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, sheet_);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, splats_);
    }
    glActiveTexture(GL_TEXTURE0);

    glBindVertexArray(vao_);
    if (parts.empty())
        draw_runs(list, viewport, surface_height, nullptr);
    for (const Rect &part : parts)
        draw_runs(list, viewport, surface_height, &part);
    glDisable(GL_SCISSOR_TEST);
    glBindVertexArray(0);
}

namespace
{
// The surface's pixels a clip takes in, rows from the top.
struct Pixels
{
    float x0, y0, x1, y1;
};
Pixels pixels_of(const Rect &r, const Viewport &viewport)
{
    return {std::floor(r.x * viewport.scale + viewport.offset_x), std::floor(r.y * viewport.scale + viewport.offset_y),
            std::ceil((r.x + r.w) * viewport.scale + viewport.offset_x), std::ceil((r.y + r.h) * viewport.scale + viewport.offset_y)};
}
} // namespace

// Every run, or what of it lies in `part`.
void GlBatch::draw_runs(const DrawList &list, const Viewport &viewport, int surface_height, const Rect *part)
{
    const auto scissor_to = [surface_height](const Pixels &p)
    {
        glScissor(static_cast<GLint>(p.x0), surface_height - static_cast<GLint>(p.y1), static_cast<GLsizei>(std::max(0.0f, p.x1 - p.x0)),
                  static_cast<GLsizei>(std::max(0.0f, p.y1 - p.y0)));
    };
    const auto instances = [this](std::uint32_t first, std::uint32_t count)
    {
        glDrawArraysInstancedBaseInstance(GL_TRIANGLES, 0, 6, static_cast<GLsizei>(count), first);
        ++draw_calls_;
    };
    Pixels whole{};
    Rect near{};
    bool scissor = false;
    if (part != nullptr)
    {
        whole = pixels_of(*part, viewport);
        const float pixel = 1.0f / viewport.scale;
        near = {part->x - pixel, part->y - pixel, part->w + 2.0f * pixel, part->h + 2.0f * pixel};
        glEnable(GL_SCISSOR_TEST);
        scissor = true;
        scissor_to(whole);
        instances(static_cast<std::uint32_t>(list.instances().size()), 1);
    }
    const auto seen = [&](std::uint32_t i)
    {
        const Rect &r = reach_[i];
        return r.x < near.x + near.w && r.x + r.w > near.x && r.y < near.y + near.h && r.y + r.h > near.y;
    };
    GLuint bound_texture = 0, bound_second = 0;
    for (const Run &run : list.runs())
    {
        std::uint32_t first = run.first, end = run.first + run.count;
        while (part != nullptr && first < end && !seen(first))
            ++first;
        while (part != nullptr && first < end && !seen(end - 1))
            --end;
        if (first >= end)
            continue;
        if (run.texture != 0 && run.texture != bound_texture)
        {
            glBindTexture(GL_TEXTURE_2D, run.texture);
            bound_texture = run.texture;
        }
        if (run.second != 0 && run.second != bound_second)
        {
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, run.second);
            glActiveTexture(GL_TEXTURE0);
            bound_second = run.second;
        }
        if (run.clipped)
        {
            Pixels p = pixels_of(run.clip, viewport);
            if (part != nullptr)
                p = {std::max(p.x0, whole.x0), std::max(p.y0, whole.y0), std::min(p.x1, whole.x1), std::min(p.y1, whole.y1)};
            if (!scissor)
                glEnable(GL_SCISSOR_TEST);
            scissor = true;
            scissor_to(p);
        }
        else if (part != nullptr)
            scissor_to(whole);
        else if (scissor)
        {
            glDisable(GL_SCISSOR_TEST);
            scissor = false;
        }
        if (part == nullptr)
        {
            instances(first, end - first);
            continue;
        }
        // (A few that are not seen are drawn along: a call costs more than they do.)
        constexpr std::uint32_t kAlong = 24;
        for (std::uint32_t from = first; from < end;)
        {
            std::uint32_t to = from + 1, last = to;
            for (; to < end && to - last <= kAlong; ++to)
                if (seen(to))
                    last = to + 1;
            instances(from, last - from);
            for (from = last; from < end && !seen(from);)
                ++from;
        }
    }
}

} // namespace pe::gfx
