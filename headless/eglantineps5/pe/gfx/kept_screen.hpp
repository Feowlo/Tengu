// EglantinePS5 - The menu's picture as it was drawn last: what is the same is not drawn again.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// compare() says how a draw list differs from the one drawn last: nothing at all (the picture on the screen stands), or
// up to kParts rectangles that hold all that changed. draw() then draws only what lies in them, into a texture that keeps
// the whole picture, and copies that to the window: a figure that breathes costs the figure's place, not the screen.
// The result is the same picture to the bit (PE_SHOTS=parts compares every one).

#pragma once

#include "pe/gfx/draw_list.hpp"
#include "pe/gfx/gl_batch.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace pe::gfx
{

class KeptScreen
{
  public:
    struct Change
    {
        bool any = true;
        int instances = 0;   // shapes that came, went or are different
        float share = 1.0f;  // of the screen, to be drawn again
    };

    KeptScreen() = default;
    KeptScreen(const KeptScreen &) = delete;
    KeptScreen &operator=(const KeptScreen &) = delete;

    // Of `list` to the one drawn last, in a surface of that size. Takes the batch's changed textures (GlBatch::touch).
    const Change &compare(const DrawList &list, GlBatch &batch, const Viewport &viewport, int width, int height);
    // Draws the list compare() was given into the bound framebuffer; `parts` false: whole, straight into it.
    void draw(const DrawList &list, GlBatch &batch, const Viewport &viewport, int width, int height, bool parts);
    // How draw() drew it: true, only the changed parts.
    bool drew_parts() const
    {
        return drew_parts_;
    }
    // Deletes the texture and forgets the picture; the GL context must still be current.
    void release();

  private:
    static constexpr int kParts = 4;
    static constexpr float kMostShare = 0.6f; // more than this: whole, and no copy

    bool make(int width, int height); // false: no such framebuffer here
    void add(const Rect &r);
    void copy(GLuint window, int width, int height);

    Change change_;
    std::array<Rect, kParts> parts_{};
    int part_count_ = 0;
    std::vector<Instance> shown_;
    std::vector<Run> shown_runs_;
    std::vector<std::uint32_t> touched_;
    bool shown_known_ = false; // shown_ is what the window has
    bool kept_ = false;        // and what the texture has
    bool refused_ = false;
    bool drew_parts_ = false;
    int width_ = 0, height_ = 0;
    GLuint texture_ = 0, frame_ = 0, program_ = 0, array_ = 0;
};

} // namespace pe::gfx
