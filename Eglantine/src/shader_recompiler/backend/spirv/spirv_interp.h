// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace Shader::Backend::SPIRV {

/// EglantinePS5: a compute program as the list of operations vulkan_nvn_direct_interp.comp runs
struct InterpProgram {
    std::vector<uint32_t> words;     ///< what the GPU reads: 4 words, the operations (4 words each), the constants
    std::vector<uint32_t> uniforms;  ///< the bindings (set 0) of its uniform buffers: number k is ubo[k]
    std::vector<uint32_t> storages;  ///< and of its storage buffers: ssbo[k]
    uint32_t registers{};            ///< it needs
    uint32_t shared_words{};
    uint32_t local_words{};          ///< of an array each lane has for itself (0: none)
    const char* why{};               ///< why there is none (words empty)
    uint32_t why_detail{};
};

/// The bounds of the pipelines made for it (a program past one has none: it is compiled as before)
inline constexpr uint32_t InterpMaxUniforms = 8;
inline constexpr uint32_t InterpMaxStorages = 20;
inline constexpr uint32_t InterpMaxRegisters = 1024;
inline constexpr uint32_t InterpLanes = 64;

/// Turns the finished SPIR-V of a compute program into such a list, in about the time of one walk over
/// it: no program is changed or left out, one with anything this does not know is refused (why).
///
/// What it takes: one function; 32-bit integers, floats and booleans, and vectors of them; uniform and
/// storage buffers of set 0, shared memory, private variables; workgroups of 64 lanes. Not: images,
/// 16- and 64-bit values.
InterpProgram BuildInterp(std::span<const uint32_t> code);

} // namespace Shader::Backend::SPIRV
