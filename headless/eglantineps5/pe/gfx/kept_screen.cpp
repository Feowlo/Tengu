// EglantinePS5 - The menu's picture as it was drawn last.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/kept_screen.hpp"

#include "pe/gfx/gl_program.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace pe::gfx
{

namespace
{

constexpr const char *kCopyVertex = R"(
void main()
{
    gl_Position = vec4(vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0), 0.0, 1.0);
}
)";
constexpr const char *kCopyFragment = R"(
layout(location = 0) uniform sampler2D u_picture;
out vec4 frag_color;
void main()
{
    frag_color = texelFetch(u_picture, ivec2(gl_FragCoord.xy), 0);
}
)";

// Reads the instances of a list with the run each belongs to, one after the other.
class Walk
{
  public:
    Walk(std::span<const Instance> instances, std::span<const Run> runs) : instances_(instances), runs_(runs)
    {
    }
    const Run &run(std::size_t i)
    {
        if (i < runs_[at_].first)
            at_ = 0;
        while (i >= runs_[at_].first + runs_[at_].count)
            ++at_;
        return runs_[at_];
    }
    const Instance &operator[](std::size_t i) const
    {
        return instances_[i];
    }
    std::size_t size() const
    {
        return instances_.size();
    }

  private:
    std::span<const Instance> instances_;
    std::span<const Run> runs_;
    std::size_t at_ = 0;
};

bool same_rect(const Rect &a, const Rect &b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

// Whether it reads a texture, whose pixels may have changed.
bool samples(const Instance &i)
{
    switch (static_cast<Shape>(static_cast<int>(i.params[3] + 0.5f)))
    {
    case Shape::glyph:
    case Shape::image:
    case Shape::rounded_image:
    case Shape::stroke:
    case Shape::cut:
    case Shape::splat:
    case Shape::painted_stroke:
    case Shape::painted_cut:
        return true;
    default:
        return false;
    }
}

float area(const Rect &r)
{
    return r.w * r.h;
}

Rect both(const Rect &a, const Rect &b)
{
    const float x = std::min(a.x, b.x), y = std::min(a.y, b.y);
    return {x, y, std::max(a.x + a.w, b.x + b.w) - x, std::max(a.y + a.h, b.y + b.h) - y};
}

} // namespace

void KeptScreen::add(const Rect &r)
{
    if (r.w <= 0.0f || r.h <= 0.0f)
        return;
    // Into the part it makes grow least, unless one of its own is smaller.
    int best = -1;
    float least = 0.0f;
    for (int i = 0; i < part_count_; ++i)
    {
        const Rect &part = parts_[static_cast<std::size_t>(i)];
        const float more = area(both(part, r)) - area(part);
        if (best < 0 || more < least)
            best = i, least = more;
    }
    if (best < 0 || (least > area(r) && part_count_ < kParts))
        parts_[static_cast<std::size_t>(part_count_++)] = r;
    else
        parts_[static_cast<std::size_t>(best)] = both(parts_[static_cast<std::size_t>(best)], r);
}

const KeptScreen::Change &KeptScreen::compare(const DrawList &list, GlBatch &batch, const Viewport &viewport, int width, int height)
{
    batch.take_touched(&touched_);
    part_count_ = 0;
    change_ = {};
    if (!shown_known_ || width != width_ || height != height_ || shown_.empty() || list.instances().empty())
        return change_;

    Walk was(shown_, shown_runs_), is(list.instances(), list.runs());
    const auto touched = [this](std::uint32_t texture) { return texture != 0 && std::find(touched_.begin(), touched_.end(), texture) != touched_.end(); };
    const auto alike = [&](std::size_t a, std::size_t b)
    {
        if (std::memcmp(&was[a], &is[b], sizeof(Instance)) != 0)
            return false;
        const Run &x = was.run(a), &y = is.run(b);
        if (x.clipped != y.clipped || (x.clipped && !same_rect(x.clip, y.clip)))
            return false;
        return !samples(is[b]) || (x.texture == y.texture && x.second == y.second && !touched(y.texture) && !touched(y.second));
    };
    const Rect screen{-viewport.offset_x / viewport.scale, -viewport.offset_y / viewport.scale, static_cast<float>(width) / viewport.scale,
                      static_cast<float>(height) / viewport.scale};
    const auto changed = [&](Walk &walk, std::size_t i)
    {
        ++change_.instances;
        add(common_part(instance_reach(walk[i], walk.run(i), viewport.scale), screen));
    };

    // What is alike from the front and from the back; between them shape by shape, or all of it when their number differs.
    std::size_t front = 0, back = 0;
    const std::size_t most = std::min(was.size(), is.size());
    if (was.size() == is.size())
    {
        for (; front < most; ++front)
            if (!alike(front, front))
                changed(was, front), changed(is, front);
        change_.instances /= 2;
    }
    else
    {
        while (front < most && alike(front, front))
            ++front;
        while (back < most - front && alike(was.size() - 1 - back, is.size() - 1 - back))
            ++back;
        for (std::size_t i = front; i < was.size() - back; ++i)
            changed(was, i);
        for (std::size_t i = front; i < is.size() - back; ++i)
            changed(is, i);
    }
    change_.any = change_.instances > 0;
    float share = 0.0f;
    for (int i = 0; i < part_count_; ++i)
        share += area(parts_[static_cast<std::size_t>(i)]);
    change_.share = std::min(1.0f, share / area(screen));
    return change_;
}

bool KeptScreen::make(int width, int height)
{
    if (refused_)
        return false;
    if (texture_ != 0 && width == width_ && height == height_)
        return true;
    release();
    width_ = width, height_ = height;
    GLint window = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &window);
    glGenTextures(1, &texture_);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &frame_);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, frame_);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture_, 0);
    const bool whole = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(window));
    program_ = build_program("kept screen", kCopyVertex, kCopyFragment);
    glGenVertexArrays(1, &array_);
    if (!whole || program_ == 0)
    {
        release();
        refused_ = true;
    }
    return !refused_;
}

void KeptScreen::copy(GLuint window, int width, int height)
{
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, window);
    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    glUseProgram(program_);
    glUniform1i(0, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glBindVertexArray(array_);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glEnable(GL_BLEND);
}

void KeptScreen::draw(const DrawList &list, GlBatch &batch, const Viewport &viewport, int width, int height, bool parts)
{
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    // (Straight into the window while much of it moves: the copy and the texture are for the quiet pictures.)
    const bool keep = parts && shown_known_ && change_.share <= kMostShare && make(width, height);
    drew_parts_ = keep && kept_;
    if (keep)
    {
        GLint window = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &window);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, frame_);
        if (!kept_)
            glClear(GL_COLOR_BUFFER_BIT);
        batch.draw(list, viewport, width, height, kept_ ? std::span<const Rect>(parts_.data(), static_cast<std::size_t>(part_count_)) : std::span<const Rect>{});
        copy(static_cast<GLuint>(window), width, height);
    }
    else
    {
        glClear(GL_COLOR_BUFFER_BIT);
        batch.draw(list, viewport, width, height);
    }
    kept_ = keep;
    width_ = width, height_ = height;
    shown_.assign(list.instances().begin(), list.instances().end());
    shown_runs_.assign(list.runs().begin(), list.runs().end());
    shown_known_ = true;
    touched_.clear();
}

void KeptScreen::release()
{
    if (frame_ != 0)
        glDeleteFramebuffers(1, &frame_);
    if (texture_ != 0)
        glDeleteTextures(1, &texture_);
    if (program_ != 0)
        glDeleteProgram(program_);
    if (array_ != 0)
        glDeleteVertexArrays(1, &array_);
    frame_ = texture_ = program_ = array_ = 0;
    kept_ = shown_known_ = false;
}

} // namespace pe::gfx
