// SPDX-License-Identifier: GPL-3.0-or-later
// One file of a game's own data, as the game sees it with its newest update. Only read.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Eden {

// files: the game's own file (.nsp, .xci or .nup) and those with its updates; keys: the folder of the keys. path: such
// as "Data/list.bin". Nothing: it is not there, is larger than `most`, cannot be read, or `stop` said so.
std::optional<std::vector<unsigned char>> ReadGameFile(const std::vector<std::string>& files, std::uint64_t title_id, const std::string& keys,
                                                       const std::string& path, std::size_t most, const std::function<bool()>& stop);

} // namespace Eden
