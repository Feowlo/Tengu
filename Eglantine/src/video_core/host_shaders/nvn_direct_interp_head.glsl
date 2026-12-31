// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Written by nvn_direct_interp_gen.py from nvn_direct_interp_head.glsl: change those, not the .comp.
//
// A compute program run without compiling it: BuildInterp (shader_recompiler/backend/spirv) turns its
// SPIR-V into the list of simple operations this reads, one after the other. Slower on the GPU than the
// program's own pipeline, but there at once; the pipeline takes over when it is made.
//
// A lane has its registers (R) and the operation it is at (pc). Each turn of the outer loop runs the
// lanes that are furthest behind up to their next jump. As the code of every branch lies before the
// place its branches meet again, lanes meet where the program's do: what subgroup operations need.

#version 460
#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_vote : require
#extension GL_KHR_shader_subgroup_arithmetic : require
#extension GL_KHR_shader_subgroup_ballot : require
#extension GL_KHR_shader_subgroup_shuffle : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_spirv_intrinsics : require

spirv_execution_mode(extensions = ["SPV_KHR_float_controls"], capabilities = [4466], 4461, 32);

layout(local_size_x = 64) in;
layout(constant_id = 0) const uint REGISTERS = 256u;
layout(constant_id = 1) const uint LOCAL_WORDS = 1u;
layout(constant_id = 2) const uint SHARED_WORDS = 4096u;

layout(set = 0, binding = 0, scalar) uniform Constants { uint d[16384]; } ubo[8];
layout(set = 0, binding = 1, std430) buffer Storage { uint d[]; } ssbo[20];
layout(set = 0, binding = 2, std430) readonly buffer Words { uint d[]; } words;
layout(set = 0, binding = 2, std430) readonly buffer Code { uvec4 d[]; } code;

shared uint S[SHARED_WORDS];
uint R[REGISTERS];
uint L[LOCAL_WORDS];

const uint END = 0xffffffffu;
uint constants;

// An operand: a register, or from 0x8000 on a constant
uint rd(uint o) {
    if ((o & 0x8000u) != 0u) {
        return words.d[constants + (o & 0x7fffu)];
    }
    return R[o];
}

void main() {
    // Words 0-3: the constants' place, the workgroup's size (10 bits each), registers, unused
    const uvec4 head = code.d[0];
    constants = head.x;
    const uvec3 size = uvec3(head.y & 1023u, head.y >> 10 & 1023u, head.y >> 20);
    const uint at = gl_LocalInvocationID.x;
    const uvec3 local = uvec3(at % size.x, at / size.x % size.y, at / (size.x * size.y));
    // The inputs, always in the first registers (InterpInput)
    R[0] = local.x;
    R[1] = local.y;
    R[2] = local.z;
    R[3] = gl_WorkGroupID.x;
    R[4] = gl_WorkGroupID.y;
    R[5] = gl_WorkGroupID.z;
    R[6] = gl_NumWorkGroups.x;
    R[7] = gl_NumWorkGroups.y;
    R[8] = gl_NumWorkGroups.z;
    R[9] = gl_SubgroupInvocationID;
    uint pc = 1u;
    for (;;) {
        const uint now = subgroupMin(pc);
        if (now == END) {
            break;
        }
        if (pc == now) {
            uint ip = now;
            for (;;) {
                const uvec4 w = code.d[ip];
                ip++;
                // x: operation 8, sources 2, buffer 6, destination 16; y: a, b; z: c, d; w: imm
                const uint op = w.x & 255u;
                const uint sources = w.x >> 8 & 3u;
                const uint x = w.x >> 10 & 63u;
                const uint dst = w.x >> 16;
                const uint imm = w.w;
                uint a = 0u;
                uint b = 0u;
                uint c = 0u;
                if (sources != 0u) {
                    a = rd(w.y & 0xffffu);
                    if (sources != 1u) {
                        b = rd(w.y >> 16);
                        if (sources != 2u) {
                            c = rd(w.z & 0xffffu);
                        }
                    }
                }
                uint r = 0u;
                bool write = true;
                bool stop = false;
//@TREE@
                if (write) {
                    R[dst] = r;
                }
                if (stop) {
                    break;
                }
            }
        }
    }
}
