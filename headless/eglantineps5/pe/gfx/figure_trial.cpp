// EglantinePS5 - A self-test of the OpenGL features a 3D figure needs.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/figure_trial.hpp"

#include "pe/core/log.hpp"
#include "pe/gfx/gl_program.hpp"
#include "pe/gfx/gl_state.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pe::gfx
{

namespace
{

constexpr int kSmall = 64;
// A figure 1080 points high, drawn at twice its size.
constexpr int kWide = 1188;
constexpr int kHigh = 2160;

// Places, a direction, four bone numbers, their shares and a piece number: what a figure's points have.
struct Point
{
    float place[3];
    std::int8_t direction[4];
    std::uint8_t bones[4];
    std::uint8_t shares[4];
    std::uint32_t piece;
};

constexpr const char *kFigureVertex = R"(
layout(location = 0) in vec3 a_place;
layout(location = 1) in vec3 a_direction;
layout(location = 2) in uvec4 a_bones;
layout(location = 3) in vec4 a_shares;
layout(location = 4) in uint a_piece;
uniform sampler2D u_bones;
uniform mat4 u_view;
out vec3 v_direction;
out float v_depth;
flat out uint v_piece;
mat4 bone(uint i)
{
    int x = int(i) * 4;
    return mat4(texelFetch(u_bones, ivec2(x, 0), 0), texelFetch(u_bones, ivec2(x + 1, 0), 0),
                texelFetch(u_bones, ivec2(x + 2, 0), 0), texelFetch(u_bones, ivec2(x + 3, 0), 0));
}
void main()
{
    mat4 m = bone(a_bones.x) * a_shares.x + bone(a_bones.y) * a_shares.y +
             bone(a_bones.z) * a_shares.z + bone(a_bones.w) * a_shares.w;
    vec4 p = m * vec4(a_place, 1.0);
    v_direction = mat3(m) * a_direction;
    v_depth = p.z;
    v_piece = a_piece;
    gl_Position = u_view * p;
}
)";

constexpr const char *kFigureFragment = R"(
in vec3 v_direction;
in float v_depth;
flat in uint v_piece;
layout(location = 0) out vec4 o_place;
layout(location = 1) out vec4 o_light;
void main()
{
    o_place = vec4(0.25, 0.75, 0.0, 1.0);
    o_light = vec4(max(dot(normalize(v_direction), vec3(0.0, 0.6, 0.8)), 0.0), v_depth,
                   float(v_piece), 1.0);
}
)";

constexpr const char *kWholeVertex = R"(
void main()
{
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
)";

// Reads both pictures back: places in 8-bit steps, depth and piece number.
constexpr const char *kReadFragment = R"(
uniform sampler2D u_a;
uniform sampler2D u_b;
out vec4 o_color;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 a = texelFetch(u_a, p, 0);
    vec4 b = texelFetch(u_b, p, 0);
    o_color = vec4(a.x, a.y, b.y * 0.5 + 0.5, b.z / 255.0);
}
)";

// The two kinds of whole-picture work a figure needs: light evened out along a row or column, and
// the nearest line start along a row or column (each with as many reads as the figure's own).
constexpr const char *kEvenFragment = R"(
uniform sampler2D u_a;
uniform sampler2D u_b;
uniform ivec2 u_way;
out vec4 o_color;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy), end = textureSize(u_b, 0) - 1;
    vec4 g = texelFetch(u_b, p, 0);
    if (g.w < 0.5)
    {
        o_color = vec4(0.0);
        return;
    }
    float sum = g.x, weight = 1.0;
    for (int side = -1; side <= 1; side += 2)
        for (int i = 1; i <= 9; ++i)
        {
            ivec2 q = clamp(p + u_way * side * i * 2, ivec2(0), end);
            vec4 h = texelFetch(u_b, q, 0);
            if (h.w < 0.5 || abs(h.y - g.y) > 0.2)
                break;
            float k = exp(-0.02 * float(i * i));
            sum += k * h.x;
            weight += k;
        }
    o_color = vec4(sum / weight + texelFetch(u_a, p, 0).x * 0.0, 0.0, 0.0, 1.0);
}
)";

constexpr const char *kNearFragment = R"(
uniform sampler2D u_a;
uniform sampler2D u_b;
uniform ivec2 u_way;
out vec4 o_color;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy), end = textureSize(u_a, 0) - 1;
    float best = -1.0e9;
    vec4 found = vec4(0.0);
    for (int i = -10; i <= 10; ++i)
    {
        vec4 e = texelFetch(u_a, clamp(p + u_way * i, ivec2(0), end), 0);
        float v = e.x - length(e.yz + vec2(u_way * i));
        if (v > best)
        {
            best = v;
            found = e;
        }
    }
    o_color = found;
}
)";

struct Format
{
    const char *name;
    GLenum inside, layout, kind;
    int bytes;
};

constexpr std::array<Format, 11> kFormats{{
    {"RGBA8", GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4},
    {"R8", GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1},
    {"RG8", GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2},
    {"RG16", GL_RG16, GL_RG, GL_UNSIGNED_SHORT, 4},
    {"RGB10_A2", GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 4},
    {"R16F", GL_R16F, GL_RED, GL_HALF_FLOAT, 2},
    {"RG16F", GL_RG16F, GL_RG, GL_HALF_FLOAT, 4},
    {"RGBA16F", GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8},
    {"R32F", GL_R32F, GL_RED, GL_FLOAT, 4},
    {"R16UI", GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT, 2},
    {"RGBA8UI", GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, 4},
}};

double ms_since(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

GLenum take_errors()
{
    GLenum first = GL_NO_ERROR;
    // Bounded: a lost context reports an error for ever.
    for (int i = 0; i < 16; ++i)
    {
        const GLenum error = glGetError();
        if (error == GL_NO_ERROR)
            break;
        if (first == GL_NO_ERROR)
            first = error;
    }
    return first;
}

} // namespace

struct FigureTrial::Work
{
    std::string note;
    bool over = false;
    bool skipped = false;
    int at = 0;
    int waited = 0;
    int good = 0;
    int bad = 0;
    bool usable = true; // the checks the heavy steps build on
    std::vector<GLuint> textures, framebuffers, renderbuffers, buffers, arrays, programs;
    GLuint figure = 0, read = 0, even = 0, near = 0;
    GLuint bones = 0;
    GLuint small_array = 0;
    GLsync fence = nullptr;
    // The heavy steps' pictures.
    GLuint place = 0, light = 0, even_a = 0, even_b = 0, near_a = 0, near_b = 0;
    GLuint figure_target = 0;
    std::array<GLuint, 4> targets{};
    GLuint heavy_array = 0;
    GLsizei heavy_count = 0;
    int heavy_step = 0;

    void line(bool ok, const char *what, const std::string &more)
    {
        ++(ok ? good : bad);
        sys::log("EDEN_FIGURE_TRIAL %s %s%s%s", ok ? "ok  " : "FAIL", what, more.empty() ? "" : ": ",
                 more.c_str());
    }

    bool write_note(const char *step) const
    {
        std::FILE *file = std::fopen(note.c_str(), "wb");
        if (file == nullptr)
            return false;
        bool ok = std::fputs(step, file) >= 0 && std::fflush(file) == 0;
        ok = ::fsync(fileno(file)) == 0 && ok;
        return std::fclose(file) == 0 && ok;
    }

    GLuint texture(GLenum inside, GLenum layout, GLenum kind, int width, int height, const void *data = nullptr)
    {
        GLuint name = 0;
        glGenTextures(1, &name);
        textures.push_back(name);
        glBindTexture(GL_TEXTURE_2D, name);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(inside), width, height, 0, layout, kind, data);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return name;
    }

    // A place to draw into; 0 when the driver does not take it.
    GLuint target(std::initializer_list<GLuint> colors, GLenum depth_format, int width, int height)
    {
        GLuint name = 0;
        glGenFramebuffers(1, &name);
        framebuffers.push_back(name);
        glBindFramebuffer(GL_FRAMEBUFFER, name);
        std::array<GLenum, 4> lists{GL_NONE, GL_NONE, GL_NONE, GL_NONE};
        GLsizei count = 0;
        for (const GLuint color : colors)
        {
            const GLenum attachment = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(count);
            glFramebufferTexture2D(GL_FRAMEBUFFER, attachment, GL_TEXTURE_2D, color, 0);
            lists[static_cast<std::size_t>(count++)] = attachment;
        }
        if (count > 0)
            glDrawBuffers(count, lists.data());
        if (depth_format != GL_NONE)
        {
            GLuint depth = 0;
            glGenRenderbuffers(1, &depth);
            renderbuffers.push_back(depth);
            glBindRenderbuffer(GL_RENDERBUFFER, depth);
            glRenderbufferStorage(GL_RENDERBUFFER, depth_format, width, height);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        }
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE ? name : 0;
    }

    GLuint mesh(const std::vector<Point> &points, const std::vector<std::uint32_t> &order)
    {
        GLuint array = 0;
        std::array<GLuint, 2> made{};
        glGenVertexArrays(1, &array);
        arrays.push_back(array);
        glGenBuffers(2, made.data());
        buffers.insert(buffers.end(), made.begin(), made.end());
        glBindVertexArray(array);
        glBindBuffer(GL_ARRAY_BUFFER, made[0]);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(points.size() * sizeof(Point)), points.data(),
                     GL_STATIC_DRAW);
        const auto offset_of = [](std::size_t offset) { return reinterpret_cast<const void *>(offset); };
        constexpr GLsizei stride = sizeof(Point);
        for (GLuint i = 0; i < 5; ++i)
            glEnableVertexAttribArray(i);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, offset_of(offsetof(Point, place)));
        glVertexAttribPointer(1, 4, GL_BYTE, GL_TRUE, stride, offset_of(offsetof(Point, direction)));
        glVertexAttribIPointer(2, 4, GL_UNSIGNED_BYTE, stride, offset_of(offsetof(Point, bones)));
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, offset_of(offsetof(Point, shares)));
        glVertexAttribIPointer(4, 1, GL_UNSIGNED_INT, stride, offset_of(offsetof(Point, piece)));
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, made[1]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(order.size() * sizeof(std::uint32_t)),
                     order.data(), GL_STATIC_DRAW);
        glBindVertexArray(0);
        return array;
    }

    void use(GLuint program, GLuint a, GLuint b) const
    {
        glUseProgram(program);
        glUniform1i(glGetUniformLocation(program, "u_a"), 0);
        glUniform1i(glGetUniformLocation(program, "u_b"), 1);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, b);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, a);
    }

    void draw_figure(GLuint into, GLuint array, GLsizei count, int width, int height) const
    {
        glBindFramebuffer(GL_FRAMEBUFFER, into);
        glViewport(0, 0, width, height);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        constexpr std::array<GLfloat, 4> none{};
        constexpr GLfloat far = 1.0f;
        glClearBufferfv(GL_COLOR, 0, none.data());
        glClearBufferfv(GL_COLOR, 1, none.data());
        glClearBufferfv(GL_DEPTH, 0, &far);
        glUseProgram(figure);
        // Column by column; nearer is a larger z in the scene, so it is turned round here.
        constexpr std::array<GLfloat, 16> view{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -0.5f, 0, 0, 0, 0, 1};
        glUniformMatrix4fv(glGetUniformLocation(figure, "u_view"), 1, GL_FALSE, view.data());
        glUniform1i(glGetUniformLocation(figure, "u_bones"), 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, bones);
        glBindVertexArray(array);
        glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_INT, nullptr);
        glDisable(GL_DEPTH_TEST);
    }

    void whole(GLuint into, int width, int height) const
    {
        glBindFramebuffer(GL_FRAMEBUFFER, into);
        glViewport(0, 0, width, height);
        glBindVertexArray(small_array);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    // The steps. Each returns true when it is done, false to be called again after the next frame.
    bool facts()
    {
        const auto text = [](GLenum name) {
            const auto *value = reinterpret_cast<const char *>(glGetString(name));
            return std::string(value != nullptr ? value : "?");
        };
        std::array<GLint, 6> limit{};
        glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &limit[0]);
        glGetIntegerv(GL_MAX_DRAW_BUFFERS, &limit[1]);
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit[2]);
        glGetIntegerv(GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, &limit[3]);
        glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &limit[4]);
        glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &limit[5]);
        char line_text[256];
        std::snprintf(line_text, sizeof(line_text),
                      "%s; colour targets %d, drawn at once %d, texture %d, read by a vertex %d, "
                      "inputs %d, renderbuffer %d",
                      text(GL_RENDERER).c_str(), limit[0], limit[1], limit[2], limit[3], limit[4], limit[5]);
        const bool enough = limit[1] >= 2 && limit[2] >= kHigh && limit[3] >= 1 && limit[4] >= 8 && limit[5] >= kHigh;
        usable = usable && enough;
        line(enough, "limits", line_text);
        return true;
    }

    bool format()
    {
        const Format &f = kFormats[static_cast<std::size_t>(waited)];
        const GLuint color = texture(f.inside, f.layout, f.kind, kSmall, kSmall);
        const GLuint into = target({color}, GL_NONE, kSmall, kSmall);
        std::string more;
        bool ok = into != 0;
        if (!ok)
            more = "not taken as a drawing target";
        else
        {
            const bool whole_numbers = f.layout == GL_RED_INTEGER || f.layout == GL_RGBA_INTEGER;
            constexpr std::array<GLuint, 4> number{201, 0, 0, 1};
            constexpr std::array<GLfloat, 4> part{0.75f, 0.0f, 0.0f, 1.0f};
            if (whole_numbers)
                glClearBufferuiv(GL_COLOR, 0, number.data());
            else
                glClearBufferfv(GL_COLOR, 0, part.data());
            float value = 0.0f;
            if (whole_numbers)
            {
                std::array<GLuint, 4> back{};
                glReadPixels(5, 7, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, back.data());
                value = static_cast<float>(back[0]);
                ok = back[0] == number[0];
            }
            else
            {
                std::array<GLfloat, 4> back{};
                glReadPixels(5, 7, 1, 1, GL_RGBA, GL_FLOAT, back.data());
                value = back[0];
                ok = std::fabs(back[0] - part[0]) < 0.01f;
            }
            char text[64];
            std::snprintf(text, sizeof(text), "cleared and read back %.3f", static_cast<double>(value));
            more = text;
        }
        const GLenum error = take_errors();
        if (error != GL_NO_ERROR)
        {
            ok = false;
            more += ", error 0x" + hex(error);
        }
        line(ok, (std::string{"picture "} + f.name).c_str(), more);
        return ++waited >= static_cast<int>(kFormats.size());
    }

    static std::string hex(unsigned value)
    {
        char text[16];
        std::snprintf(text, sizeof(text), "%x", value);
        return text;
    }

    bool shaders()
    {
        const auto start = std::chrono::steady_clock::now();
        figure = build_program("figure trial", kFigureVertex, kFigureFragment);
        read = build_program("figure trial read", kWholeVertex, kReadFragment);
        even = build_program("figure trial even", kWholeVertex, kEvenFragment);
        near = build_program("figure trial near", kWholeVertex, kNearFragment);
        for (const GLuint program : {figure, read, even, near})
            if (program != 0)
                programs.push_back(program);
        const bool ok = figure != 0 && read != 0 && even != 0 && near != 0 && take_errors() == GL_NO_ERROR;
        usable = usable && ok;
        char text[64];
        std::snprintf(text, sizeof(text), "4 programs in %.0f ms", ms_since(start));
        line(ok, "shaders", text);
        return true;
    }

    // Two squares over each other, the nearer one drawn first, each moved into place by its bone.
    bool drawing()
    {
        std::array<GLfloat, 3 * 16> matrices{};
        for (std::size_t bone = 0; bone < 3; ++bone)
            for (std::size_t i = 0; i < 4; ++i)
                matrices[bone * 16 + i * 5] = 1.0f;
        matrices[1 * 16 + 12] = -0.25f; // bone 1: to the left and nearer
        matrices[1 * 16 + 14] = 0.5f;
        matrices[2 * 16 + 12] = 0.25f; // bone 2: to the right and farther
        matrices[2 * 16 + 14] = -0.5f;
        bones = texture(GL_RGBA32F, GL_RGBA, GL_FLOAT, 12, 1, matrices.data());
        std::vector<Point> points;
        for (const int bone : {1, 2})
            for (const auto &[x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}})
                points.push_back({{x, y, 0.0f}, {0, 0, 127, 0}, {static_cast<std::uint8_t>(bone), 0, 0, 0},
                                  {255, 0, 0, 0}, bone == 1 ? 40u : 200u});
        glGenVertexArrays(1, &small_array); // the whole-picture steps have no points of their own
        arrays.push_back(small_array);
        const GLuint array = mesh(points, {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7});
        const GLuint a = texture(GL_RG16, GL_RG, GL_UNSIGNED_SHORT, kSmall, kSmall);
        const GLuint b = texture(GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, kSmall, kSmall);
        GLuint into = 0;
        for (const auto &[name, format_] : {std::pair{"depth 24", GL_DEPTH_COMPONENT24},
                                           {"depth 32F", GL_DEPTH_COMPONENT32F},
                                           {"depth 16", GL_DEPTH_COMPONENT16}})
        {
            into = target({a, b}, static_cast<GLenum>(format_), kSmall, kSmall);
            const GLenum error = take_errors();
            line(into != 0 && error == GL_NO_ERROR, name,
                 into != 0 ? "with two colour targets" : "not taken with two colour targets");
            if (into == 0)
                continue;
            draw_figure(into, array, 12, kSmall, kSmall);
            const GLuint color = texture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, kSmall, kSmall);
            const GLuint result = target({color}, GL_NONE, kSmall, kSmall);
            if (result == 0)
            {
                line(false, "reading back", "no picture");
                usable = false;
                continue;
            }
            use(read, a, b);
            whole(result, kSmall, kSmall);
            std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kSmall) * kSmall * 4);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, kSmall, kSmall, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            const auto pixel = [&pixels](int x, int y) {
                return pixels.data() + (static_cast<std::size_t>(y) * kSmall + static_cast<std::size_t>(x)) * 4;
            };
            const auto is = [](int value, int wanted) { return std::abs(value - wanted) <= 2; };
            const std::uint8_t *left = pixel(12, 32), *middle = pixel(32, 32), *right = pixel(52, 32), *out = pixel(2, 2);
            const bool numbers = is(left[3], 40) && is(right[3], 200);
            const bool moved = numbers && out[3] == 0 && out[0] == 0;
            const bool depth = is(middle[3], 40);
            const bool two = is(left[0], 64) && is(left[1], 191) && is(left[2], 191) && is(right[2], 64);
            const GLenum draw_error = take_errors();
            usable = usable && numbers && moved && depth && two && draw_error == GL_NO_ERROR;
            char seen[160];
            std::snprintf(seen, sizeof(seen), "left %d,%d,%d,%d middle %d,%d,%d,%d right %d,%d,%d,%d error 0x%x",
                          left[0], left[1], left[2], left[3], middle[0], middle[1], middle[2], middle[3], right[0],
                          right[1], right[2], right[3], draw_error);
            line(numbers, "whole-number points (8 and 32 bit)", seen);
            line(moved, "bones read from a float picture", "");
            line(depth, "nearer hides farther", "");
            line(two, "two targets, 16-bit and half float", "");
        }
        return true;
    }

    // Asked without waiting: does a fence come back?
    bool fences()
    {
        if (fence == nullptr && waited == 0)
        {
            fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            glFlush();
            if (fence == nullptr)
            {
                line(false, "fence", "not made");
                return true;
            }
        }
        const GLenum state = glClientWaitSync(fence, 0, 0);
        const bool done = state == GL_ALREADY_SIGNALED || state == GL_CONDITION_SATISFIED;
        if (!done && ++waited < 120)
            return false;
        char text[64];
        std::snprintf(text, sizeof(text), "%s after %d frames", done ? "came back" : "still open", waited);
        line(done, "fence", text);
        glDeleteSync(fence);
        fence = nullptr;
        (void)take_errors();
        return true;
    }

    // The memory and the points of a real figure: 119,040 triangles.
    bool heavy_make()
    {
        if (!usable)
        {
            sys::log("EDEN_FIGURE_TRIAL skip a figure's size: a check before it failed");
            return true;
        }
        const auto start = std::chrono::steady_clock::now();
        constexpr int around = 240, up = 248;
        std::vector<Point> points;
        std::vector<std::uint32_t> order;
        points.reserve(static_cast<std::size_t>(around + 1) * (up + 1));
        order.reserve(static_cast<std::size_t>(around) * up * 6);
        for (int y = 0; y <= up; ++y)
            for (int x = 0; x <= around; ++x)
            {
                const float turn = static_cast<float>(x) / around * 6.2831853f, s = std::sin(turn), c = std::cos(turn);
                points.push_back({{c * 0.6f, static_cast<float>(y) / up * 1.8f - 0.9f, s * 0.6f},
                                  {static_cast<std::int8_t>(c * 127.0f), 0, static_cast<std::int8_t>(s * 127.0f), 0},
                                  {0, 0, 0, 0},
                                  {153, 51, 51, 0},
                                  static_cast<std::uint32_t>(x / 24 + 1)});
            }
        for (std::uint32_t y = 0; y < up; ++y)
            for (std::uint32_t x = 0; x < around; ++x)
            {
                const std::uint32_t a = y * (around + 1) + x, b = a + around + 1;
                order.insert(order.end(), {a, a + 1, b + 1, a, b + 1, b});
            }
        heavy_array = mesh(points, order);
        heavy_count = static_cast<GLsizei>(order.size());
        place = texture(GL_RG16, GL_RG, GL_UNSIGNED_SHORT, kWide, kHigh);
        light = texture(GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, kWide, kHigh);
        even_a = texture(GL_R16F, GL_RED, GL_HALF_FLOAT, kWide, kHigh);
        even_b = texture(GL_R16F, GL_RED, GL_HALF_FLOAT, kWide, kHigh);
        near_a = texture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, kWide, kHigh);
        near_b = texture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, kWide, kHigh);
        figure_target = target({place, light}, GL_DEPTH_COMPONENT32F, kWide, kHigh);
        const std::array<GLuint, 4> pictures{even_a, even_b, near_a, near_b};
        for (std::size_t i = 0; i < pictures.size(); ++i)
            targets[i] = target({pictures[i]}, GL_NONE, kWide, kHigh);
        const GLenum error = take_errors();
        const bool ok = figure_target != 0 && targets[0] != 0 && targets[1] != 0 && targets[2] != 0 &&
                        targets[3] != 0 && error == GL_NO_ERROR;
        usable = ok;
        char text[128];
        std::snprintf(text, sizeof(text), "%d triangles, %dx%d, %.0f MB of pictures, made in %.0f ms, error 0x%x",
                      static_cast<int>(heavy_count / 3), kWide, kHigh, kWide * 28.0 * kHigh / 1048576.0,
                      ms_since(start), error);
        line(ok, "a figure's size", text);
        return true;
    }

    // One kind of work per step, eight times. glFinish is a wait the driver itself bounds; its own
    // timer is only a clock around the same wait, so the clock is read here.
    bool heavy_draw()
    {
        if (!usable || heavy_array == 0)
            return true;
        static constexpr std::array<const char *, 5> names{"nothing", "figure", "light evened out", "nearest line",
                                                           "all of it"};
        const auto work = [this](int kind) {
            if (kind == 1 || kind == 4)
                draw_figure(figure_target, heavy_array, heavy_count, kWide, kHigh);
            for (int pass = 0; pass < 2 && (kind == 2 || kind == 4); ++pass)
            {
                use(even, place, light);
                glUniform2i(glGetUniformLocation(even, "u_way"), pass == 0, pass == 1);
                whole(targets[static_cast<std::size_t>(pass)], kWide, kHigh);
            }
            for (int pass = 0; pass < 2 && (kind == 3 || kind == 4); ++pass)
            {
                use(near, pass == 0 ? even_b : near_a, light);
                glUniform2i(glGetUniformLocation(near, "u_way"), pass == 0, pass == 1);
                whole(targets[static_cast<std::size_t>(2 + pass)], kWide, kHigh);
            }
        };
        std::array<double, 8> sent{}, done{};
        for (std::size_t i = 0; i < done.size(); ++i)
        {
            glFinish();
            const auto start = std::chrono::steady_clock::now();
            work(heavy_step);
            glFlush();
            sent[i] = ms_since(start);
            glFinish();
            done[i] = ms_since(start);
        }
        std::sort(sent.begin(), sent.end());
        std::sort(done.begin(), done.end());
        const GLenum error = take_errors();
        char text[128];
        std::snprintf(text, sizeof(text), "%.2f ms until the GPU is done (longest %.2f), %.2f ms of it on the CPU, error 0x%x",
                      done[done.size() / 2], done.back(), sent[sent.size() / 2], error);
        line(error == GL_NO_ERROR, (std::string{"time: "} + names[static_cast<std::size_t>(heavy_step)]).c_str(), text);
        return ++heavy_step >= static_cast<int>(names.size());
    }

    void give_back()
    {
        if (fence != nullptr)
            glDeleteSync(fence);
        fence = nullptr;
        const auto count = [](const std::vector<GLuint> &names) { return static_cast<GLsizei>(names.size()); };
        if (!framebuffers.empty())
            glDeleteFramebuffers(count(framebuffers), framebuffers.data());
        if (!renderbuffers.empty())
            glDeleteRenderbuffers(count(renderbuffers), renderbuffers.data());
        if (!textures.empty())
            glDeleteTextures(count(textures), textures.data());
        if (!arrays.empty())
            glDeleteVertexArrays(count(arrays), arrays.data());
        if (!buffers.empty())
            glDeleteBuffers(count(buffers), buffers.data());
        for (const GLuint program : programs)
            glDeleteProgram(program);
        for (auto *names : {&framebuffers, &renderbuffers, &textures, &arrays, &buffers, &programs})
            names->clear();
    }
};

FigureTrial::FigureTrial(std::string note, bool again) : work_(std::make_unique<Work>())
{
    work_->note = std::move(note);
    if (std::FILE *file = std::fopen(work_->note.c_str(), "rb"); file != nullptr)
    {
        char step[64] = {};
        step[std::fread(step, 1, sizeof(step) - 1, file)] = 0;
        std::fclose(file);
        sys::log("EDEN_FIGURE_TRIAL the last trial did not come back from step \"%s\"%s", step,
                 again ? "; trying again" : "; not tried again (EDEN_FIGURE_TRIAL=2 does)");
        if (!again)
        {
            work_->skipped = true;
            work_->over = true;
        }
    }
}

FigureTrial::~FigureTrial() = default; // release() is the owner's: here the context may be gone

int FigureTrial::failed() const
{
    return work_->bad;
}

int FigureTrial::passed() const
{
    return work_->good;
}

bool FigureTrial::step()
{
    Work &w = *work_;
    if (w.over)
        return true;
    struct Step
    {
        const char *name;
        bool (Work::*run)();
    };
    static constexpr std::array<Step, 7> steps{{{"limits", &Work::facts},
                                               {"pictures", &Work::format},
                                               {"shaders", &Work::shaders},
                                               {"drawing", &Work::drawing},
                                               {"fence", &Work::fences},
                                               {"figure size", &Work::heavy_make},
                                               {"times", &Work::heavy_draw}}};
    const Step &now = steps[static_cast<std::size_t>(w.at)];
    // No drawing without what it is drawn with.
    const bool possible = w.at != 3 || w.usable;
    if (!w.write_note(now.name))
    {
        sys::log("EDEN_FIGURE_TRIAL not run: %s cannot be written", w.note.c_str());
        release();
        return true;
    }
    bool done = true;
    if (possible)
    {
        const GlState keep;
        (void)take_errors(); // of others
        done = (w.*now.run)();
    }
    if (done)
    {
        ++w.at;
        w.waited = 0;
    }
    if (w.at < static_cast<int>(steps.size()))
        return false;
    sys::log("EDEN_FIGURE_TRIAL done: %d ok, %d failed", w.good, w.bad);
    release();
    return true;
}

void FigureTrial::release()
{
    Work &w = *work_;
    w.give_back();
    if (!w.skipped)
        (void)std::remove(w.note.c_str());
    w.over = true;
}

} // namespace pe::gfx
