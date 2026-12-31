// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <vector>

namespace Shader::Backend::SPIRV {

/// What CompactSpirv did to a module (words before and after; zero after: the module was left as it is)
struct CompactStats {
    uint32_t words_before{};
    uint32_t words_after{};
    uint32_t merged{};     ///< instructions whose value an earlier one had
    uint32_t simplified{}; ///< instructions whose value is an operand, a constant or a shorter instruction
    uint32_t dead{};       ///< instructions without a use
    uint32_t blocks{};     ///< blocks joined to the one before them
};

/// EglantinePS5: makes a module smaller without changing any result, so that the driver, whose time
/// grows with the instructions it is given, compiles it faster.
///
/// - A pure instruction, or a load from memory nothing can write while the program runs (constant
///   buffers, inputs, push constants, handles), whose value an instruction dominating it has already
///   is replaced by that value.
/// - Integer identities, constants, and composites taken apart as they were made.
/// - What the game's compiler writes out for want of an instruction becomes one: a product of 32
///   bits from those of halves, a division by a float's inverse, the bits of all lanes put together
///   from 32 broadcasts.
/// - Values nobody uses go, and a block only one jump leads to joins the block of that jump.
///
/// Never touched: loads from storage, shared, private, function and output memory, stores, atomics,
/// barriers, image and subgroup operations, derivatives, and anything decorated otherwise than with
/// NoContraction, which has to agree. No instruction moves. Floating-point values are only merged,
/// never computed (those of a division go with it). The driver merges the same values itself, so
/// what lives across a program does not grow. One walk over the words, two small ones for control
/// flow and uses: time is linear.
///
/// A module with an instruction this does not know in a function is left as it is.
///
/// narrow_subgroups: a compute program whose subgroups have at most 32 lanes; a value put together
/// from all of them one by one becomes a subgroup reduction.
CompactStats CompactSpirv(std::vector<uint32_t>& code, bool narrow_subgroups);

} // namespace Shader::Backend::SPIRV
