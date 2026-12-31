// SPDX-License-Identifier: GPL-3.0-or-later
#version 450
#extension GL_GOOGLE_include_directive : enable
layout(push_constant) uniform Text { uint glyphs[28]; uint width; uint x; uint y; uint loading; } text;
layout(location = 0) out vec4 color;
// The loading screen's lettering (kLoadingWords, loading_glyphs.h), which the window pass puts in a
// storage buffer once (window_adapt_pass.cpp).
layout(std430, set = 0, binding = 0) readonly buffer LoadingWords { uint words[]; } loading_words;
uint loading_word(int index) { return loading_words.words[index]; }
#include "loading_text.glsl"
#include "loading_scene.glsl"
void main() {
    // Vulkan push-constant arrays require dynamically uniform indices. Load
    // each word at a constant index before the per-pixel local-array lookup.
    uint glyphs[28] = uint[28](
        text.glyphs[0], text.glyphs[1], text.glyphs[2], text.glyphs[3],
        text.glyphs[4], text.glyphs[5], text.glyphs[6], text.glyphs[7],
        text.glyphs[8], text.glyphs[9], text.glyphs[10], text.glyphs[11],
        text.glyphs[12], text.glyphs[13], text.glyphs[14], text.glyphs[15],
        text.glyphs[16], text.glyphs[17], text.glyphs[18], text.glyphs[19],
        text.glyphs[20], text.glyphs[21], text.glyphs[22], text.glyphs[23],
        text.glyphs[24], text.glyphs[25], text.glyphs[26], text.glyphs[27]);
    if (text.loading == 0xffffffffu) {
        // The achievement pop-up (hud.h, PopupPicture): x and y are its top left corner, the first two words its
        // size, the third its strength; the buffer holds its pixels, R in the low byte.
        ivec2 at = ivec2(gl_FragCoord.xy) - ivec2(int(text.x), int(text.y));
        if (at.x < 0 || at.y < 0 || at.x >= int(glyphs[0]) || at.y >= int(glyphs[1])) discard;
        color = unpackUnorm4x8(loading_word(at.y * int(glyphs[0]) + at.x));
        color.a *= float(glyphs[2]) / 255.0;
        return;
    }
    if (text.loading == 0xfffffffeu) {
        // The users' page (kHudPageMark): a picture over the whole frame, x and y the frame's size. The game is dark
        // behind it.
        ivec2 size = ivec2(glyphs[0], glyphs[1]);
        vec2 at = gl_FragCoord.xy * vec2(size) / vec2(text.x, text.y) - 0.5;
        ivec2 low = ivec2(floor(at));
        vec2 part = at - vec2(low);
        vec4 sum = vec4(0.0);
        for (int i = 0; i < 4; ++i) {
            ivec2 corner = ivec2(i & 1, i >> 1);
            ivec2 pixel = clamp(low + corner, ivec2(0), size - 1);
            vec4 texel = unpackUnorm4x8(loading_word(pixel.y * size.x + pixel.x));
            vec2 weight = mix(1.0 - part, part, vec2(corner));
            sum += vec4(texel.rgb * texel.a, texel.a) * weight.x * weight.y;
        }
        const vec4 dark = vec4(0.020, 0.027, 0.035, 0.84);
        float alpha = sum.a + dark.a * (1.0 - sum.a);
        color = vec4((sum.rgb + dark.rgb * dark.a * (1.0 - sum.a)) / alpha, alpha);
        return;
    }
    if (text.loading != 0u) {
        // The loading screen: x and y carry the picture's size, loading the milliseconds since
        // it began (plus one), the glyphs' words what the start is doing (hud.h). Vulkan counts
        // rows from the top.
        vec2 size = vec2(float(text.x), float(text.y));
        uint state[24];
        for (int i = 0; i < 24; ++i) state[i] = glyphs[i];
        vec2 pixel = vec2(gl_FragCoord.x, size.y - gl_FragCoord.y);
        float seconds = float(text.loading - 1u) * 0.001;
        color = vec4(loading_scene(pixel, size, seconds, state), loading_cover(pixel, size, seconds, state[5]));
        return;
    }
    // The overlay: x and y are where its text starts, width the rows its cells are laid out
    // for (a glyph's cell is 4 pixels in a picture 1080 rows high at 1x; hud.h, PlaceHud). Two
    // glyphs to a word, the even one in the low half (hud.h, HudText).
    ivec2 p = ivec2(gl_FragCoord.xy) - ivec2(text.x, text.y);
    float cell_size = 4.0 * float(text.width) / 1080.0;
    bool ink = false;
    if (p.x >= 0 && p.y >= 0) {
        ivec2 cell = ivec2(vec2(p) / cell_size);
        int i = cell.x / 4;
        int x = cell.x % 4;
        if (i < 56 && x < 3 && cell.y < 5) {
            uint glyph = (glyphs[i >> 1] >> uint((i & 1) * 16)) & 0x7fffu;
            ink = ((glyph >> uint((4 - cell.y) * 3 + 2 - x)) & 1u) != 0u;
        }
    }
    color = ink ? vec4(0.9, 0.95, 1.0, 1.0) : vec4(0.025, 0.04, 0.075, 0.5);
}
