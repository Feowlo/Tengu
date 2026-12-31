// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include "common/common_types.h"
#include "shader_recompiler/environment.h"
#include "video_core/nvn_direct/nvn_direct.h"

namespace Vulkan::NvnDirectTexq {

/// The constant buffer words of a texture's handle, as nvn_direct_shader_source's callbacks take them
inline std::array<u32, 6> HandleWords(const Shader::ConstBufferAddr& cbuf) {
    return {cbuf.index,
            cbuf.offset,
            cbuf.shift_left,
            cbuf.has_secondary ? cbuf.secondary_index : cbuf.index,
            cbuf.has_secondary ? cbuf.secondary_offset : cbuf.offset,
            cbuf.secondary_shift_left};
}

/// Tells the source of a question about the texture of cbuf (target: the NVN target the translation
/// took it as). True: a translation without a draw is to take the texture as one of an integer
/// format (the source's guess, or typed: the shader's own access has an integer format; told to the
/// source as NVN_DIRECT_TEXQ_AS_INTEGER in the target's place)
inline bool Note(const nvn_direct_shader_source& source, const Shader::ConstBufferAddr& cbuf,
                 Shader::TextureQuestion question, u32 target, bool typed) {
    if (!source.note_texture) {
        return false;
    }
    const auto words = HandleWords(cbuf);
    const bool integer = question == Shader::TextureQuestion::IsInteger && source.no_draw != 0 &&
                         ((typed && source.assume_integer_typed != 0) ||
                          (source.assume_integer != nullptr &&
                           source.assume_integer(source.context, words.data()) != 0));
    source.note_texture(source.context, words.data(), static_cast<u32>(question),
                        integer ? static_cast<u32>(NVN_DIRECT_TEXQ_AS_INTEGER) : target);
    return integer;
}

} // namespace Vulkan::NvnDirectTexq
