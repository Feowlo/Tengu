// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <utility>
#include <vector>
#include "common/container/unordered_map.h"

#include "common/common_types.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/shader_info.h"
#include "shader_recompiler/stage.h"
#include "shader_recompiler/frontend/ir/value.h"

namespace Shader::IR {
class Inst;
}

namespace Shader {

struct CbufWordKey {
    u32 index;
    u32 offset;
    constexpr bool operator==(const CbufWordKey& o) const noexcept {
        return index == o.index && offset == o.offset;
    }
};

struct CbufWordKeyHash {
    constexpr size_t operator()(const CbufWordKey& k) const noexcept {
        return (size_t(k.index) << 32) ^ k.offset;
    }
};

struct HandleKey {
    u32 index, offset, shift_left;
    u32 sec_index, sec_offset, sec_shift_left;
    u32 count;
    bool has_secondary;
    constexpr bool operator==(const HandleKey& o) const noexcept {
        return std::tie(index, offset, shift_left, sec_index, sec_offset, sec_shift_left, count, has_secondary)
            == std::tie(o.index, o.offset, o.shift_left, o.sec_index, o.sec_offset, o.sec_shift_left, o.count, o.has_secondary);
    }
};
struct HandleKeyHash {
    constexpr size_t operator()(const HandleKey& k) const noexcept {
        size_t h = (size_t(k.index) << 32) ^ k.offset;
        h ^= (size_t(k.shift_left) << 1);
        h ^= (size_t(k.sec_index) << 33) ^ (size_t(k.sec_offset) << 2);
        h ^= (size_t(k.sec_shift_left) << 3);
        h ^= (size_t(k.count) << 7);
        return h ^ (k.has_secondary ? 0x9e3779b97f4a7c15ULL : 0ULL);
    }
};

struct ConstBufferAddr {
    u32 index;
    u32 offset;
    u32 shift_left;
    u32 secondary_index;
    u32 secondary_offset;
    u32 secondary_shift_left;
    IR::U32 dynamic_offset;
    u32 count;
    bool has_secondary;
    u32 handle_program{~0U}; ///< index in Info::handle_programs for a handle computed per draw
    /// Read from the pools by the handle in dynamic_offset (HostTranslateInfo::support_pool_textures)
    bool pool{};
    /// An element of a table whose length nothing in the shader bounds
    bool open_table{};
};

/// EglantinePS5: what a translation asks about the texture a handle names (NoteTextureQuestion)
enum class TextureQuestion : u32 {
    Type,        ///< its type, any of them
    IsRect,      ///< only whether it is a rectangle texture
    IsBuffer,    ///< only whether it is a texture buffer
    PixelFormat, ///< its pixel format
    IsInteger,   ///< only whether that format is an integer one
};

class Environment {
public:
    virtual ~Environment() = default;

    [[nodiscard]] virtual u64 ReadInstruction(u32 address) = 0;

    [[nodiscard]] virtual u32 TranslateProgramAddress(u32 address) const { return address; }

    /// A Switch 2 native program lowered to Maxwell instructions. Its storage buffer pointers are
    /// raw 8-byte arguments in constant buffers, without the NVN descriptor layout.
    [[nodiscard]] virtual bool IsNativeProgram() const { return false; }

    /// Native programs: whether the 8-byte constant at (index, offset) is a mapped GPU address.
    /// Native argument tables mix pointers with scalars (sizes, strides).
    [[nodiscard]] virtual bool IsCbufStorageBufferPointer(u32, u32) { return true; }

    /// Native programs: whether the 8 bytes at `indirect` past the pointer at (index, offset) are
    /// a mapped GPU address (a pointer table the program loads its buffer pointer from).
    [[nodiscard]] virtual bool IsCbufIndirectStorageBufferPointer(u32, u32, u32) {
        return true;
    }

    /// Native programs: (index, offset) slots classified as non-pointers because they were null.
    [[nodiscard]] virtual std::vector<std::pair<u32, u32>> NullStoragePointerSlots() const {
        return {};
    }

    /// Native programs: the classified slots bound as storage buffer pointers, as the sorted keys
    /// of their classification (direct and pointer-table slots).
    [[nodiscard]] virtual std::vector<u64> MappedStoragePointerKeys() const {
        return {};
    }

    [[nodiscard]] virtual u32 ReadCbufValue(u32 cbuf_index, u32 cbuf_offset) = 0;

    [[nodiscard]] virtual TextureType ReadTextureType(u32 raw_handle) = 0;

    /// EglantinePS5: false for a translation made before any draw (its handles all read as 0, so
    /// ReadTextureType can only answer 2D): a size query then takes the type another instruction
    /// samples the same handle with, when there is one.
    [[nodiscard]] virtual bool KnowsTextureTypes() const { return true; }

    /// EglantinePS5: told before each question about a texture, with the constant buffer words its
    /// handle is read from. Type: what a size query took from another instruction instead of
    /// asking (!KnowsTextureTypes); 2D when it is asked now. A translation made before any draw
    /// then knows which texture each of its answers depends on.
    virtual void NoteTextureQuestion(const ConstBufferAddr&, TextureQuestion, TextureType) {}

    /// EglantinePS5: the type a size query of the texture is answered with when no draw is known
    /// (!KnowsTextureTypes): sampled is what would be taken, the type another instruction samples the
    /// handle with (2D when none does). Another answer is a guess, told to NoteTextureQuestion.
    [[nodiscard]] virtual TextureType AssumedTextureType(const ConstBufferAddr&, TextureType sampled) {
        return sampled;
    }

    /// EglantinePS5: whether a 1D texel fetch at level 0 of a handle nothing else samples is taken to
    /// read a texel buffer when no draw is known (!KnowsTextureTypes); told to NoteTextureQuestion
    /// (IsBuffer, answered Buffer), so the draw is asked. A buffer fetch and a 1D texture's are the
    /// same instruction.
    [[nodiscard]] virtual bool AssumesFetchBuffers() const { return false; }

    /// EglantinePS5: whether NotePointerPair is wanted (a translation made before any draw), and a
    /// constant buffer word pair (index, offset) an address is built of: its low word is summed
    /// into the address's low half and its high word into the high half, as only a pointer's are.
    /// A stride: an array of such pairs from there on, read at a dynamic offset. Weak: the two
    /// halves are those of different addresses.
    [[nodiscard]] virtual bool WantsPointerPairs() const { return false; }
    virtual void NotePointerPair(u32, u32, u32, bool) {}

    /// EglantinePS5: told before an IsInteger question asked without a draw (!KnowsTextureTypes) about
    /// an image the shader accesses with an integer format of its own: take its texture as one of an
    /// integer format too. Told to NoteTextureQuestion as any guess, so the draw is asked.
    virtual void AssumeIntegerFormat() {}

    [[nodiscard]] virtual TexturePixelFormat ReadTexturePixelFormat(u32 raw_handle) = 0;

    [[nodiscard]] virtual bool IsTexturePixelFormatInteger(u32 raw_handle) = 0;

    [[nodiscard]] virtual u32 ReadViewportTransformState() = 0;

    [[nodiscard]] virtual u32 TextureBoundBuffer() const = 0;

    [[nodiscard]] virtual u32 LocalMemorySize() const = 0;

    [[nodiscard]] virtual u32 SharedMemorySize() const = 0;

    [[nodiscard]] virtual std::array<u32, 3> WorkgroupSize() const = 0;

    [[nodiscard]] virtual bool HasHLEMacroState() const = 0;

    [[nodiscard]] virtual bool HasNativeInstructions() const { return false; }

    [[nodiscard]] virtual std::optional<ReplaceConstant> GetReplaceConstBuffer(u32 bank,
                                                                               u32 offset) = 0;

    virtual void Dump(u64 pipeline_hash, u64 shader_hash) = 0;

    [[nodiscard]] const ProgramHeader& SPH() const noexcept {
        return sph;
    }

    [[nodiscard]] const std::array<u32, 8>& GpPassthroughMask() const noexcept {
        return gp_passthrough_mask;
    }

    [[nodiscard]] Stage ShaderStage() const noexcept {
        return stage;
    }

    [[nodiscard]] u32 StartAddress() const noexcept {
        return start_address;
    }

    [[nodiscard]] bool IsProprietaryDriver() const noexcept {
        return is_proprietary_driver;
    }

    /// Task and mesh programs: SET_MESH_SHADER_A, SET_MESH_SHADER_B and SET_MESH_INIT_SHADER.
    [[nodiscard]] const std::array<u32, 3>& MeshRegisters() const noexcept {
        return mesh_registers;
    }

    /// Mesh programs: the header of the pass-through geometry program bound with them, whose
    /// output map lists the per-primitive outputs.
    [[nodiscard]] const ProgramHeader& MeshPrimitiveHeader() const noexcept {
        return mesh_primitive_header;
    }

protected:
    ProgramHeader sph{};
    std::array<u32, 8> gp_passthrough_mask{};
    std::array<u32, 3> mesh_registers{};
    ProgramHeader mesh_primitive_header{};
    Stage stage{};
    u32 start_address{};
    bool is_proprietary_driver{};
public:
    ::Common::unordered_map<CbufWordKey, u32, CbufWordKeyHash> cbuf_word_cache;
    ::Common::unordered_map<HandleKey,  u32, HandleKeyHash> handle_cache;
    ::Common::unordered_map<HandleKey, TextureType, HandleKeyHash> sampled_types; // !KnowsTextureTypes()
    ::Common::unordered_map<const IR::Inst*, ConstBufferAddr> track_cache;
};

} // namespace Shader
