// EglantinePS5 - OpenGL backend for the 2D draw list.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/draw_list.hpp"
#include "pe/gfx/font.hpp"

#include <GL/glcorearb.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pe::gfx
{

// Draws a DrawList with one instanced program: all instances are uploaded
// once per frame into an orphaned stream buffer, then each run is one
// glDrawArraysInstancedBaseInstance call (triangle lists only).
class GlBatch
{
  public:
    GlBatch() = default;
    GlBatch(const GlBatch &) = delete;
    GlBatch &operator=(const GlBatch &) = delete;
    ~GlBatch();

    bool init();
    // Deletes the program, vertex array and buffer; init() recreates them.
    void release();
    // Uploads a font atlas as a single-level R8 texture; returns its name.
    std::uint32_t create_font_texture(const Font &font);
    // Uploads the atlas rows that changed since the last call (glyphs of other scripts are drawn
    // into the atlas as text needs them). Call it after a frame's text is laid out, before draw().
    void sync_font_texture(std::uint32_t texture, const Font &font);
    // Uploads RGBA8 pixels as a single-level texture; returns its name.
    std::uint32_t create_texture(int width, int height, const std::uint8_t *rgba);
    void delete_texture(std::uint32_t texture);

    // Draws into the currently bound framebuffer of the given size. `parts` (virtual pixels): only what lies in them, each
    // black first, as after a clear; none: all of it, over what is there.
    void draw(const DrawList &list, const Viewport &viewport, int surface_width,
              int surface_height, std::span<const Rect> parts = {});

    // The pixels of a texture are others than before, under the same name: what shows it is drawn again (KeptScreen). The
    // batch says so itself for the textures it makes and fills.
    void touch(std::uint32_t texture);
    // Adds the textures touched since the last call to `out`, each once.
    void take_touched(std::vector<std::uint32_t> *out);

    std::size_t last_draw_calls() const
    {
        return draw_calls_;
    }

  private:
    void draw_runs(const DrawList &list, const Viewport &viewport, int surface_height, const Rect *part);

    std::vector<std::uint32_t> touched_;
    std::vector<Rect> reach_; // of each instance, while parts are drawn
    GLuint program_ = 0;
    GLuint vao_ = 0;
    GLuint buffer_ = 0;
    // What everything painted or cut reads (paint.hpp sheet, splats), made the first time.
    std::uint32_t sheet_ = 0;
    std::uint32_t splats_ = 0;
    std::size_t capacity_ = 0; // instances
    std::size_t draw_calls_ = 0;
};

} // namespace pe::gfx
