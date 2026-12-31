// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef LICHII_NVN_DIRECT

#include <unordered_map>

#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/nvn_direct/nvn_direct.h"
#include "video_core/rasterizer_interface.h"

namespace Vulkan {

class Device;

/// NVN2 direct mode: the replay's shaders through Lichii's recompiler instead of
/// the offline library. A program stage's Ampere code is lowered to Maxwell code and translated as
/// the Maxwell path does it (GenericEnvironment::LowerNativeCode, PipelineCache), one stage at a
/// time: its SPIR-V numbers its descriptors from the replay's first binding of the stage, and its
/// descriptors are reported for the replay to bind (vka_recompile.c).
class NvnDirectShaders {
public:
    explicit NvnDirectShaders(const Device& device, const Shader::Profile& profile,
                              const Shader::HostTranslateInfo& host_info);

    static void InvalidatePrecacheIfCacheLost(u64 title_id);
    static void LoadDiskResources(const Device& device, u64 title_id, std::stop_token stop,
                                  const VideoCore::DiskResourceLoadCallback& callback);

    /// nvn_direct_device::shader_translate and shader_free.
    static int Translate(void* context, const nvn_direct_shader_source* source,
                         nvn_direct_shader* shader);
    static void Free(void* context, nvn_direct_shader* shader);
    /// nvn_direct_device::shader_mesh_helper: the mesh emulation's helper compute shaders.
    static int MeshHelper(void* context, uint32_t which, uint32_t** words, size_t* count);

    /// The pixel format of a VkFormat the replay gives a texture (the first Lichii format with it).
    [[nodiscard]] Shader::TexturePixelFormat PixelFormat(VkFormat format) const;

private:
    void TranslateStage(const nvn_direct_shader_source& source, nvn_direct_shader& shader) const;

    Shader::Profile profile;
    /// Compute: as profile, but warp ops written for 32 lanes when the replay can pin a compute
    /// pipeline to 32-lane subgroups (vka_pso.c cs_create)
    Shader::Profile compute_profile;
    Shader::HostTranslateInfo host_info;
    /// EglantinePS5: stores to addresses a program computes go through guest memory's table of device addresses
    bool raw_global_memory;
    /// As raw_global_memory, for a native (NVN2) program's stores to buffers the translation binds not
    bool raw_global_native;
    std::unordered_map<VkFormat, Shader::TexturePixelFormat> pixel_formats;
};

} // namespace Vulkan

#endif
