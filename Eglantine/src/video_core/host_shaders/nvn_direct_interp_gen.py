# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes the two files that have to agree on the interpreter's operations:
vulkan_nvn_direct_interp.comp (the program on the GPU) and spirv_interp_ops.h (the numbers BuildInterp
uses). The operations are chosen by a tree of ifs, not a switch: the driver makes a switch a chain of
one comparison after another. Run it after a change here:
    python nvn_direct_interp_gen.py"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
F = "uintBitsToFloat(%s)"
fa, fb, fc = F % "a", F % "b", F % "c"


def f(x):
    return "r = floatBitsToUint(%s);" % x


def b(x):
    return "r = uint(%s);" % x


# (name, sources, code). r: the result, written to the destination. Neighbours share the tree's branches.
OPS = [
    ("Mov", 1, "r = a;"),
    ("IAdd", 2, "r = a + b;"),
    ("ISub", 2, "r = a - b;"),
    ("IMul", 2, "r = a * b;"),
    ("Shr", 2, "r = a >> (b & 31u);"),
    ("Shl", 2, "r = a << (b & 31u);"),
    ("Sar", 2, "r = uint(int(a) >> int(b & 31u));"),
    ("And", 2, "r = a & b;"),
    ("Or", 2, "r = a | b;"),
    ("Xor", 2, "r = a ^ b;"),
    ("Not", 1, "r = ~a;"),
    ("Neg", 1, "r = 0u - a;"),
    ("LoadSsbo1", 1, "r = ssbo[nonuniformEXT(x)].d[a + imm];"),
    ("LoadSsbo2", 1, "R[dst + 1u] = ssbo[x].d[a * 2u + imm + 1u]; r = ssbo[x].d[a * 2u + imm];"),
    ("LoadSsbo4", 1, "a = a * 4u + imm; R[dst + 1u] = ssbo[x].d[a + 1u]; R[dst + 2u] = ssbo[x].d[a + 2u]; "
                     "R[dst + 3u] = ssbo[x].d[a + 3u]; r = ssbo[x].d[a];"),
    ("LoadUbo1", 1, "r = ubo[x].d[a + imm];"),
    ("LoadUbo2", 1, "R[dst + 1u] = ubo[x].d[a * 2u + imm + 1u]; r = ubo[x].d[a * 2u + imm];"),
    ("LoadUbo4", 1, "a = a * 4u + imm; R[dst + 1u] = ubo[x].d[a + 1u]; R[dst + 2u] = ubo[x].d[a + 2u]; "
                    "R[dst + 3u] = ubo[x].d[a + 3u]; r = ubo[x].d[a];"),
    ("LoadShared1", 1, "r = S[a + imm];"),
    ("LoadShared2", 1, "R[dst + 1u] = S[a * 2u + imm + 1u]; r = S[a * 2u + imm];"),
    ("LoadShared4", 1, "a = a * 4u + imm; R[dst + 1u] = S[a + 1u]; R[dst + 2u] = S[a + 2u]; "
                       "R[dst + 3u] = S[a + 3u]; r = S[a];"),
    ("FAdd", 2, f(fa + " + " + fb)),
    ("FSub", 2, f(fa + " - " + fb)),
    ("FMul", 2, f(fa + " * " + fb)),
    ("FDiv", 2, f(fa + " / " + fb)),
    ("Fma", 3, f("fma(%s, %s, %s)" % (fa, fb, fc))),
    ("FNeg", 1, "r = a ^ 0x80000000u;"),
    ("FAbs", 1, "r = a & 0x7fffffffu;"),
    ("FMin", 2, f("min(%s, %s)" % (fa, fb))),
    ("FMax", 2, f("max(%s, %s)" % (fa, fb))),
    ("RoundEven", 1, f("roundEven(%s)" % fa)),
    ("Trunc", 1, f("trunc(%s)" % fa)),
    ("Floor", 1, f("floor(%s)" % fa)),
    ("Ceil", 1, f("ceil(%s)" % fa)),
    ("Fract", 1, f("fract(%s)" % fa)),
    ("Sin", 1, f("sin(%s)" % fa)),
    ("Cos", 1, f("cos(%s)" % fa)),
    ("Exp2", 1, f("exp2(%s)" % fa)),
    ("Log2", 1, f("log2(%s)" % fa)),
    ("Sqrt", 1, f("sqrt(%s)" % fa)),
    ("InverseSqrt", 1, f("inversesqrt(%s)" % fa)),
    ("FToU", 1, "r = uint(%s);" % fa),
    ("FToS", 1, "r = uint(int(%s));" % fa),
    ("SToF", 1, f("float(int(a))")),
    ("UToF", 1, f("float(a)")),
    ("Select", 3, "r = a != 0u ? b : c;"),
    ("IEqual", 2, b("a == b")),
    ("INotEqual", 2, b("a != b")),
    ("ULess", 2, b("a < b")),
    ("ULessEqual", 2, b("a <= b")),
    ("SLess", 2, b("int(a) < int(b)")),
    ("SLessEqual", 2, b("int(a) <= int(b)")),
    ("IsNan", 1, b("(a & 0x7fffffffu) > 0x7f800000u")),
    ("IsInf", 1, b("(a & 0x7fffffffu) == 0x7f800000u")),
    ("FOrdEqual", 2, b("%s == %s" % (fa, fb))),
    ("FUnordNotEqual", 2, b("%s != %s" % (fa, fb))),
    ("FOrdLess", 2, b("%s < %s" % (fa, fb))),
    ("FOrdLessEqual", 2, b("%s <= %s" % (fa, fb))),
    ("FUnordEqual", 2, b("!(%s < %s || %s > %s)" % (fa, fb, fa, fb))),
    ("FOrdNotEqual", 2, b("%s < %s || %s > %s" % (fa, fb, fa, fb))),
    ("FUnordLess", 2, b("!(%s >= %s)" % (fa, fb))),
    ("FUnordLessEqual", 2, b("!(%s > %s)" % (fa, fb))),
    ("BitFieldS", 3, "r = uint(bitfieldExtract(int(a), int(b), int(c)));"),
    ("BitFieldU", 3, "r = bitfieldExtract(a, int(b), int(c));"),
    ("BitFieldInsert", 4, "r = bitfieldInsert(a, b, int(c), int(rd(w.z >> 16)));"),
    ("BitReverse", 1, "r = bitfieldReverse(a);"),
    ("BitCount", 1, "r = uint(bitCount(a));"),
    ("FindUMsb", 1, "r = uint(findMSB(a));"),
    ("FindSMsb", 1, "r = uint(findMSB(int(a)));"),
    ("FindLsb", 1, "r = uint(findLSB(a));"),
    ("UMin", 2, "r = min(a, b);"),
    ("SMin", 2, "r = uint(min(int(a), int(b)));"),
    ("UMax", 2, "r = max(a, b);"),
    ("SMax", 2, "r = uint(max(int(a), int(b)));"),
    ("UDiv", 2, "r = a / b;"),
    ("UMod", 2, "r = a % b;"),
    ("Carry", 2, "uaddCarry(a, b, r);"),
    ("Borrow", 2, "usubBorrow(a, b, r);"),
    ("UMulHigh", 2, "umulExtended(a, b, r, c);"),
    ("SMulHigh", 2, "int hi, lo; imulExtended(int(a), int(b), hi, lo); r = uint(hi);"),
    ("PackHalf", 2, "r = packHalf2x16(vec2(%s, %s));" % (fa, fb)),
    ("UnpackHalf", 1, "vec2 h = unpackHalf2x16(a); R[dst + 1u] = floatBitsToUint(h.y); r = floatBitsToUint(h.x);"),
    # What writes memory has no result (Branch, Jump, End neither)
    ("StoreSsbo1", 2, "ssbo[x].d[a + imm] = b;"),
    ("StoreSsbo2", 3, "a = a * 2u + imm; ssbo[x].d[a] = b; ssbo[x].d[a + 1u] = c;"),
    ("StoreShared1", 2, "S[a + imm] = b;"),
    ("StoreShared2", 3, "a = a * 2u + imm; S[a] = b; S[a + 1u] = c;"),
    ("Branch", 3, "pc = a != 0u ? b : c; stop = true;"),
    ("Jump", 0, "pc = imm; stop = true;"),
    ("End", 0, "pc = END; stop = true;"),
    ("ControlBarrier", 0, "memoryBarrierBuffer(); memoryBarrierShared(); barrier();"),
    ("MemoryBarrier", 0, "memoryBarrierBuffer(); memoryBarrierShared();"),
    ("LoadLocal", 1, "r = L[min(a + imm, LOCAL_WORDS - 1u)];"),
    ("StoreLocal", 2, "if (a + imm < LOCAL_WORDS) L[a + imm] = b;"),
    ("Ballot", 1, "r = subgroupBallot(a != 0u).x;"),
    ("Shuffle", 2, "r = subgroupShuffle(a, b & 31u);"),
    ("Broadcast", 2, "r = subgroupShuffle(a, subgroupBroadcastFirst(b) & 31u);"),
    ("SubgroupAll", 1, "r = uint(subgroupAll(a != 0u));"),
    ("SubgroupAny", 1, "r = uint(subgroupAny(a != 0u));"),
    ("SubgroupOr", 1, "r = subgroupOr(a);"),
    ("SubgroupAnd", 1, "r = subgroupAnd(a);"),
    ("SubgroupAdd", 1, "r = subgroupAdd(a);"),
]
NO_RESULT = {"StoreSsbo1", "StoreSsbo2", "StoreShared1", "StoreShared2", "Branch", "Jump", "End",
             "ControlBarrier", "MemoryBarrier", "StoreLocal"}
for where, ref in (("Ssbo", "ssbo[x].d[a + imm]"), ("Shared", "S[a + imm]")):
    for name, call in (("IAdd", "atomicAdd(%s, b)"), ("UMin", "atomicMin(%s, b)"), ("UMax", "atomicMax(%s, b)"),
                       ("SMin", None), ("SMax", None), ("And", "atomicAnd(%s, b)"), ("Or", "atomicOr(%s, b)"),
                       ("Xor", "atomicXor(%s, b)"), ("Exchange", "atomicExchange(%s, b)"),
                       ("CompSwap", "atomicCompSwap(%s, c, b)")):
        if call:
            OPS.append(("Atomic%s%s" % (where, name), 3 if name == "CompSwap" else 2, "r = " + call % ref + ";"))
OPS = [(n, s, c.replace("nonuniformEXT(x)", "x")) for n, s, c in OPS]
assert len(OPS) <= 256


def tree(lo, hi, indent):
    pad = "    " * indent
    if hi - lo == 1:
        name, _, code = OPS[lo]
        done = " write = false;" if name in NO_RESULT else ""
        return "%s{ %s%s } // %s\n" % (pad, code, done, name)
    mid = (lo + hi) // 2
    return "%sif (op < %du) {\n%s%s} else {\n%s%s}\n" % (
        pad, mid, tree(lo, mid, indent + 1), pad, tree(mid, hi, indent + 1), pad)


HEAD = open(os.path.join(HERE, "nvn_direct_interp_head.glsl"), encoding="utf-8").read()
with open(os.path.join(HERE, "vulkan_nvn_direct_interp.comp"), "w", encoding="utf-8", newline="\n") as out:
    out.write(HEAD.replace("//@TREE@\n", tree(0, len(OPS), 4)))
with open(os.path.join(HERE, "../../shader_recompiler/backend/spirv/spirv_interp_ops.h"), "w",
          encoding="utf-8", newline="\n") as out:
    out.write("// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project\n"
              "// SPDX-License-Identifier: GPL-3.0-or-later\n\n"
              "// Written by video_core/host_shaders/nvn_direct_interp_gen.py, which says what each does\n\n"
              "#pragma once\n\n#include <cstdint>\n\nnamespace Shader::Backend::SPIRV {\n\n"
              "enum class InterpOp : uint32_t {\n" + "".join("    %s,\n" % o[0] for o in OPS) + "};\n\n"
              "/// Registers each reads (0-3; what a fourth is, its operation takes itself)\n"
              "inline constexpr uint8_t InterpSources[]{" + ", ".join(str(min(o[1], 3)) for o in OPS) +
              "};\n\n} // namespace Shader::Backend::SPIRV\n")
print(len(OPS), "operations")
