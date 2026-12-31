// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef LICHII_NVN_DIRECT

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/spirv_interp.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/program_address_map.h"
#include "shader_recompiler/frontend/ampere/program_capture.h"
#include "shader_recompiler/frontend/ampere/program_override.h"
#include "shader_recompiler/frontend/ampere/trap_guards.h"
#include "shader_recompiler/frontend/ir/attribute.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/scratch_arena.h"
#include "video_core/native_lowering.h"
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_nvn_direct_shaders.h"
#include "video_core/renderer_vulkan/vk_nvn_direct_texq.h"
#include "video_core/shader_stage_translation.h"
#include "video_core/surface.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

namespace {

using Shader::Ampere::Instruction;

using Shader::Backend::SPIRV::RenderAreaLayout;
using Shader::Backend::SPIRV::RescalingLayout;
static_assert(sizeof(RenderAreaLayout) == NVN_DIRECT_RENDER_AREA_SIZE);
static_assert(sizeof(RescalingLayout) <= NVN_DIRECT_SCALE_PUSH_SIZE &&
              offsetof(RescalingLayout, rescaling_images) == NVN_DIRECT_SCALE_IMAGES_OFFSET &&
              offsetof(RescalingLayout, down_factor) == NVN_DIRECT_SCALE_DOWN_FACTOR_OFFSET);

u32 Read32(const u8* bytes, size_t offset) {
    u32 value;
    std::memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

u16 Read16(const u8* bytes, size_t offset) {
    u16 value;
    std::memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

Shader::Stage StageOf(u32 nvn_stage) {
    switch (nvn_stage) {
    case 0:
        return Shader::Stage::VertexB;
    case 1:
        return Shader::Stage::Fragment;
    case 2:
        return Shader::Stage::Geometry;
    case 3:
        return Shader::Stage::TessellationControl;
    case 4:
        return Shader::Stage::TessellationEval;
    case 5:
        return Shader::Stage::Compute;
    case 6:
        return Shader::Stage::Task;
    case 7:
        return Shader::Stage::Mesh;
    }
    throw Shader::RuntimeError("NVN stage {}", nvn_stage);
}

Shader::TextureType TextureTypeOf(u32 nvn_target) {
    switch (nvn_target) {
    case 0: // 1D
        return Shader::TextureType::Color1D;
    case 2: // 3D
        return Shader::TextureType::Color3D;
    case 3: // 1D array
        return Shader::TextureType::ColorArray1D;
    case 4: // 2D array
    case 6: // 2D multisample array
        return Shader::TextureType::ColorArray2D;
    case 7: // rectangle
        return Shader::TextureType::Color2DRect;
    case 8: // cube map
        return Shader::TextureType::ColorCube;
    case 9: // cube map array
        return Shader::TextureType::ColorArrayCube;
    case 10: // buffer
        return Shader::TextureType::Buffer;
    default: // 2D, 2D multisample
        return Shader::TextureType::Color2D;
    }
}

// EglantinePS5: the NVN target of a type (TextureTypeOf's inverse, for NoteTextureQuestion)
u32 NvnTargetOf(Shader::TextureType type) {
    switch (type) {
    case Shader::TextureType::Color1D:
        return 0;
    case Shader::TextureType::Color3D:
        return 2;
    case Shader::TextureType::ColorArray1D:
        return 3;
    case Shader::TextureType::ColorArray2D:
        return 4;
    case Shader::TextureType::Color2DRect:
        return 7;
    case Shader::TextureType::ColorCube:
        return 8;
    case Shader::TextureType::ColorArrayCube:
        return 9;
    case Shader::TextureType::Buffer:
        return 10;
    default:
        return 1;
    }
}

bool IsNvn2Control(const u8* control) {
    return Read32(control, 0) == 0x98761234U && Read32(control, 4) == 0xc9;
}

/// A program stage as the recompiler reads it: an NVN2 stage's Ampere code captured and lowered
/// from the code area as GenericEnvironment::LowerNativeCode does from GPU memory, or an NVN1
/// stage's Maxwell code as it is; the control section in place of the engine registers the
/// guest's driver would set from it, and the draw's state through the replay's callbacks.
class NvnDirectEnvironment final : public Shader::Environment {
public:
    explicit NvnDirectEnvironment(const nvn_direct_shader_source& source_,
                                  const NvnDirectShaders& shaders_)
        : source{source_}, shaders{shaders_}, nvn2{IsNvn2Control(source_.control)} {
        stage = StageOf(source.nvn_stage);
        is_proprietary_driver = true;
        if (nvn2) {
            LoadAmpere();
        } else {
            LoadMaxwell();
        }
    }

    u64 ReadInstruction(u32 address) override {
        if (address / sizeof(u64) >= code.size()) {
            throw Shader::RuntimeError("Instruction address out of range: {:#x}", address);
        }
        return code[address / sizeof(u64)];
    }

    u32 TranslateProgramAddress(u32 address) const override {
        if (!nvn2) {
            return address;
        }
        if (const auto translated = Shader::Ampere::NativeProgramAddress(code, address)) {
            return *translated;
        }
        throw Shader::RuntimeError("Invalid native indirect branch address {:#x}", address);
    }

    bool IsNativeProgram() const override {
        return nvn2;
    }

    bool HasNativeInstructions() const override {
        return nvn2;
    }

private:
    /// An NVN1 stage (Switch 1): Maxwell code after the code area's 0x30-byte header, a graphics
    /// stage's 0x50-byte SPH first, its instructions at +0x80; compute's at +0x100 after a header of
    /// its own (magic 0x12345679), at +0 without one. Addresses are the code area's, which puts the
    /// scheduling words where the frontend expects them (every 32 bytes). Control +0x748 is
    /// compute's workgroup, +0x754 its shared memory.
    void LoadMaxwell() {
        const bool compute = stage == Shader::Stage::Compute;
        const bool compute_header = source.code_size >= 4 && Read32(source.code, 0) == 0x12345679U;
        start_address = !compute ? 0x30 : compute_header ? 0x100 : 0;
        if (source.code_size < start_address + (compute ? 0 : sizeof(sph))) {
            throw Shader::RuntimeError("Code area of {:#x} bytes", source.code_size);
        }
        code.resize(source.code_size / sizeof(u64));
        std::memcpy(code.data(), source.code, code.size() * sizeof(u64));
        if (compute) {
            workgroup_size = {Read32(source.control, 0x748), Read32(source.control, 0x74c),
                              Read32(source.control, 0x750)};
            shared_memory_size = Read32(source.control, 0x754);
        } else {
            std::memcpy(&sph, source.code + start_address, sizeof(sph));
            local_memory_size = static_cast<u32>(sph.LocalMemorySize()) +
                                sph.common3.shader_local_memory_crs_size;
        }
    }

    void LoadAmpere() {
        const u8* const control = source.control;
        const bool compute = stage == Shader::Stage::Compute;
        // Graphics code areas start with a 0x80-byte header (SPH version 4, whose first 0x50
        // bytes are version 3's), compute code with its instructions; control +0x38 is the
        // length of both together.
        const u32 header_size = compute ? 0 : 0x80;
        if (!compute) {
            if (source.code_size < header_size) {
                throw Shader::RuntimeError("Code area of {:#x} bytes", source.code_size);
            }
            std::memcpy(&sph, source.code, sizeof(sph));
        }
        const u32 end = (std::min)(Read32(control, 0x38), source.code_size);
        std::vector<Instruction> native;
        Shader::Ampere::ProgramCaptureState capture;
        for (u32 index = 0;; ++index) {
            const u32 offset = header_size + index * u32{sizeof(Instruction)};
            if (offset + sizeof(Instruction) > end ||
                index >= Shader::Ampere::ProgramCaptureState::MaximumInstructions) {
                break;
            }
            Instruction instruction;
            std::memcpy(&instruction, source.code + offset, sizeof(instruction));
            native.push_back(instruction);
            const auto status = capture.Observe(instruction, index);
            if (status == Shader::Ampere::ProgramCaptureState::Result::InvalidTarget) {
                throw Shader::RuntimeError("Branch outside the program at {:#x}", offset);
            }
            if (status == Shader::Ampere::ProgramCaptureState::Result::Complete) {
                break;
            }
        }
        if (native.empty()) {
            throw Shader::RuntimeError("No instructions");
        }
        // EDEN_NX2_SHADER_DUMP=<dir>: the program as GPU emulation keeps it (shader_environment.cpp),
        // so tools/nx2/shader_sweep.py tests the lowering offline on what direct mode translates too
        // (EglantinePS5, EDEN_NX2_HMMA_SPLIT_PROGRAMS: the key the pass split is limited by; computed only when that list is set)
        if (compute) {   // (cheap: a hash of the program's code, compute programs only)
            program_key = Shader::Ampere::NativeProgramKey(native);
        }
        if (static const char* const dump_directory = std::getenv("EDEN_NX2_SHADER_DUMP");
            dump_directory != nullptr) {
            dump_key = Shader::Ampere::NativeProgramKey(native);
            const auto path = std::filesystem::path{dump_directory} /
                              fmt::format("{:016x}-{}-{:x}.bin", dump_key, compute ? "cs" : "gfx",
                                          source.code_address);
            if (!std::filesystem::exists(path)) {
                std::filesystem::create_directories(path.parent_path());
                std::ofstream{path, std::ios::binary}.write(
                    reinterpret_cast<const char*>(native.data()), native.size() * sizeof(Instruction));
                if (header_size != 0) {
                    auto header_path = path;
                    header_path.replace_extension(".header.bin");
                    std::ofstream{header_path, std::ios::binary}.write(
                        reinterpret_cast<const char*>(source.code), header_size);
                }
            }
        }
        const std::vector<u32> traps = VideoCommon::NativeTrapOffsets(native);
        const size_t trap_count = traps.empty() ? 0 : traps.back() / sizeof(Instruction) + 1;
        if (trap_count &&
            (!compute || !Shader::Ampere::VerifyTrapGuards(
                             std::span{native}.first(trap_count),
                             [this](u32 bank, u32 offset) -> std::optional<u32> {
                                 return ReadCbufValue(bank, offset);
                             }))) {
            throw Shader::Ampere::TrapGuardError{};
        }
        const VideoCommon::NativeLoweringInputs inputs{
            .geometry = stage == Shader::Stage::Geometry,
            .tessellation_stage = stage == Shader::Stage::TessellationControl
                                      ? Shader::Ampere::TessellationStage::Control
                                  : stage == Shader::Stage::TessellationEval
                                      ? Shader::Ampere::TessellationStage::Evaluation
                                      : Shader::Ampere::TessellationStage::None,
            .native_code_address = source.code_address + header_size,
        };
        Shader::Ampere::LoweredProgram lowered = VideoCommon::LowerNativeProgram(native, inputs);
        if (!lowered) {
            const size_t failed = lowered.error_offset / sizeof(Instruction);
            const auto words = failed < native.size() ? native[failed].words : std::array<u32, 4>{};
            throw Shader::RuntimeError("Instruction {:#x}: {} [{:08x} {:08x} {:08x} {:08x}]",
                                       lowered.error_offset, lowered.error, words[0], words[1],
                                       words[2], words[3]);
        }
        const auto lowered_code =
            VideoCommon::MakeLoweredNativeCode(native, sph, header_size, traps, lowered);
        code = lowered_code->code;
        texture_bound = lowered_code->texture_bound != ~0U ? lowered_code->texture_bound : 2;
        if (compute) {
            start_address = sizeof(sph);
            workgroup_size = {Read32(control, 0x58), Read32(control, 0x5c), Read32(control, 0x60)};
            shared_memory_size = Read32(control, 0x64);
        } else {
            local_memory_size = static_cast<u32>(sph.LocalMemorySize()) +
                                sph.common3.shader_local_memory_crs_size;
        }
        if (stage == Shader::Stage::Task || stage == Shader::Stage::Mesh) {
            // The mesh registers the driver sets from the control section (translate_program.cpp
            // reads them): +0x58 the workgroup's threads, +0x5a the task memory's bytes, +0x60 /
            // +0x62 the most vertices / primitives; triangles. +0x64: the header of the
            // per-primitive outputs in the code area (0 none).
            const u32 threads = Read16(control, 0x58) & 0x3f;
            const u32 lines = ((Read16(control, 0x5a) + 127U) / 128U) & 0x1ff;
            mesh_registers = {4U | (Read16(control, 0x60) & 0x1ffU) << 4 |
                                  (Read16(control, 0x62) & 0x3ffU) << 13,
                              threads << 20, threads | lines << 12 | lines << 22};
            const u32 primitive_header = Read32(control, 0x64);
            if (primitive_header != 0 &&
                primitive_header + sizeof(mesh_primitive_header) <= source.code_size) {
                std::memcpy(&mesh_primitive_header, source.code + primitive_header,
                            sizeof(mesh_primitive_header));
            }
        }
    }

public:
    bool KnowsTextureTypes() const override {
        return source.no_draw == 0;
    }

    void NoteTextureQuestion(const Shader::ConstBufferAddr& cbuf, Shader::TextureQuestion question,
                             Shader::TextureType type) override {
        assumed_integer = NvnDirectTexq::Note(source, cbuf, question, NvnTargetOf(type),
                                              std::exchange(typed_integer, false));
    }

    void AssumeIntegerFormat() override {
        typed_integer = true;
    }

    Shader::TextureType AssumedTextureType(const Shader::ConstBufferAddr& cbuf,
                                           Shader::TextureType sampled) override {
        if (!source.assume_texture) {
            return sampled;
        }
        const u32 words[6] = {cbuf.index,
                              cbuf.offset,
                              cbuf.shift_left,
                              cbuf.has_secondary ? cbuf.secondary_index : cbuf.index,
                              cbuf.has_secondary ? cbuf.secondary_offset : cbuf.offset,
                              cbuf.secondary_shift_left};
        const u32 target = NvnTargetOf(sampled);
        const u32 taken = source.assume_texture(source.context, words, target);
        return taken == target ? sampled : TextureTypeOf(taken);
    }

    bool AssumesFetchBuffers() const override {
        return source.assume_fetch_buffer != 0 && source.note_texture != nullptr;
    }

    bool WantsPointerPairs() const override {
        return source.note_pointer != nullptr;
    }

    void NotePointerPair(u32 index, u32 offset, u32 stride, bool weak) override {
        source.note_pointer(source.context, index, offset, stride, weak ? 1 : 0);
    }

    bool IsCbufStorageBufferPointer(u32 index, u32 offset) override {
        if (source.assume_pointer && source.assume_pointer(source.context, index, offset, ~0U)) {
            return true;
        }
        const u64 address = ReadPointer(index, offset);
        u8 byte;
        return address != 0 && source.read_memory(source.context, address, &byte, 1) != 0;
    }

    bool IsCbufIndirectStorageBufferPointer(u32 index, u32 offset, u32 indirect) override {
        if (!IsCbufStorageBufferPointer(index, offset)) {
            return false;
        }
        if (source.assume_pointer && source.assume_pointer(source.context, index, offset, indirect)) {
            return true;
        }
        u64 address = 0;
        u8 byte;
        return source.read_memory(source.context, ReadPointer(index, offset) + indirect,
                                  &address, sizeof(address)) != 0 &&
               address != 0 && source.read_memory(source.context, address, &byte, 1) != 0;
    }

    u32 ReadCbufValue(u32 cbuf_index, u32 cbuf_offset) override {
        return source.read_cbuf(source.context, cbuf_index, cbuf_offset);
    }

    // EglantinePS5: each question names what it asks in *nvn_target (NVN_DIRECT_TEXTURE_ASKS_*,
    // nvn_direct.h), so a translation made without a draw knows which answers it depends on; the
    // answers themselves are unchanged.
    Shader::TextureType ReadTextureType(u32 handle) override {
        u32 target = NVN_DIRECT_TEXTURE_ASKS_TYPE;
        s32 format = 0;
        if (!source.texture_info(source.context, handle, &target, &format)) {
            return Shader::TextureType::Color2D;
        }
        return TextureTypeOf(target);
    }

    Shader::TexturePixelFormat ReadTexturePixelFormat(u32 handle) override {
        return PixelFormatOf(handle, NVN_DIRECT_TEXTURE_ASKS_FORMAT);
    }

    bool IsTexturePixelFormatInteger(u32 handle) override {
        if (std::exchange(assumed_integer, false)) {
            return true;
        }
        return VideoCore::Surface::IsPixelFormatInteger(
            static_cast<VideoCore::Surface::PixelFormat>(
                PixelFormatOf(handle, NVN_DIRECT_TEXTURE_ASKS_INTEGER)));
    }

    u32 ReadViewportTransformState() override {
        return 1;
    }

    u32 TextureBoundBuffer() const override {
        return texture_bound;
    }

    u32 LocalMemorySize() const override {
        return local_memory_size;
    }

    u32 SharedMemorySize() const override {
        return shared_memory_size;
    }

    std::array<u32, 3> WorkgroupSize() const override {
        return workgroup_size;
    }

    /// The dumped program's key (EDEN_NX2_SHADER_DUMP), 0 when not dumped
    u64 DumpKey() const {
        return dump_key;
    }

    /// The compute program's key (NativeProgramKey, as EDEN_NX2_SHADER_DUMP names it), 0 unless
    /// EDEN_NX2_HMMA_SPLIT_PROGRAMS is set
    u64 ProgramKey() const {
        return program_key;
    }

    bool HasHLEMacroState() const override {
        return true;
    }

    // The draw's base instance, which GLSLC adds to Maxwell's instance ID from the driver's c[0]
    // (dmsh_abi.h DMSH_C0_BASE_INSTANCE), read as the BaseInstance the Vulkan draw passes. The
    // replay fills c[0] when it records a draw, so an indirect draw's c[0] held the record's 0
    // instead of the first instance the GPU wrote into its arguments: a racing game's culled
    // instanced draws (trees, bushes) took other instances' data and came and went from frame to
    // frame. A direct draw passes the same value as its first instance.
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32 bank, u32 offset) override {
        constexpr u32 base_instance_offset = 0x644;
        if (bank == 0 && offset == base_instance_offset &&
            (stage == Shader::Stage::VertexA || stage == Shader::Stage::VertexB)) {
            return Shader::ReplaceConstant::BaseInstance;
        }
        return std::nullopt;
    }

    void Dump(u64, u64) override {}

private:
    u64 ReadPointer(u32 index, u32 offset) {
        return u64{ReadCbufValue(index, offset)} | u64{ReadCbufValue(index, offset + 4)} << 32;
    }

    Shader::TexturePixelFormat PixelFormatOf(u32 handle, u32 asks) {
        u32 target = asks;
        s32 format = 0;
        if (!source.texture_info(source.context, handle, &target, &format)) {
            return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
        }
        return shaders.PixelFormat(static_cast<VkFormat>(format));
    }

    const nvn_direct_shader_source& source;
    const NvnDirectShaders& shaders;
    const bool nvn2;
    std::vector<u64> code;
    u32 texture_bound{2};
    bool typed_integer{};   ///< AssumeIntegerFormat: the next IsInteger question is a typed access's
    bool assumed_integer{}; ///< NoteTextureQuestion: the IsInteger question asked next is a guess
    u32 local_memory_size{};
    u64 dump_key{};
    u64 program_key{};
    u32 shared_memory_size{};
    std::array<u32, 3> workgroup_size{};
};

/// The binding after the last one a SPIR-V module decorates in set 0 (0 = none); the pools' set
/// (NVN_DIRECT_POOL_SET) is left out
u32 BindingEnd(std::span<const u32> spirv) {
    const auto decorations = [&](auto&& visit) {
        for (size_t at = 5; at < spirv.size();) {
            const u32 count = spirv[at] >> 16, opcode = spirv[at] & 0xffff;
            if (count == 0) {
                break;
            }
            if (opcode == 71 /* OpDecorate */ && count >= 4 && at + 3 < spirv.size()) {
                visit(spirv[at + 1], spirv[at + 2], spirv[at + 3]);
            }
            at += count;
        }
    };
    std::vector<u32> other_set;
    decorations([&](u32 target, u32 decoration, u32 value) {
        if (decoration == 34 /* DescriptorSet */ && value != 0) {
            other_set.push_back(target);
        }
    });
    u32 end = 0;
    decorations([&](u32 target, u32 decoration, u32 value) {
        if (decoration == 33 /* Binding */ && std::ranges::find(other_set, target) == other_set.end()) {
            end = (std::max)(end, value + 1);
        }
    });
    return end;
}

} // Anonymous namespace

NvnDirectShaders::NvnDirectShaders(const Device& device, const Shader::Profile& profile_,
                                   const Shader::HostTranslateInfo& host_info_)
    : profile{profile_}, host_info{host_info_},
      raw_global_memory{device.IsNvnDirectBufferDeviceAddressEnabled()} {
    // (EDEN_NVN_RAW_GLOBAL=0: such stores routed among the bound buffers as before, for a comparison. The
    // setting is part of the kept translations' stamp, nvn_recompile_disk.inc disk_open)
    if (const char* const setting = std::getenv("EDEN_NVN_RAW_GLOBAL"); setting && *setting == '0') {
        raw_global_memory = false;
    }
    // (EDEN_NVN_RAW_GLOBAL_NATIVE=0: a native program's stores routed as before; in the same stamp)
    const char* const native_setting = std::getenv("EDEN_NVN_RAW_GLOBAL_NATIVE");
    raw_global_native = raw_global_memory && !(native_setting && *native_setting == '0');
    LOG_INFO(Render_Vulkan, "NVN direct: stores to addresses an NVN1 program computes: {}; an NVN2 program's to buffers not "
                            "bound: {} (buffer device addresses {}; EDEN_NVN_RAW_GLOBAL=0 both off, "
                            "EDEN_NVN_RAW_GLOBAL_NATIVE=0 the second)",
             raw_global_memory ? "through guest memory's table" : "routed among the bound buffers",
             raw_global_native ? "too" : "dropped",
             device.IsNvnDirectBufferDeviceAddressEnabled() ? "enabled" : "not enabled");
    // The replay sets no VK_EXT_depth_clip_control: the GL depth mode is converted in the shader.
    profile.support_native_ndc = false;
    profile.support_float32_atomic_add = device.IsNvnDirectFloat32AtomicAddEnabled();
    // A texture or image handle no constant buffer word gives is read from the replay's pool tables
    // by the value the shader computes (NVN_DIRECT_POOL_SET), as on the console, not by a handle
    // program evaluated for each draw, which the replay has no means to run.
    host_info.support_pool_textures = true;
    // A compute program with this many conditional blocks (large ones made of predicated instructions: the
    // deferred material programs of a racing game have about 1,000) gets the short ones as selects, before
    // its memory accesses are looked at (PredicateSelectPass). Twenty of that game's programs of 116,000 to
    // 158,000 SPIR-V words on a PC, the driver's compile: 300-1,300 ms before, 190-600 ms after.
    // EDEN_NX2_PRED_SELECT (env.txt, read once; default 200): the number, 0 off, as before. The setting is
    // part of the kept translations' stamp (nvn_recompile_disk.inc disk_open).
    const char* const predicates = std::getenv("EDEN_NX2_PRED_SELECT");
    host_info.predicate_select_ifs =
        predicates && *predicates ? static_cast<u32>((std::max)(std::atoi(predicates), 0)) : 200;
    // The replay binds at most 512 descriptors a draw (vka_draw.c), over every stage: an array of
    // handles a shader indexes (the recompiler makes it up to 1,024 long) gets at most half of
    // them, which still covers the driver's c2 handle tables up into the separate samplers' from
    // the combined slots (an adventure game's shadow cascades index c2 from combined slot 12).
    constexpr u32 max_stage_textures = 256;
    host_info.max_per_stage_descriptor_sampled_images =
        (std::min)(host_info.max_per_stage_descriptor_sampled_images, max_stage_textures);
    host_info.max_descriptor_set_sampled_images =
        (std::min)(host_info.max_descriptor_set_sampled_images, max_stage_textures);
    for (size_t index = 0; index < VideoCore::Surface::MaxPixelFormat; ++index) {
        const auto format = static_cast<VideoCore::Surface::PixelFormat>(index);
        const VkFormat vk_format =
            MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, true, format).format;
        pixel_formats.try_emplace(vk_format, static_cast<Shader::TexturePixelFormat>(index));
    }
    // The replay's 8-bit RGBA formats: the same bytes as Lichii's packed ones.
    pixel_formats.insert_or_assign(VK_FORMAT_R8G8B8A8_UNORM, Shader::TexturePixelFormat::A8B8G8R8_UNORM);
    pixel_formats.insert_or_assign(VK_FORMAT_R8G8B8A8_SNORM, Shader::TexturePixelFormat::A8B8G8R8_SNORM);
    pixel_formats.insert_or_assign(VK_FORMAT_R8G8B8A8_SINT, Shader::TexturePixelFormat::A8B8G8R8_SINT);
    pixel_formats.insert_or_assign(VK_FORMAT_R8G8B8A8_UINT, Shader::TexturePixelFormat::A8B8G8R8_UINT);
    pixel_formats.insert_or_assign(VK_FORMAT_R8G8B8A8_SRGB, Shader::TexturePixelFormat::A8B8G8R8_SRGB);
    // Compute programs with warp ops get pipelines pinned to 32-lane subgroups where the device
    // allows it (vka_pso.c cs_create: entries flagged DMSH_VK_F_SUBGROUP, nvn_recompile.c rc_lib),
    // so their shuffles, votes and ballots are written for 32 lanes, as the guest's warps are.
    // Without it RADV (64-lane subgroups) took the long path for each: an adventure game's title
    // compute shaders carried 600 to 1,000 emulated shuffles each and cost 5 to 8 ms of GPU time
    // a dispatch. EDEN_NX2_CS_WARP32=0 (env.txt): the long path, unpinned, as before.
    // The finished SPIR-V made smaller before the driver compiles it, same results (CompactSpirv). 105
    // programs of a racing game on a PC: 9.3 million words before, 3.5 after, the driver's compile 16.9 s
    // before, 9.6 after. EDEN_NX2_SPIRV_COMPACT (env.txt, read once; default 1): 0 off, as before. The
    // setting is part of the kept translations' stamp (nvn_recompile_disk.inc disk_open).
    const char* const compact = std::getenv("EDEN_NX2_SPIRV_COMPACT");
    profile.compact_spirv = compact == nullptr || *compact != '0';
    compute_profile = profile;
    {
        const char* const setting = std::getenv("EDEN_NX2_CS_WARP32");
        const bool wanted = setting == nullptr || *setting != '0';
        if (wanted && device.IsExtSubgroupSizeControlSupported() &&
            device.IsGuestWarpSizeSupported(VK_SHADER_STAGE_COMPUTE_BIT)) {
            compute_profile.warp_size_potentially_larger_than_guest = false;
            compute_profile.max_subgroup_size = 32;
            // Software HMMA (no cooperative matrices on RDNA2) through shared memory: a lane
            // stores its six fragment words and reads its rows and columns as uvec4s, where
            // the shuffle form costs 32 ds_bpermutes a call that one wave per SIMD cannot hide
            // (an adventure game's title networks). EDEN_NX2_HMMA_STAGED=0: the shuffles.
            const char* const staged = std::getenv("EDEN_NX2_HMMA_STAGED");
            if (!profile.support_cooperative_hmma && !profile.support_cooperative_hmma_16x16x16 &&
                !profile.support_cooperative_hmma_8x8x8 && (staged == nullptr || *staged != '0')) {
                compute_profile.software_hmma_through_shared_memory = true;
            }
            // EDEN_NX2_HMMA_UNROLL=1: both K=8 groups of a call in one block (measurement). Off:
            // An adventure game's title took 35 ms of GPU a frame unrolled, 24.8 ms with the loop.
            const char* const unroll = std::getenv("EDEN_NX2_HMMA_UNROLL");
            compute_profile.software_hmma_unrolled = unroll != nullptr && *unroll == '1';
            // EDEN_NX2_HMMA_SPLIT=1: each output's K=8 group in two chains of four (measurement;
            // An adventure game's title: 25.8 ms of GPU a frame, 24.8 ms without)
            const char* const split = std::getenv("EDEN_NX2_HMMA_SPLIT");
            compute_profile.software_hmma_split_chains = split != nullptr && *split == '1';
            // Packed fp16 multiply-adds for the fp16-accumulator HMMA: half the ALU work, a rounding
            // at every product instead of once a K=8 group (an adventure game's title: 22.3 ms of GPU
            // a frame, 24.7 ms in fp32). EDEN_NX2_HMMA_F16=0: fp32 sums.
            const char* const f16 = std::getenv("EDEN_NX2_HMMA_F16");
            compute_profile.software_hmma_packed_f16 = f16 == nullptr || *f16 != '0';
            // The shuffle form (HMMAs in a loop or an If, which cannot be staged: an adventure game's
            // e6be82d8, 576 calls a loop pass) issues a K=8 group's 16 shuffles first and multiplies
            // after: the 8 ds_bpermutes are in flight together and the wave waits for the LDS once
            // a group instead of four times. Same instructions, same results.
            // EDEN_NX2_HMMA_BATCH=0: each shuffle right before its use, as before.
            const char* const batch = std::getenv("EDEN_NX2_HMMA_BATCH");
            compute_profile.software_hmma_batched_shuffles = batch == nullptr || *batch != '0';
            // More switches for the shuffle form, each part of the kept translations' stamp
            // (nvn_recompile_disk.inc). An adventure game's e6be82d8 is 120 one-wave groups on 72
            // SIMDs: the waves it has keep the SIMDs busy, and more waves a SIMD would not help.
            // EDEN_NX2_HMMA_QUAD=1: A's row words by quad broadcasts (the row's four lanes are
            // the reader's own quad): RADV writes each as one v_mov_b32 with DPP, where the
            // general shuffle is a ds_bpermute through the LDS path (16 of a call's 32). Same
            // values. Measured: no change (22.4 ms of GPU a frame, e6be82d8 4.84 ms): a
            // ds_bpermute costs what the move that replaces it costs.
            const char* const quad = std::getenv("EDEN_NX2_HMMA_QUAD");
            compute_profile.software_hmma_quad_rows =
                quad != nullptr && *quad == '1' && profile.support_quad_shuffles;
            // Packed columns, the default (packed fp16 only): each lane pairs its B word with the
            // next column's (lane ^ 4, one DPP move) before the shuffles, so a reader's two
            // shuffles a k pair bring (column 2t, column 2t + 1) ready for the multiply-add: 4
            // instructions a pass of the loop instead of 8 packs. The same values reach the same
            // multiply-adds (an adventure game: 22.3 -> 20.8 ms of GPU a frame, e6be82d8 4.83 ->
            // 4.30 ms). EDEN_NX2_HMMA_BPAIR=0: two shuffled words packed by the reader, as before.
            const char* const bpair = std::getenv("EDEN_NX2_HMMA_BPAIR");
            compute_profile.software_hmma_packed_columns = bpair == nullptr || *bpair != '0';
            // EDEN_NX2_HMMA_ASHARE=1: A's rows are gathered where the helper is called, once for
            // the calls of a block with the same A (an adventure game's networks: four calls an A, so 16
            // gathers for four calls instead of 64), and the helper runs both K=8 groups
            // straight-line on them (as EDEN_NX2_HMMA_UNROLL=1 does, with no selects and no
            // loop). 16 more registers live across those calls. Same values.
            const char* const ashare = std::getenv("EDEN_NX2_HMMA_ASHARE");
            compute_profile.software_hmma_shared_rows = ashare != nullptr && *ashare == '1';
            // Measured with QUAD and BPAIR: 40.7 ms of GPU a frame (20.8 with BPAIR alone), every
            // shuffle-form shader 2 to 4 times slower, e6be82d8's pipeline 39 s to build (8 s):
            // off. Two measurements of why straight-line helpers lose (UNROLL lost too):
            // EDEN_NX2_HMMA_WRAP=1: a straight-line helper (K=8, UNROLL=1, ASHARE=1) in a loop of
            // one pass: each inlined call is blocks of its own again, with the straight line's
            // instructions. Fast again: the one long block an If arm's 72 calls make is what
            // costs (the compiler's work on it); still slow: running the code once is.
            const char* const wrap = std::getenv("EDEN_NX2_HMMA_WRAP");
            compute_profile.software_hmma_wrapped = wrap != nullptr && *wrap == '1';
            // EDEN_NX2_HMMA_KLOOP=1 (packed fp16, not with ASHARE): one loop pass a k pair, 4 or
            // 8 a call: about 40% less code a call, about twice the instructions executed.
            // Faster: the time follows the size of the code (the driver inlines all 576 calls);
            // near twice slower: it follows the instructions executed. Same values.
            const char* const k_loop = std::getenv("EDEN_NX2_HMMA_KLOOP");
            compute_profile.software_hmma_k_loop = k_loop != nullptr && *k_loop == '1';
            // The statistics (RADV_DEBUG=shaderstats): e6be82d8 wants 212 registers before the
            // scheduler and gets all 256, 144 of them the B words its loop keeps; with ASHARE it
            // wanted 398 and spilled. Two ways to give the straight-line helper room:
            // EDEN_NX2_HMMA_BPIN=1: the packed columns take the lane's own B word through a
            // shuffle too (one more DPP move a K=8 group), so the driver's loop-invariant code
            // motion cannot lift each word's split into halves out of the loop, which is what a
            // straight-line helper (ASHARE, UNROLL) let it do: a second register a word. Same
            // values.
            const char* const bpin = std::getenv("EDEN_NX2_HMMA_BPIN");
            compute_profile.software_hmma_pinned_columns = bpin != nullptr && *bpin == '1';
            // EDEN_NX2_HMMA_BLDS=1 (packed fp16): B words defined in another block than their
            // calls go to shared memory where they are defined, as the pairs the packed columns
            // shuffle (16 uvec2, 128 bytes a word and warp; e6be82d8: 144 words, 18 KiB after its
            // own 4,320 bytes), and a call reads four uvec2 a K=8 group in place of its 8
            // shuffles and their preparation. No register holds a B word through the loop. Same
            // values. A program whose words do not fit the device's shared memory keeps the
            // shuffles. More shared memory a group can mean fewer groups at once on a compute
            // unit: watch the dispatches of many groups (ba079f68, 900).
            const char* const blds = std::getenv("EDEN_NX2_HMMA_BLDS");
            compute_profile.software_hmma_lds_columns = blds != nullptr && *blds == '1';
            // EDEN_NX2_HMMA_SPLITK=<k, 2 to 8> (default off): pass split. An adventure game's e6be82d8
            // is 120 one-wave workgroups on 72 SIMDs and waits on latencies: recorded twice at
            // once it took the time of one (DM_VK_DISPATCH_TWICE: 4.36 ms against 4.30). A
            // compute program whose HMMAs sit in loops, and that keeps nothing of a loop pass's
            // HMMA results but storage buffer stores (emit_spirv_tensor.cpp FindPassSplit), is
            // written so that the replay may dispatch k copies of each workgroup (z count k,
            // vka_draw.c), copy z doing the passes p % k == z: k times the waves, each with 1/k
            // of the multiply-adds. The program reads k from the dispatch, so the translation is
            // the same for every k (the stamp only tells on from off). Same values.
            const char* const splitk = std::getenv("EDEN_NX2_HMMA_SPLITK");
            // (EglantinePS5 2026-12-16: on by default, limited to the programs of
            // EDEN_NX2_HMMA_SPLIT_PROGRAMS, by default an adventure game's e6be82d8 (program
            // 1fdb95ea2565f49c): 75.6 -> 91.1-91.6%, e6be82d8 4.3 -> 2.5 ms, same picture; =0: off)
            compute_profile.software_hmma_pass_split = splitk == nullptr || std::atoi(splitk) >= 2;
            // EDEN_NX2_HMMA_GROUP4=1 (default off): four K=16 calls of a block with the same A go
            // to one helper (an adventure game's networks multiply each A by four B). A K=8 group
            // then gathers A's rows once for the four instead of once a call, and the loop, the
            // selects of A's words and the pass split's check are paid once: about 62
            // instructions a call where the single helper runs about 88 (estimates). A loop still,
            // so nothing of B is loop-invariant for the driver to lift (what made the
            // straight-line helpers spill). Same values: each D is the same multiply-adds in the
            // same order.
            const char* const group4 = std::getenv("EDEN_NX2_HMMA_GROUP4");
            // (EglantinePS5 2026-12-17: on by default: an adventure game 90-92 -> 97.3-97.5%, e6be82d8 2.6 -> 1.8 ms, no spills, same picture; =0: off)
            compute_profile.software_hmma_grouped_calls = group4 == nullptr || *group4 != '0';
            // EDEN_NX2_HMMA_GROUP2=1 (default off; with GROUP4): two or three calls with the same
            // A are grouped too. An adventure game's 0a56002c (64 channels, four warps a
            // workgroup, each warp two of the eight output chunks) multiplies each A by two B,
            // so none of its 144 calls a loop pass was grouped by four (1.87 ms as before). A
            // group of two shares A's gathers, the selects of A's words, the loop and the
            // pass-split check between two calls: about 72 instructions a call where the single
            // helper runs about 88 (estimates). The translation's log says what was grouped
            // ("HMMA groups: ..."). Same values.
            const char* const group2 = std::getenv("EDEN_NX2_HMMA_GROUP2");
            // (EglantinePS5 2026-12-17: on by default: an adventure game 97.1-97.3 -> 98.9-99.0%, 0a56002c 1.87 -> 1.52 ms, ba079f68 1.57 -> 1.23, no spills, same picture; =0: off)
            compute_profile.software_hmma_grouped_pairs = group2 == nullptr || *group2 != '0';
            // EDEN_NX2_HMMA_GROUPP=1 (default off; with GROUP2): a group ends before a call whose
            // B or C words are defined after the group's first call, and that call is tried as
            // the first of the next group. An adventure game's d15370a3 (local 32x2, shared 3072:
            // 768 calls a loop pass, eight an A, two at a time, with the C of each two loaded
            // from shared memory after the two before) had none grouped, because the four taken
            // together never had their operands at hand; it gets 384 groups of two. Same values.
            const char* const groupp = std::getenv("EDEN_NX2_HMMA_GROUPP");
            // (EglantinePS5 2026-12-17: on by default: an adventure game d15370a3 0.90 -> 0.77 ms, same picture; =0: off)
            compute_profile.software_hmma_grouped_prefixes = groupp == nullptr || *groupp != '0';
        }
    }
}

Shader::TexturePixelFormat NvnDirectShaders::PixelFormat(VkFormat format) const {
    const auto it = pixel_formats.find(format);
    return it != pixel_formats.end() ? it->second : Shader::TexturePixelFormat::A8B8G8R8_UNORM;
}

namespace {
/// (PredicateSelectPass) This thread translates the stage again without it: with it the stage had no
/// translation, or a descriptor the replay cannot fill
thread_local bool t_no_predicate_select{};
} // Anonymous namespace

int NvnDirectShaders::Translate(void* context, const nvn_direct_shader_source* source,
                                nvn_direct_shader* shader) {
    // EglantinePS5: the translation's short-lived containers take their memory from this
    // thread's scratch chunks, given back at once when it ends (scratch_arena.h): a translation
    // spent nearly all its time making and freeing small heap blocks. EDEN_RC_SCRATCH (env.txt):
    // 0 the heap as before; 2 every stage is translated both ways and the two results compared
    // (a check that where the memory comes from changes nothing; twice the time).
    static const int scratch_mode{[] {
        const char* const setting{std::getenv("EDEN_RC_SCRATCH")};
        return setting != nullptr ? std::atoi(setting) : 1;
    }()};
    const auto translate{[&](nvn_direct_shader* out, bool scratch) {
        *out = {};
        // Before the try: what a failed translation throws is read while the chunks are there.
        std::optional<Shader::ScratchArena::Scope> scope;
        if (scratch) {
            scope.emplace();
        }
        const auto& shaders{*static_cast<const NvnDirectShaders*>(context)};
        const auto attempt{[&] {
            Shader::ScratchArena::ThreadStats().predicate_ifs = 0;
            try {
                shaders.TranslateStage(*source, *out);
                return 1;
            } catch (const std::exception& exception) {
                Free(context, out);
                std::snprintf(out->error, sizeof(out->error), "%s", exception.what());
                return 0;
            }
        }};
        const int done{attempt()};
        const auto unfilled{[&] {
            return std::ranges::any_of(std::span{out->descs, out->desc_count}, [](const auto& desc) {
                return desc.unsupported != NVN_DIRECT_UNSUPPORTED_NONE;
            });
        }};
        // (not one made ahead that ran into its memory limit: it is given up as before)
        if (Shader::ScratchArena::ThreadStats().predicate_ifs == 0 ||
            (done != 0 ? !unfilled() : source->scratch_limit != 0)) {
            return done;
        }
        t_no_predicate_select = true;
        SCOPE_EXIT {
            t_no_predicate_select = false;
        };
        Free(context, out);
        *out = {};
        return attempt();
    }};
    // EglantinePS5 (early-translate, a measurement): where a large translation's time went.
    // The console translates a stage of ~217k SPIR-V words in 117-165 ms, 0.55-0.75 us a word
    // against ~0.15 for the median stage and ~0.09 on a desktop for the same size; whether
    // that is the thread's CPU share (wall against CPU time), the heap's large blocks or one
    // phase was not known. EDEN_RC_BIG_WORDS (read once; default 65536, 0: no lines): a line
    // for each translation of that many words or more.
    static const size_t big_words{[] {
        const char* const setting{std::getenv("EDEN_RC_BIG_WORDS")};
        return static_cast<size_t>(setting != nullptr ? std::atol(setting) : 65536);
    }()};
    const auto thread_cpu_ns{[]() -> u64 {
#if defined(CLOCK_THREAD_CPUTIME_ID)
        timespec ts;
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
            return static_cast<u64>(ts.tv_sec) * 1'000'000'000ULL + static_cast<u64>(ts.tv_nsec);
        }
#endif
        return 0;
    }};
    Shader::ScratchArena::ThreadStats() = {};
    const auto wall_begin{std::chrono::steady_clock::now()};
    const u64 cpu_begin{big_words != 0 ? thread_cpu_ns() : 0};
    Shader::ScratchArena::SetThreadLimit(source->scratch_limit);
    const int result{translate(shader, scratch_mode != 0)};
    Shader::ScratchArena::SetThreadLimit(0);
    if (big_words != 0 && result != 0 && shader->spirv_words >= big_words) {
        using Phase = Shader::ScratchArena::Phase;
        const Shader::ScratchArena::Stats& stats{Shader::ScratchArena::ThreadStats()};
        const double wall{std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - wall_begin).count()};
        const auto ms{[&](Phase phase) {
            return static_cast<double>(stats.phase_ns[static_cast<unsigned>(phase)]) / 1e6;
        }};
        const double named{ms(Phase::Ssa) + ms(Phase::ConstantPropagation) +
                           ms(Phase::GlobalMemory) + ms(Phase::Texture)};
        LOG_INFO(Render_Vulkan,
                 "NVN direct: large translation (NVN stage {}, {} SPIR-V words, {} KiB of code): "
                 "{:.1f} ms, {:.1f} ms of this thread's CPU; lowering and control flow {:.1f}, "
                 "structure and IR {:.1f}, SSA {:.1f}, constant propagation {:.1f}, global memory "
                 "{:.1f}, textures {:.1f}, the other passes {:.1f}, SPIR-V {:.1f}; the heap: {} "
                 "blocks for the scratch memory ({:.1f} MiB, {:.1f} ms; {:.1f} MiB of chunks), "
                 "given back in {:.1f} ms (EDEN_RC_SCRATCH_HUGE_KB)",
                 source->nvn_stage, shader->spirv_words, source->code_size >> 10, wall,
                 static_cast<double>(thread_cpu_ns() - cpu_begin) / 1e6, ms(Phase::Flow),
                 ms(Phase::Structure), ms(Phase::Ssa), ms(Phase::ConstantPropagation),
                 ms(Phase::GlobalMemory), ms(Phase::Texture), ms(Phase::OtherPasses) - named,
                 ms(Phase::Emit), stats.heap_blocks,
                 static_cast<double>(stats.heap_bytes) / 1048576.0,
                 static_cast<double>(stats.heap_ns) / 1e6,
                 static_cast<double>(stats.chunk_bytes) / 1048576.0,
                 static_cast<double>(stats.free_ns) / 1e6);
    }
    if (scratch_mode == 2) {
        // What differs between two results: 0 nothing, else the first of 1 the result, 2 the
        // SPIR-V, 3 the mesh emulation's vertex shader, 4 the descriptors; `at` is the first
        // differing word, or the first differing byte of the descriptors.
        struct Difference {
            int what{};
            size_t at{};
        };
        const auto first_difference{[](const void* lhs, const void* rhs, size_t bytes) {
            const auto* const a{static_cast<const u8*>(lhs)};
            const auto* const b{static_cast<const u8*>(rhs)};
            size_t at{};
            while (at < bytes && a[at] == b[at]) {
                ++at;
            }
            return at;
        }};
        const auto compare{[&](const nvn_direct_shader& lhs, int lhs_result,
                               const nvn_direct_shader& rhs, int rhs_result) -> Difference {
            if (lhs_result != rhs_result) {
                return {1, 0};
            }
            if (lhs.spirv_words != rhs.spirv_words) {
                return {2, (std::min)(lhs.spirv_words, rhs.spirv_words)};
            }
            if (size_t at{first_difference(lhs.spirv, rhs.spirv, lhs.spirv_words * sizeof(u32))};
                at != lhs.spirv_words * sizeof(u32)) {
                return {2, at / sizeof(u32)};
            }
            if (lhs.vs_words != rhs.vs_words) {
                return {3, (std::min)(lhs.vs_words, rhs.vs_words)};
            }
            if (size_t at{first_difference(lhs.vs_spirv, rhs.vs_spirv, lhs.vs_words * sizeof(u32))};
                at != lhs.vs_words * sizeof(u32)) {
                return {3, at / sizeof(u32)};
            }
            if (lhs.desc_count != rhs.desc_count) {
                return {4, (std::min)(lhs.desc_count, rhs.desc_count) *
                               sizeof(nvn_direct_shader_desc)};
            }
            const size_t desc_bytes{lhs.desc_count * sizeof(nvn_direct_shader_desc)};
            if (size_t at{first_difference(lhs.descs, rhs.descs, desc_bytes)}; at != desc_bytes) {
                return {4, at};
            }
            return {};
        }};
        nvn_direct_shader plain;
        const int plain_result{translate(&plain, false)};
        const Difference difference{compare(*shader, result, plain, plain_result)};
        static std::atomic<u32> checked{}, differing{}, by_arena{}, by_order{}, unstable{};
        const u32 count{++checked};
        if (difference.what != 0) {
            ++differing;
            // Which of the two it follows: the stage is translated twice more, with the heap and
            // with the arena. The heap's two results differing: translating the stage twice does
            // not give the same bytes, whatever the memory. The arena's second result equal to
            // the heap's: the first translation of a stage differs from the later ones (what the
            // callbacks answer). Otherwise it follows the arena.
            nvn_direct_shader plain_again, arena_again;
            const int plain_again_result{translate(&plain_again, false)};
            const int arena_again_result{translate(&arena_again, true)};
            const bool heap_stable{
                compare(plain, plain_result, plain_again, plain_again_result).what == 0};
            const bool arena_stable{
                compare(*shader, result, arena_again, arena_again_result).what == 0};
            const bool later_same{
                compare(arena_again, arena_again_result, plain, plain_result).what == 0};
            const char* const cause{!heap_stable   ? "the heap's own two translations differ"
                                    : later_same   ? "only the first translation differs"
                                    : arena_stable ? "follows the arena"
                                                   : "the arena's own two translations differ"};
            ++(!heap_stable ? unstable : later_same ? by_order : arena_stable ? by_arena : unstable);
            static constexpr std::array<const char*, 5> names{
                "", "result", "SPIR-V word", "vertex SPIR-V word", "descriptor byte"};
            LOG_ERROR(Render_Vulkan,
                      "NVN direct: EDEN_RC_SCRATCH=2: stage {} at {:#x} translates differently "
                      "with the scratch arena: {} {} (descriptor {} + {:#x}); {} / {} words, "
                      "{} / {} descriptors, result {} / {}; {}",
                      source->nvn_stage, source->code_address, names[difference.what],
                      difference.at, difference.at / sizeof(nvn_direct_shader_desc),
                      difference.at % sizeof(nvn_direct_shader_desc), shader->spirv_words,
                      plain.spirv_words, shader->desc_count, plain.desc_count, result,
                      plain_result, cause);
            // The first few differing stages' results, to read with spirv-dis:
            // $DM_TEMP/rc-diff/<code address>-{arena,heap,heap2,arena2}.{spv,descs}, or under
            // the log folder when DM_TEMP names no folder that can be made.
            static std::mutex dump_mutex;
            static std::array<u64, 8> dumped{};
            static size_t dump_count{};
            const std::scoped_lock lock{dump_mutex};
            if (dump_count < dumped.size() &&
                std::find(dumped.begin(), dumped.begin() + dump_count, source->code_address) ==
                    dumped.begin() + dump_count) {
                dumped[dump_count++] = source->code_address;
                std::error_code error;
                std::filesystem::path folder;
                if (const char* const temp{std::getenv("DM_TEMP")}; temp != nullptr && *temp) {
                    folder = std::filesystem::path{temp} / "rc-diff";
                    std::filesystem::create_directories(folder, error);
                }
                if (folder.empty() || error || !std::filesystem::is_directory(folder, error)) {
                    folder = "/data/Tengu/user/log/rc-diff";
                    std::filesystem::create_directories(folder, error);
                }
                const auto write{[&](const char* name, const nvn_direct_shader& from) {
                    const auto base{folder / fmt::format("{:x}-{}", source->code_address, name)};
                    std::ofstream{base.string() + ".spv", std::ios::binary}.write(
                        reinterpret_cast<const char*>(from.spirv),
                        static_cast<std::streamsize>(from.spirv_words * sizeof(u32)));
                    std::ofstream{base.string() + ".descs", std::ios::binary}.write(
                        reinterpret_cast<const char*>(from.descs),
                        static_cast<std::streamsize>(from.desc_count *
                                                     sizeof(nvn_direct_shader_desc)));
                }};
                write("arena", *shader);
                write("heap", plain);
                write("heap2", plain_again);
                write("arena2", arena_again);
                LOG_ERROR(Render_Vulkan, "NVN direct: EDEN_RC_SCRATCH=2: results written to {}/{:x}-*",
                          folder.string(), source->code_address);
            }
            Free(context, &plain_again);
            Free(context, &arena_again);
        }
        if (difference.what != 0 || (count & (count - 1)) == 0) {
            LOG_INFO(Render_Vulkan,
                     "NVN direct: EDEN_RC_SCRATCH=2: {} stages checked, {} differ ({} follow the "
                     "arena, {} only in the first translation, {} not the same twice)",
                     count, differing.load(), by_arena.load(), by_order.load(), unstable.load());
        }
        Free(context, &plain);
    }
    return result;
}

void NvnDirectShaders::Free(void*, nvn_direct_shader* shader) {
    std::free(shader->spirv);
    std::free(shader->descs);
    std::free(shader->vs_spirv);
    shader->spirv = nullptr;
    shader->descs = nullptr;
    shader->vs_spirv = nullptr;
    shader->vs_words = 0;
    shader->spirv_words = 0;
    shader->desc_count = 0;
}

int NvnDirectShaders::MeshHelper(void* context, uint32_t which, uint32_t** words, size_t* count) {
    *words = nullptr;
    *count = 0;
    try {
        const Shader::Profile& profile = static_cast<const NvnDirectShaders*>(context)->profile;
        std::vector<u32> spirv;
        switch (which) {
        case 0:
        case 1:
            spirv = Shader::Backend::SPIRV::EmitMeshEmulationDistribution(profile, which == 1);
            break;
        case 2:
            spirv = Shader::Backend::SPIRV::EmitMeshEmulationIndirectArgs(profile);
            break;
        default:
            return 0;
        }
        *words = static_cast<uint32_t*>(std::malloc(spirv.size() * sizeof(u32)));
        if (*words == nullptr) {
            return 0;
        }
        std::memcpy(*words, spirv.data(), spirv.size() * sizeof(u32));
        *count = spirv.size();
        return 1;
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN direct: mesh emulation helper {}: {}", which, exception.what());
        return 0;
    }
}

void NvnDirectShaders::TranslateStage(const nvn_direct_shader_source& source,
                                      nvn_direct_shader& shader) const {
    const auto flow_begin{std::chrono::steady_clock::now()};   // (early-translate: PhaseTimer)
    NvnDirectEnvironment env{source, *this};
    VideoCommon::ShaderPools pools;
    const Shader::Stage stage = env.ShaderStage();
    const u32 cfg_offset = env.StartAddress() +
                           (stage == Shader::Stage::Compute ? 0 : u32{sizeof(Shader::ProgramHeader)});
    Shader::HostTranslateInfo stage_host_info{host_info};
    if (t_no_predicate_select) {
        stage_host_info.predicate_select_ifs = 0;
    }
    Shader::Maxwell::Flow::CFG cfg{env, pools.flow_block, cfg_offset};
    Shader::ScratchArena::ThreadStats()
        .phase_ns[static_cast<unsigned>(Shader::ScratchArena::Phase::Flow)] +=
        static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - flow_begin).count());
    Shader::IR::Program program{
        Shader::Maxwell::TranslateProgram(pools.inst, pools.block, env, cfg, stage_host_info)};
    std::array<Shader::IR::Program*, 1> programs{&program};
    Shader::Optimization::LimitPipelineSampledTextureArrays(programs, host_info);
    const Shader::Info& info = program.info;
    // The replay's pipeline layouts have push constants for the render area of a draw (nvn_direct.h
    // NVN_DIRECT_RENDER_AREA_OFFSET), and those of the resolution scale while it scales
    // (NVN_DIRECT_SCALE_PUSH_SIZE), each stage in its own bits.
    if (info.uses_render_area && stage == Shader::Stage::Compute) {
        throw Shader::RuntimeError("Reads Lichii's render area push constants in a compute shader");
    }
    if (info.uses_rescaling_uniform &&
        (info.texture_descriptors.size() > nvn_direct_scale_texture_bits(source.nvn_stage) ||
         info.image_descriptors.size() > nvn_direct_scale_image_bits(source.nvn_stage))) {
        throw Shader::RuntimeError("{} textures and {} images, more than the resolution scale's bits for the stage",
                                   info.texture_descriptors.size(), info.image_descriptors.size());
    }

    Shader::RuntimeInfo runtime_info;
    runtime_info.previous_stage_stores.mask.set();
    if (stage == Shader::Stage::VertexB) {
        for (size_t index = 0; index < runtime_info.generic_input_types.size(); ++index) {
            const u8 type = source.vertex_input_types[index];
            runtime_info.generic_input_types[index] =
                type == 1   ? Shader::AttributeType::SignedInt
                : type == 2 ? Shader::AttributeType::UnsignedInt
                            : Shader::AttributeType::Float;
        }
    }
    if (stage == Shader::Stage::Fragment) {
        runtime_info.per_primitive_generics = source.per_primitive_inputs;
    }
    // Mesh emulation without VK_EXT_mesh_shader (the replay's vka_draw.c "Mesh emulation", as GPU
    // emulation's pipeline cache does it): task and mesh programs as compute shaders writing the
    // emulation's buffers, the pixel shader after the vertex shader that draws their output.
    const bool mesh_emulation = source.mesh_emulation != 0 &&
                                (stage == Shader::Stage::Task || stage == Shader::Stage::Mesh);
    const bool after_task = stage == Shader::Stage::Task ||
                            (source.mesh_emulation & NVN_DIRECT_MESH_EMU_AFTER_TASK) != 0;
    u32 payload_stride = 0;
    u32 mesh_written = 0;
    bool mesh_primitive_id = false;
    if (mesh_emulation) {
        runtime_info.mesh_as_compute = true;
        runtime_info.mesh_output_binding = source.first_binding + NVN_DIRECT_MESH_EMU_OUTPUT_SLOT;
        if (after_task) {
            payload_stride = stage == Shader::Stage::Task
                                 ? (std::max)(program.mesh.payload_words, 2U)
                                 : source.mesh_payload_stride;
            if (payload_stride == 0) {
                throw Shader::RuntimeError("Mesh emulation after a task program without its payload stride");
            }
            runtime_info.mesh_task_payload_binding =
                source.first_binding + NVN_DIRECT_MESH_EMU_PAYLOAD_SLOT;
            runtime_info.mesh_task_offsets_binding =
                source.first_binding + NVN_DIRECT_MESH_EMU_OFFSETS_SLOT;
            runtime_info.mesh_task_args_binding = source.first_binding + NVN_DIRECT_MESH_EMU_ARGS_SLOT;
            runtime_info.mesh_task_payload_stride = payload_stride;
        }
    }
    if (mesh_emulation && stage == Shader::Stage::Mesh) {
        // What the emulation draws (vk_pipeline_cache.cpp's checks): points, lines or triangles of
        // a program with vertices; per-primitive generics apart from the per-vertex ones; Layer and
        // ViewportIndex from a vertex shader only with VK_EXT_shader_viewport_index_layer.
        const Shader::MeshInfo& mesh = program.mesh;
        if ((mesh.topology != 0 && mesh.topology != 1 && mesh.topology != 4) ||
            mesh.vertex_lines.empty() || mesh.max_vertices == 0 || mesh.max_primitives == 0) {
            throw Shader::RuntimeError("Mesh emulation of topology {}, {} vertex lines, {} vertices, {} primitives",
                                       mesh.topology, mesh.vertex_lines.size(), mesh.max_vertices,
                                       mesh.max_primitives);
        }
        u32 vertex_generics = 0, primitive_generics = 0;
        for (const u32 line : mesh.vertex_lines) {
            const auto attribute{static_cast<Shader::IR::Attribute>(line)};
            if (Shader::IR::IsGeneric(attribute)) {
                vertex_generics |= 1U << Shader::IR::GenericAttributeIndex(attribute);
            }
        }
        for (const u32 line : mesh.primitive_lines) {
            const auto attribute{static_cast<Shader::IR::Attribute>(line)};
            if (Shader::IR::IsGeneric(attribute)) {
                primitive_generics |= 1U << Shader::IR::GenericAttributeIndex(attribute);
            } else if (attribute == Shader::IR::Attribute::PrimitiveId) {
                mesh_primitive_id = true;
            } else if ((attribute == Shader::IR::Attribute::Layer ||
                        attribute == Shader::IR::Attribute::ViewportIndex) &&
                       !profile.support_viewport_index_layer_non_geometry) {
                throw Shader::RuntimeError("Mesh emulation of a per-primitive Layer or ViewportIndex without VK_EXT_shader_viewport_index_layer");
            }
        }
        if ((vertex_generics & primitive_generics) != 0) {
            throw Shader::RuntimeError("Mesh emulation of generics {:#x} written both per vertex and per primitive",
                                       vertex_generics & primitive_generics);
        }
        mesh_written = vertex_generics | primitive_generics;
    }
    if (stage == Shader::Stage::Geometry) {
        const bool tessellated{source.input_topology == NVN_DIRECT_TOPOLOGY_TESSELLATED};
        runtime_info.input_topology =
            tessellated ? Shader::InputTopology::Triangles
                        : static_cast<Shader::InputTopology>(source.input_topology);
        // EglantinePS5: every vertex shader's translation ends by converting z from -w..w to 0..w, also one a geometry
        // shader follows (it is translated without knowing). The geometry shader then converted the same z once more at
        // EmitVertex: depth (d + 1) / 2 in place of d. A party game draws its characters' depth through culling
        // geometry shaders and their colour without one, depth test EQUAL: no pixel passed. The geometry shader now reads
        // the z the guest's vertex shader wrote. (A tessellation evaluation shader does not convert: nothing to undo.)
        // EDEN_NVN_GS_DEPTH=0: as before; part of the kept translations' stamp, nvn_recompile_disk.inc disk_open
        // (Read at each translation, not once: headless/main.cpp sets it for one game, and the next may run in this process.)
        const bool undo_enabled{[] {
            const char* const setting{std::getenv("EDEN_NVN_GS_DEPTH")};
            return !setting || *setting != '0';
        }()};
        runtime_info.undo_input_depth_mode =
            undo_enabled && !tessellated && source.convert_depth != 0 && !profile.support_native_ndc;
    }
    if (stage == Shader::Stage::VertexB || stage == Shader::Stage::TessellationEval ||
        stage == Shader::Stage::Geometry || stage == Shader::Stage::Mesh) {
        runtime_info.convert_depth_mode = source.convert_depth != 0;
    }
    // EglantinePS5 (DM_VK_XFB): the outputs the program captures (nvn_recompile_xfb.inc), as Eden's
    // MakeTransformFeedbackVaryings gives them: neighbouring words of one output vector are one varying.
    if (source.xfb != nullptr) {
        if (stage != Shader::Stage::VertexB && stage != Shader::Stage::TessellationEval &&
            stage != Shader::Stage::Geometry) {
            throw Shader::RuntimeError("Transform feedback from NVN stage {}", source.nvn_stage);
        }
        const nvn_direct_xfb& xfb = *source.xfb;
        constexpr u32 position = static_cast<u32>(Shader::IR::Attribute::PositionX);
        constexpr u32 generics = static_cast<u32>(Shader::IR::Attribute::Generic0X);
        for (u32 buffer = 0; buffer < 4; ++buffer) {
            for (u32 word = 0; xfb.stride[buffer] != 0 && word < xfb.count[buffer]; ++word) {
                const u32 attribute = xfb.attr[buffer][word];
                if (attribute == 0 || attribute == 0xff) {
                    continue;
                }
                if (attribute < position || attribute >= generics + 32 * 4) {
                    throw Shader::RuntimeError("Captures output word {}: only the position and the generics can be", attribute);
                }
                Shader::TransformFeedbackVarying varying{.buffer = buffer,
                                                         .stream = xfb.stream[buffer],
                                                         .stride = xfb.stride[buffer],
                                                         .offset = word * 4,
                                                         .components = 1};
                while (word + 1 < xfb.count[buffer] &&
                       xfb.attr[buffer][word + 1] == attribute + varying.components &&
                       (attribute + varying.components) / 4 == attribute / 4) {
                    ++varying.components;
                    ++word;
                }
                // The position is one built-in vector in SPIR-V: captured whole or not at all.
                if (attribute / 4 == position / 4 && varying.components != 4) {
                    throw Shader::RuntimeError("Captures {} components of the position from word {}", varying.components, attribute);
                }
                if (runtime_info.xfb_varyings[attribute].components != 0) {
                    throw Shader::RuntimeError("Captures output word {} twice", attribute);
                }
                runtime_info.xfb_varyings[attribute] = varying;
                runtime_info.xfb_count = (std::max)(runtime_info.xfb_count, attribute + 1);
            }
        }
        if (runtime_info.xfb_count == 0) {
            throw Shader::RuntimeError("Captures nothing");
        }
        if (xfb.keep_depth != 0) {
            runtime_info.convert_depth_mode = false;
        } else if (runtime_info.convert_depth_mode && runtime_info.xfb_varyings[position].components != 0) {
            LOG_ERROR(Render_Vulkan, "[RED] NVN direct: a rasterized program captures its position: the captured z is Vulkan's (0..w), not the game's (-w..w)");
        }
    }
    // (not task and mesh programs: their epilogue's markers expect the program's own returns)
    // EglantinePS5: nor pixel shaders. The note is the shader's only memory write, and any write without early fragment
    // tests makes the hardware run every fragment's shader before the depth test (RADV: late Z, executed on HiZ fail):
    // A racing game's clustered-lighting material (1,094 of its 2,048 pixel shaders carry the guard) went from 0.x to
    // 6.7-8.3 ms a frame when its mesh was largely hidden. The safety counter still ends every loop (emit_spirv.cpp)
    const bool loop_guard = stage != Shader::Stage::Task && stage != Shader::Stage::Mesh && stage != Shader::Stage::Fragment &&
                            !Settings::values.disable_shader_loop_safety_checks &&
                            std::ranges::any_of(program.syntax_list, [](const Shader::IR::AbstractSyntaxNode& node) {
                                return node.type == Shader::IR::AbstractSyntaxNode::Type::Repeat;
                            });
    if (loop_guard) {
        runtime_info.loop_guard_binding = source.first_binding + NVN_DIRECT_LOOP_GUARD_SLOT;
    }
    // EglantinePS5: an NVN1 program that stores to addresses it loaded from memory stores there through guest
    // memory's table of device addresses. Routed among the storage buffers bound, such a store was dropped when
    // none held the address: a party game sets the indirect draw records of its triangle culling with a
    // vertex shader that reads the records' addresses from a storage buffer (count 0, instance count 1), so the
    // culling shaders counted on from an old record's indices and the draws with those counts hung the GPU.
    // A native program's stores mostly find their buffers: it takes this way only when one may have none (a digging
    // game resets its terrain's indirect draw records with the same kind of vertex shader; none was reset, their
    // instance counts stayed 0 and the terrain's colour was never drawn).
    const bool raw_global =
        (env.IsNativeProgram() ? raw_global_native && info.stores_global_memory && info.stores_unbound_global_memory
                               : raw_global_memory && info.stores_global_memory) &&
        profile.support_int64 && stage != Shader::Stage::Task && stage != Shader::Stage::Mesh;
    if (raw_global) {
        runtime_info.global_memory_table_binding = source.first_binding + NVN_DIRECT_GMEM_MAP_SLOT;
    }
    // After the mesh emulation's vertex shader: per-primitive generics arrive flat from each
    // primitive's own vertices, and its PrimitiveId at the location the vertex shader writes it
    // (MeshEmulationPrimitiveIdLocation) unless this shader reads a generic there itself.
    const bool after_emulation = stage == Shader::Stage::Fragment && source.mesh_emulation != 0;
    runtime_info.per_primitive_flat = after_emulation;
    Shader::Maxwell::ConvertLegacyToGeneric(program, runtime_info);
    if (after_emulation && source.mesh_primitive_id != 0 &&
        info.loads[Shader::IR::Attribute::PrimitiveId]) {
        const u32 location =
            Shader::Backend::SPIRV::MeshEmulationPrimitiveIdLocation(source.mesh_written);
        if (location != ~0U && !info.loads.Generic(location)) {
            runtime_info.primitive_id_location = location;
        }
    }
    Shader::Backend::Bindings bindings;
    bindings.unified = source.first_binding;
    bindings.texture_scaling_index = nvn_direct_scale_texture_bit(source.nvn_stage);
    bindings.image_scaling_index = nvn_direct_scale_image_bit(source.nvn_stage);
    bindings.render_area_offset = NVN_DIRECT_RENDER_AREA_OFFSET;
    bindings.pool_set = NVN_DIRECT_POOL_SET;
    bindings.pool_texture_binding = NVN_DIRECT_POOL_TEXTURE_BINDING;
    bindings.pool_sampler_binding = NVN_DIRECT_POOL_SAMPLER_BINDING;
    bindings.pool_image_binding = NVN_DIRECT_POOL_IMAGE_BINDING;
    std::optional<Shader::ScratchArena::PhaseTimer> emit_timer{std::in_place,
                                                               Shader::ScratchArena::Phase::Emit};
    // EglantinePS5: EDEN_NX2_HMMA_SPLIT_PROGRAMS=<key prefix>[,<key prefix>...] (the program keys
    // EDEN_NX2_SHADER_DUMP names files by): only those programs are written for the pass split; the
    // others are translated as before (an adventure game: a qualifying program run unsplit, 0a56002c,
    // took 2.10 ms where the plain one takes 1.88). Each translation takes its own copy of the
    // profile (two may be made at once).
    const Shader::Profile* use = stage == Shader::Stage::Compute ? &compute_profile : &profile;
    Shader::Profile filtered;
    if (stage == Shader::Stage::Compute && compute_profile.software_hmma_pass_split) {
        // (unset: the default list; set but empty: every qualifying program)
        const char* list = std::getenv("EDEN_NX2_HMMA_SPLIT_PROGRAMS");
        if (list == nullptr) list = "1fdb95ea2565f49c";
        if (*list != 0) {
            const std::string key = fmt::format("{:016x}", env.ProgramKey());
            bool named = false;
            for (std::string_view rest{list}; !rest.empty() && !named;) {
                const auto comma = rest.find(',');
                const auto prefix = rest.substr(0, comma);
                named = !prefix.empty() && key.starts_with(prefix);
                rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            }
            if (!named) {
                filtered = compute_profile;
                filtered.software_hmma_pass_split = false;
                use = &filtered;
            }
        }
    }
    const std::vector<u32> spirv{
        Shader::Backend::SPIRV::EmitSPIRV(*use, runtime_info, program, bindings)};
    emit_timer.reset();
    if (env.DumpKey() != 0) {
        // Beside the program: its translation as the replay builds it, for spirv-dis. A program
        // has a translation per draw state (depth mode, input types, a geometry shader's input
        // primitive), which can be made at once on two threads: each is named by its SPIR-V's
        // hash, written whole under a name of its own and then renamed into place.
        u64 hash = 0xcbf29ce484222325ULL;
        for (const u32 word : spirv) {
            hash = (hash ^ word) * 0x100000001b3ULL;
        }
        const auto path = std::filesystem::path{std::getenv("EDEN_NX2_SHADER_DUMP")} /
                          fmt::format("{:016x}-direct-{}-{:016x}.spv", env.DumpKey(),
                                      source.first_binding, hash);
        auto partial = path;
        partial += fmt::format(".{}.part", std::hash<std::thread::id>{}(std::this_thread::get_id()));
        std::ofstream file{partial, std::ios::binary};
        file.write(reinterpret_cast<const char*>(spirv.data()),
                   static_cast<std::streamsize>(spirv.size() * sizeof(u32)));
        file.close();
        std::error_code error;
        if (!file || (std::filesystem::rename(partial, path, error), error)) {
            std::filesystem::remove(partial, error);
        }
        LOG_INFO(Render_Vulkan, "NVN direct: dumped program {:016x} ({}): {} SPIR-V words",
                 env.DumpKey(), static_cast<int>(stage), spirv.size());
    }

    // The descriptors in the order the SPIR-V backend numbers them (EmitContext:
    // DefineConstantBuffers, DefineStorageBuffers, DefineTextureBuffers, DefineImageBuffers,
    // DefineTextures, DefineImages).
    std::vector<nvn_direct_shader_desc> descs;
    u32 binding = source.first_binding;
    const auto add = [&](nvn_direct_shader_desc desc, u32 slots) {
        desc.binding = static_cast<u16>(binding);
        // Every byte of a descriptor is given a value: the three after the last field were
        // whatever the stack held, so two translations of a stage gave records that differ as
        // bytes (the kept translations' file, EDEN_RC_SCRATCH=2's comparison).
        static_assert(offsetof(nvn_direct_shader_desc, pool) + sizeof(desc.pool) + 3 ==
                      sizeof(nvn_direct_shader_desc));
        nvn_direct_shader_desc& kept{descs.emplace_back()};
        std::memset(static_cast<void*>(&kept), 0, sizeof(kept));
        std::memcpy(static_cast<void*>(&kept), &desc,
                    offsetof(nvn_direct_shader_desc, pool) + sizeof(desc.pool));
        binding += slots;
    };
    const auto handle = [](nvn_direct_shader_desc desc, const auto& from) {
        desc.cbuf_index = from.cbuf_index;
        desc.cbuf_offset = from.cbuf_offset;
        desc.count = from.count;
        desc.size_shift = from.size_shift;
        if (from.handle_program != ~0U) {
            desc.unsupported = NVN_DIRECT_UNSUPPORTED_HANDLE_PROGRAM;
        }
        return desc;
    };
    u32 cbuf_slots = 0;
    for (const Shader::ConstantBufferDescriptor& cbuf : info.constant_buffer_descriptors) {
        add({.kind = NVN_DIRECT_DESC_CBUF,
             .vk_type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
             .count = cbuf.count,
             .cbuf_index = cbuf.index,
             .unsupported = static_cast<u8>(cbuf.count != 1 ? NVN_DIRECT_UNSUPPORTED_ARRAY
                                                            : NVN_DIRECT_UNSUPPORTED_NONE)},
            cbuf.count);
        cbuf_slots += cbuf.count;
    }
    if (profile.support_descriptor_aliasing) {
        binding += static_cast<u32>(info.constant_buffer_descriptors.size()) - cbuf_slots;
    }
    for (const Shader::StorageBufferDescriptor& ssbo : info.storage_buffers_descriptors) {
        add({.kind = NVN_DIRECT_DESC_STORAGE,
             .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
             .count = 1,
             .cbuf_index = ssbo.cbuf_index,
             .cbuf_offset = ssbo.cbuf_offset,
             .is_written = ssbo.is_written,
             .indirect_offset = ssbo.indirect_offset},
            ssbo.count);
    }
    for (const Shader::TextureBufferDescriptor& texbuf : info.texture_buffer_descriptors) {
        nvn_direct_shader_desc desc{.kind = NVN_DIRECT_DESC_TEXTURE_BUFFER,
                                    .vk_type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                                    .texture_type = static_cast<u8>(Shader::TextureType::Buffer)};
        desc = handle(desc, texbuf);
        desc.shift_left = texbuf.shift_left;
        desc.has_secondary = texbuf.has_secondary;
        add(desc, 1);
    }
    for (const Shader::ImageBufferDescriptor& imgbuf : info.image_buffer_descriptors) {
        nvn_direct_shader_desc desc{.kind = NVN_DIRECT_DESC_IMAGE_BUFFER,
                                    .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                                    .texture_type = static_cast<u8>(Shader::TextureType::Buffer),
                                    .is_integer = imgbuf.is_integer,
                                    .is_written = imgbuf.is_written};
        desc = handle(desc, imgbuf);
        if (!desc.unsupported && imgbuf.count != 1) {
            desc.unsupported = NVN_DIRECT_UNSUPPORTED_ARRAY;
        }
        add(desc, 1);
    }
    for (const Shader::TextureDescriptor& texture : info.texture_descriptors) {
        nvn_direct_shader_desc desc{.kind = NVN_DIRECT_DESC_TEXTURE,
                                    .vk_type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                    .texture_type = static_cast<u8>(texture.type),
                                    .is_depth = texture.is_depth,
                                    .is_multisample = texture.is_multisample,
                                    .is_integer = texture.is_integer};
        desc = handle(desc, texture);
        desc.shift_left = texture.shift_left;
        desc.has_secondary = texture.has_secondary;
        desc.secondary_index = texture.secondary_cbuf_index;
        desc.secondary_offset = texture.secondary_cbuf_offset;
        desc.secondary_shift_left = texture.secondary_shift_left;
        if (texture.handle_is_pointer_word) {
            desc.unsupported = NVN_DIRECT_UNSUPPORTED_POINTER_WORD;
        }
        desc.pool = texture.is_pool;
        add(desc, 1);
    }
    for (const Shader::ImageDescriptor& image : info.image_descriptors) {
        nvn_direct_shader_desc desc{.kind = NVN_DIRECT_DESC_IMAGE,
                                    .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                    .texture_type = static_cast<u8>(image.type),
                                    .is_integer = image.is_integer,
                                    .is_written = image.is_written,
                                    .is_atomic = info.uses_atomic_image_u32 && image.is_integer};
        desc = handle(desc, image);
        if (!desc.unsupported && image.count != 1) {
            desc.unsupported = NVN_DIRECT_UNSUPPORTED_ARRAY;
        } else if (!desc.unsupported && image.is_byte_addressed) {
            desc.unsupported = NVN_DIRECT_UNSUPPORTED_BYTE_ADDRESSED;
        }
        desc.pool = image.is_pool;
        add(desc, 1);
    }
    const u32 slots = mesh_emulation ? NVN_DIRECT_MESH_EMU_ARGS_SLOT
                      : raw_global   ? NVN_DIRECT_GMEM_MAP_SLOT
                                     : NVN_DIRECT_LOOP_GUARD_SLOT;
    if (binding > source.first_binding + slots) {
        throw Shader::RuntimeError("{} bindings, the stage's range has {}", binding - source.first_binding,
                                   slots);
    }
    if (raw_global) {
        binding = source.first_binding + NVN_DIRECT_GMEM_MAP_SLOT;
        add({.kind = NVN_DIRECT_DESC_GMEM_MAP,
             .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
             .count = 1,
             .is_written = 1},
            1);
        LOG_INFO(Render_Vulkan, "NVN direct: a program of NVN stage {} (code at {:#x}, {}) stores to addresses it computes: "
                                "through guest memory's table",
                 source.nvn_stage, source.code_address, env.IsNativeProgram() ? "native" : "NVN1");
    }
    if (loop_guard) {
        binding = source.first_binding + NVN_DIRECT_LOOP_GUARD_SLOT;
        add({.kind = NVN_DIRECT_DESC_LOOP_GUARD, .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .count = 1}, 1);
    }
    std::vector<u32> vs_spirv;
    if (mesh_emulation) {
        const auto add_emulation = [&](u32 which, u32 slot) {
            binding = source.first_binding + slot;
            add({.kind = NVN_DIRECT_DESC_MESH_EMU,
                 .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 .count = 1,
                 .cbuf_index = which,
                 .is_written = 1},
                1);
        };
        if (after_task) {
            add_emulation(NVN_DIRECT_MESH_EMU_PAYLOAD, NVN_DIRECT_MESH_EMU_PAYLOAD_SLOT);
        }
        if (stage == Shader::Stage::Mesh) {
            if (after_task) {
                add_emulation(NVN_DIRECT_MESH_EMU_ARGS, NVN_DIRECT_MESH_EMU_ARGS_SLOT);
                add_emulation(NVN_DIRECT_MESH_EMU_OFFSETS, NVN_DIRECT_MESH_EMU_OFFSETS_SLOT);
            }
            add_emulation(NVN_DIRECT_MESH_EMU_OUTPUT, NVN_DIRECT_MESH_EMU_OUTPUT_SLOT);
            // The vertex shader drawing the blocks, in the vertex range (first binding 0).
            vs_spirv = Shader::Backend::SPIRV::EmitMeshEmulationVertex(
                profile, program.mesh, NVN_DIRECT_MESH_EMU_OUTPUT_SLOT,
                after_task ? NVN_DIRECT_MESH_EMU_ARGS_SLOT : ~0U,
                runtime_info.convert_depth_mode && !profile.support_native_ndc, 1.0f,
                mesh_primitive_id ? Shader::Backend::SPIRV::MeshEmulationPrimitiveIdLocation(mesh_written)
                                  : ~0U);
            shader.mesh_block_words = Shader::Backend::SPIRV::MeshEmulationBlockWords(program.mesh);
            shader.mesh_group_vertices = program.mesh.max_primitives * program.mesh.PrimitiveVertices();
            shader.mesh_topology = program.mesh.topology;
            shader.mesh_written = mesh_written;
            shader.mesh_primitive_id = mesh_primitive_id ? 1 : 0;
        }
        shader.mesh_payload_stride = payload_stride;
        binding = source.first_binding + NVN_DIRECT_MESH_EMU_OUTPUT_SLOT + 1;
    }
    if (const u32 end = BindingEnd(spirv); end > binding) {
        throw Shader::RuntimeError("The SPIR-V binds up to {}, its descriptors end at {}", end,
                                   binding);
    }

    shader.spirv = static_cast<u32*>(std::malloc(spirv.size() * sizeof(u32)));
    shader.descs = static_cast<nvn_direct_shader_desc*>(
        std::malloc((std::max)(descs.size(), size_t{1}) * sizeof(nvn_direct_shader_desc)));
    if (!shader.spirv || !shader.descs) {
        throw Shader::RuntimeError("Out of memory");
    }
    std::memcpy(shader.spirv, spirv.data(), spirv.size() * sizeof(u32));
    shader.spirv_words = spirv.size();
    if (!vs_spirv.empty()) {
        shader.vs_spirv = static_cast<u32*>(std::malloc(vs_spirv.size() * sizeof(u32)));
        if (!shader.vs_spirv) {
            throw Shader::RuntimeError("Out of memory");
        }
        std::memcpy(shader.vs_spirv, vs_spirv.data(), vs_spirv.size() * sizeof(u32));
        shader.vs_words = vs_spirv.size();
    }
    std::memcpy(shader.descs, descs.data(), descs.size() * sizeof(nvn_direct_shader_desc));
    shader.desc_count = static_cast<u32>(descs.size());
    shader.local[0] = program.workgroup_size[0];
    shader.local[1] = program.workgroup_size[1];
    shader.local[2] = program.workgroup_size[2];
    shader.shared = program.shared_memory_size;
    for (u32 index = 0; index < 32; ++index) {
        if (stage == Shader::Stage::VertexB && info.loads.Generic(index)) {
            shader.input_mask |= 1U << index;
        }
        if (stage == Shader::Stage::Fragment && index < info.stores_frag_color.size() &&
            info.stores_frag_color[index]) {
            shader.output_mask |= 1U << index;
        }
    }
    for (const u32 line : program.mesh.primitive_lines) {
        const auto attribute{static_cast<Shader::IR::Attribute>(line)};
        if (stage == Shader::Stage::Mesh && Shader::IR::IsGeneric(attribute)) {
            shader.per_primitive_outputs |= 1U << Shader::IR::GenericAttributeIndex(attribute);
        }
    }
    shader.ssbo_align = static_cast<u32>(host_info.min_ssbo_alignment);
    shader.uses_render_area = info.uses_render_area ? 1 : 0;
}

} // namespace Vulkan

// EglantinePS5 (DM_VK_CS_INTERP, vka_interp.inc): a compute program's SPIR-V as the operations
// vulkan_nvn_direct_interp.comp runs. 1 = made, out->words the caller's (free); 0: out->why says why not
extern "C" int nvn_direct_interp_build(const uint32_t* code, size_t count, nvn_direct_interp* out) {
    *out = {};
    try {
        const auto program{Shader::Backend::SPIRV::BuildInterp({code, count})};
        out->why = program.why;
        out->why_detail = program.why_detail;
        if (program.words.empty()) {
            return 0;
        }
        out->registers = program.registers;
        out->shared_words = program.shared_words;
        out->local_words = program.local_words;
        out->uniform_count = static_cast<uint32_t>(program.uniforms.size());
        out->storage_count = static_cast<uint32_t>(program.storages.size());
        std::ranges::copy(program.uniforms, out->uniforms);
        std::ranges::copy(program.storages, out->storages);
        out->bytes = program.words.size() * sizeof(uint32_t);
        out->words = static_cast<uint32_t*>(std::malloc(out->bytes));
        if (out->words == nullptr) {
            out->why = "no memory";
            return 0;
        }
        std::memcpy(out->words, program.words.data(), out->bytes);
        return 1;
    } catch (const std::exception&) {
        out->why = "no memory";
        return 0;
    }
}

#endif
