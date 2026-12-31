// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Service::Account {

/// (EglantinePS5) The picture of a profile without one of its own, as the 256x256 JPEG that games ask for: the
/// portrait of the character its player chose, else of the default one, <folder>/<character>/profile.jpg. The characters
/// are not under the GPL (art/characters/LICENSE.md), so the picture is a file of the app and not part of the program;
/// without a usable one it is a plain figure drawn here. Each is read once; any thread may ask, and the reference stays
/// valid. `profile`: its ID as the save folders spell it (32 upper case hexadecimal digits, the upper half first).
const std::vector<u8>& DefaultProfileImage(std::string_view profile = {});

/// A picture from elsewhere made into what games take: a 256x256 baseline JPEG of at most 0x20000 bytes. One that is so
/// already stays as it is. False: it is no picture.
bool FitProfileImage(std::vector<u8>& image);

/// The folder of the characters, and which one a profile's player chose (its folder's name; empty: none yet).
using CharacterOfProfile = std::function<std::string(std::string_view profile)>;
void SetCharacters(std::filesystem::path folder, CharacterOfProfile character_of = {});

} // namespace Service::Account
