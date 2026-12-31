// EglantinePS5 - Puts the OpenGL state back after drawing that is not the launcher's 2D batch.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <GL/glcorearb.h>

#include <array>

namespace pe::gfx
{

// Everything a figure (or its trial) changes and the 2D batch does not set again for itself.
class GlState
{
  public:
    static constexpr GLuint kUnits = 4;

    GlState()
    {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program_);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &array_);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer_);
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer_);
        glGetIntegerv(GL_VIEWPORT, viewport_.data());
        glGetIntegerv(GL_ACTIVE_TEXTURE, &unit_);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack_);
        glGetIntegerv(GL_PACK_ALIGNMENT, &pack_);
        glGetIntegerv(GL_DEPTH_FUNC, &depth_func_);
        glGetIntegerv(GL_BLEND_SRC_RGB, &blend_[0]);
        glGetIntegerv(GL_BLEND_DST_RGB, &blend_[1]);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &blend_[2]);
        glGetIntegerv(GL_BLEND_DST_ALPHA, &blend_[3]);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask_);
        glGetBooleanv(GL_COLOR_WRITEMASK, color_mask_.data());
        for (std::size_t i = 0; i < kSwitches.size(); ++i)
            on_[i] = glIsEnabled(kSwitches[i]);
        for (GLuint i = 0; i < kUnits; ++i)
        {
            glActiveTexture(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures_[i]);
        }
        // A known start for the drawing that follows.
        for (const GLenum name : kSwitches)
            glDisable(name);
        glDepthMask(GL_TRUE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glActiveTexture(GL_TEXTURE0);
    }

    ~GlState()
    {
        for (GLuint i = 0; i < kUnits; ++i)
        {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(textures_[i]));
        }
        glActiveTexture(static_cast<GLenum>(unit_));
        for (std::size_t i = 0; i < kSwitches.size(); ++i)
            on_[i] ? glEnable(kSwitches[i]) : glDisable(kSwitches[i]);
        glColorMask(color_mask_[0], color_mask_[1], color_mask_[2], color_mask_[3]);
        glDepthMask(depth_mask_);
        glDepthFunc(static_cast<GLenum>(depth_func_));
        glBlendFuncSeparate(static_cast<GLenum>(blend_[0]), static_cast<GLenum>(blend_[1]),
                            static_cast<GLenum>(blend_[2]), static_cast<GLenum>(blend_[3]));
        glPixelStorei(GL_UNPACK_ALIGNMENT, unpack_);
        glPixelStorei(GL_PACK_ALIGNMENT, pack_);
        glUseProgram(static_cast<GLuint>(program_));
        glBindVertexArray(static_cast<GLuint>(array_));
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(buffer_));
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(renderbuffer_));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_));
        glViewport(viewport_[0], viewport_[1], viewport_[2], viewport_[3]);
    }

    GlState(const GlState &) = delete;
    GlState &operator=(const GlState &) = delete;

  private:
    static constexpr std::array<GLenum, 4> kSwitches{GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE,
                                                     GL_SCISSOR_TEST};
    GLint draw_ = 0, read_ = 0, program_ = 0, array_ = 0, buffer_ = 0, renderbuffer_ = 0;
    GLint unit_ = GL_TEXTURE0, unpack_ = 4, pack_ = 4, depth_func_ = GL_LESS;
    std::array<GLint, 4> viewport_{}, blend_{GL_ONE, GL_ZERO, GL_ONE, GL_ZERO};
    std::array<GLint, kUnits> textures_{};
    std::array<GLboolean, 4> color_mask_{GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    std::array<GLboolean, 4> on_{};
    GLboolean depth_mask_ = GL_TRUE;
};

} // namespace pe::gfx
