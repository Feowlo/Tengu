// SPDX-License-Identifier: GPL-3.0-or-later
// The standard headers of third_party/trophynx, before its files are read inside a namespace: their own #includes
// of these then do nothing. TrophyNX's names are global ones (readFile, Rule, Game, crc32str...), so each of its
// files is compiled as `namespace TrophyNx { #include "<file>" }` (headless/CMakeLists.txt, tools/check-achievements.py).
#pragma once
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stddef.h>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
