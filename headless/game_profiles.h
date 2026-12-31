// SPDX-License-Identifier: GPL-3.0-or-later
// What differs for a named title (CONTRIBUTING.md, rule 3): the only file that tests a title ID for the code that asks.
// Plain functions of the base program ID, no state, no includes of the emulator's: the core includes it too.
#pragma once
#include <cstdint>

namespace Eden::GameProfiles {

// Storage reads that must not come back faster than the game card gives them
// (core/hle/service/filesystem/fsp/fs_read_throttle.h). Eden holds every first-generation title's reads back since cbd4cf2d8c,
// for this one alone: a football game, whose opening goes wrong otherwise.
constexpr bool NeedsCardSpeedReads(std::uint64_t base_program_id) {
    return base_program_id == 0x010019401051C000ULL;
}

} // namespace Eden::GameProfiles
