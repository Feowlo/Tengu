// Tengu - The PS5's own interface sounds, read from the player's console while the app runs.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// None of them is in the app or written anywhere by it: the console keeps them in one of its files (page_protocol.h
// PAGE_SOUNDS), as "VAGp" records one after another: a 48 byte head (big endian: version, size, rate; the channels; a name
// of at most 16 letters), then blocks of 16 bytes, those of two channels taking turns.

#pragma once

#include "pe/audio/mixer.hpp"

#include <string_view>
#include <vector>

namespace pe::audio
{

// The record of that name (the first one) in `data`, decoded to interleaved stereo at kSampleRate; empty without it, or
// when it is cut off or not what this reads.
std::vector<float> console_sound(std::string_view data, std::string_view name);

} // namespace pe::audio
