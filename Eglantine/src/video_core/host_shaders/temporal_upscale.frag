// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Stands in for a game's DLSS evaluation (the tensor-core network cannot run here): a temporal
// upscale. Each frame's input samples are placed where the camera jitter put them and weighted by
// their distance to the output pixel; they accumulate with the previous output, reprojected along
// the game's motion vectors (bicubic) and clipped to the current 3x3 neighbourhood.
// Drawn by both renderers: BlitImageHelper::TemporalUpscale and the NVN direct renderer's vka_dlss.c.

#version 450

layout(binding = 0) uniform sampler2D input_color;
layout(binding = 1) uniform sampler2D motion_vectors;
layout(binding = 2) uniform sampler2D history;
layout(binding = 3, rgba16f) uniform writeonly image2D next_history;

layout(push_constant) uniform PushConstants {
    // The vertex stage's texture scale and offset come first.
    layout(offset = 16) vec2 jitter;  // this frame's sample offset, in input pixels
    vec2 motion_scale;                // motion vector -> UV offset to the previous frame
    float current_weight;             // <0: spatial de-jitter only; 1 ignores the history
    float kernel_scale;               // accumulation kernel distance scale
    float clip_width;                 // neighbourhood clip of still pixels, in deviations
    float clip_motion;                // clip of pixels moving a pixel or more per frame
    float kernel_motion;              // kernel distance scale of moving pixels
    float steady;                     // the share a pixel keeps a frame of a history outside the clip;
                                      // 0: none, and the history's alpha is the recent motion
    ivec2 render_size;                // the part of the input the game rendered, in pixels
    ivec2 input_base;                 // that part's first pixel in the input
    ivec2 motion_base;                // the first motion vector that belongs to it
    ivec2 motion_size;                // how many of them cover it (0: worked out from the sizes)
    ivec2 output_base;                // the output's first pixel in the attachment
};

layout(location = 0) in vec2 texcoord;  // 0 to 1 across the output
layout(location = 0) out vec4 color;

// The blit helper's samplers take unnormalized (texel) coordinates.

// Blending in a range-compressed space keeps bright pixels from dominating the average.
vec3 Compress(vec3 c) {
    return c / (1.0 + max(max(c.r, c.g), c.b));
}

vec3 Expand(vec3 c) {
    c = clamp(c, vec3(0.0), vec3(1.0 - 1.0 / 65504.0));
    return c / (1.0 - max(max(c.r, c.g), c.b));
}

vec3 RgbToYCoCg(vec3 c) {
    return vec3(dot(c, vec3(0.25, 0.5, 0.25)), dot(c, vec3(0.5, 0.0, -0.5)),
                dot(c, vec3(-0.25, 0.5, -0.25)));
}

vec3 YCoCgToRgb(vec3 c) {
    return vec3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}

// Moves value towards the box centre until it lies inside the box.
vec3 ClipToBox(vec3 value, vec3 low, vec3 high) {
    const vec3 center = 0.5 * (low + high);
    const vec3 extent = 0.5 * (high - low) + 1.0 / 65504.0;
    const vec3 offset = value - center;
    const vec3 units = abs(offset / extent);
    const float largest = max(units.x, max(units.y, units.z));
    return largest > 1.0 ? center + offset / largest : value;
}

// Catmull-Rom filtered history from five bilinear fetches: repeated bilinear reprojection would
// blur the accumulated image a little more every frame.
vec3 SampleHistory(vec2 position) {
    const vec2 texel1 = floor(position - 0.5) + 0.5;
    const vec2 f = position - texel1;
    const vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const vec2 w3 = f * f * (-0.5 + 0.5 * f);
    const vec2 w12 = w1 + w2;
    const vec2 texel0 = texel1 - 1.0;
    const vec2 texel3 = texel1 + 2.0;
    const vec2 texel12 = texel1 + w2 / w12;
    vec3 sum = textureLod(history, vec2(texel12.x, texel0.y), 0.0).rgb * (w12.x * w0.y);
    sum += textureLod(history, vec2(texel0.x, texel12.y), 0.0).rgb * (w0.x * w12.y);
    sum += textureLod(history, texel12, 0.0).rgb * (w12.x * w12.y);
    sum += textureLod(history, vec2(texel3.x, texel12.y), 0.0).rgb * (w3.x * w12.y);
    sum += textureLod(history, vec2(texel12.x, texel3.y), 0.0).rgb * (w12.x * w3.y);
    const float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return max(sum / weight, vec3(0.0));
}

// With steady, the history's alpha is a whole number: how lately the pixel's content changed (0 to
// 7), plus 8 times its motion in 15 steps an axis, fine near zero. Half floats hold it exactly.
vec2 MotionStep(vec2 pixels) {
    return clamp(round(2.0 * asinh(2.0 * pixels)), vec2(-7.0), vec2(7.0)) + 7.0;
}

float Note(float change, vec2 motion_step) {
    return round(7.0 * clamp(change, 0.0, 1.0)) + 8.0 * (motion_step.x + 16.0 * motion_step.y);
}

void main() {
    const ivec2 input_size = render_size;
    if (current_weight < 0.0) {
        const vec2 position = clamp(texcoord * vec2(input_size) + jitter,
                                    vec2(0.5), vec2(input_size) - vec2(0.5));
        color = vec4(textureLod(input_color, position + vec2(input_base), 0.0).rgb, 1.0);
        imageStore(next_history, ivec2(gl_FragCoord.xy) - output_base, color);
        return;
    }
    // A rendered region sits on the same pixel grid in the colour and the motion targets, whatever
    // their sizes; without one, the motion vectors cover the whole input at their own scale.
    const bool has_region = render_size != textureSize(input_color, 0);
    const ivec2 vectors = motion_size.x > 0 ? motion_size
                          : has_region      ? render_size
                                            : textureSize(motion_vectors, 0);
    // The output pixel's centre in input pixels. Input texel k sampled the scene at k + 0.5 - jitter
    // (the sign measured against consecutive frames).
    const vec2 target = texcoord * vec2(input_size);
    const ivec2 nearest = ivec2(floor(target + jitter));

    // The longest motion around the pixel, so that an edge follows the object in front.
    vec2 motion = vec2(0.0);
    float longest = -1.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            // The motion vectors can be at another scale than the colour (resolution scaling).
            const ivec2 input_texel = clamp(nearest + ivec2(x, y), ivec2(0), input_size - 1);
            const ivec2 texel = clamp(ivec2((vec2(input_texel) + 0.5) * vec2(vectors) /
                                            vec2(input_size)),
                                      ivec2(0), vectors - 1);
            const vec2 candidate = texelFetch(motion_vectors, motion_base + texel, 0).rg;
            const float length_squared = dot(candidate, candidate);
            if (length_squared > longest) {
                longest = length_squared;
                motion = candidate;
            }
        }
    }
    const vec2 previous = texcoord + motion * motion_scale;
    // Still pixels: a narrow kernel (detail from many jitter positions accumulates)
    // and a looser clip (keeps detail only some positions sample, e.g. thin bars). Moving pixels
    // (a quarter pixel or more per frame): the wide kernel and tight clip, as their history is unreliable.
    // The history's alpha remembers recent motion, decaying over a few frames: background that a
    // moving object has just uncovered has no motion of its own but a history of that object.
    const vec2 history_position = previous * vec2(textureSize(history, 0));
    const vec2 motion_pixels = motion * motion_scale * vec2(textureSize(history, 0));
    const float moved = smoothstep(0.02, 0.25, length(motion_pixels));
    // Changed: the content is another than the history's. With steady that is also where the last
    // frame moved another way: there something else covered the pixel.
    const vec2 motion_step = MotionStep(motion_pixels);
    float changed;
    if (steady > 0.0) {
        const ivec2 texel = clamp(ivec2(floor(history_position)), ivec2(0), textureSize(history, 0) - 1);
        const float note = texelFetch(history, texel, 0).a;
        const vec2 last_step = vec2(mod(floor(note / 8.0), 16.0), floor(note / 128.0));
        const vec2 differs = abs(last_step - motion_step);
        changed = max(differs.x, differs.y) > 1.5 ? 1.0 : mod(note, 8.0) / 7.0;
    } else {
        changed = textureLod(history, history_position, 0.0).a;
    }
    const float moving = max(moved, changed);
    const float kernel = mix(kernel_scale, kernel_motion, moving);
    const float clip = mix(clip_width, clip_motion, moving);

    vec3 filtered = vec3(0.0);
    float total_weight = 0.0;
    float nearest_weight = 0.0;
    vec3 sum = vec3(0.0);
    vec3 squares = vec3(0.0);
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            const ivec2 texel = clamp(nearest + ivec2(x, y), ivec2(0), input_size - 1);
            const vec3 sample_color = RgbToYCoCg(Compress(texelFetch(input_color, input_base + texel, 0).rgb));
            // A Blackman-Harris-like window over the sample's distance to the output pixel.
            const vec2 distance = (vec2(texel) + 0.5 - jitter - target) * kernel;
            const float weight = exp(-2.29 * dot(distance, distance));
            filtered += sample_color * weight;
            total_weight += weight;
            nearest_weight = max(nearest_weight, weight);
            sum += sample_color;
            squares += sample_color * sample_color;
        }
    }
    const vec3 current = filtered / max(total_weight, 1e-6);
    const vec3 mean = sum / 9.0;
    const vec3 deviation = sqrt(max(squares / 9.0 - mean * mean, vec3(0.0)));
    const vec3 low = mean - clip * deviation;
    const vec3 high = mean + clip * deviation;

    // A frame whose samples land close to this pixel counts more; one whose samples land between
    // pixels mostly keeps the history (from other jitter positions) there.
    float weight = current_weight * nearest_weight;
    vec3 result = current;
    float remembered = max(moved, 0.85 * moving);
    if (current_weight >= 1.0 || any(lessThan(previous, vec2(0.0))) ||
        any(greaterThan(previous, vec2(1.0)))) {
        // No usable history: the wide kernel, as a narrow one would show the input's pixels.
        vec3 wide = vec3(0.0);
        float wide_total = 0.0;
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                const ivec2 texel = clamp(nearest + ivec2(x, y), ivec2(0), input_size - 1);
                const vec2 distance = vec2(texel) + 0.5 - jitter - target;
                const float wide_weight = exp(-2.29 * dot(distance, distance));
                wide += RgbToYCoCg(Compress(texelFetch(input_color, input_base + texel, 0).rgb)) * wide_weight;
                wide_total += wide_weight;
            }
        }
        result = wide / wide_total;
        remembered = 1.0;
    } else {
        const vec3 unclipped = RgbToYCoCg(Compress(SampleHistory(history_position)));
        // A line thinner than an input pixel is missed by some frames' samples: with steady it fades
        // over a few frames instead. Where the content changed, the history is clipped in full and
        // this frame counts more, so that what was there before is gone at once.
        const vec3 past = mix(ClipToBox(unclipped, low, high), unclipped, steady * (1.0 - changed) * (1.0 - 0.25 * moved));
        if (steady > 0.0) {
            weight = max(weight, 0.7 * changed);
        }
        result = mix(past, current, weight);
        // A history far outside the neighbourhood means the content changed without
        // motion vectors (some animations have none): treat the pixel as moving for a while.
        const vec3 extent = 0.5 * (high - low) + 1.0 / 65504.0;
        const vec3 units = abs(unclipped - 0.5 * (low + high)) / extent;
        const float outside = smoothstep(1.25, 2.5, max(units.x, max(units.y, units.z)));
        // With steady, a frame outside is half a change: samples that miss a thin line are one, too.
        remembered = steady > 0.0 ? 0.4 * changed + 0.4 * outside : max(remembered, outside);
    }
    color = vec4(Expand(YCoCgToRgb(result)), 1.0);
    imageStore(next_history, ivec2(gl_FragCoord.xy) - output_base, vec4(color.rgb, steady > 0.0 ? Note(remembered, motion_step) : remembered));
}
