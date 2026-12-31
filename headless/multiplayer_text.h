// SPDX-License-Identifier: GPL-3.0-or-later
// Names and texts that strangers in a room chose, before they are shown: short, on one line, and without the invisible
// characters that turn the writing round or have no width (a long run of those would keep the text's measuring busy).
#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace Eden::Multiplayer {
inline std::string ShownText(std::string_view text, std::size_t most = 96) {
    std::string out;
    for (std::size_t i = 0; i < text.size();) {
        const auto byte = [&](std::size_t k) { return static_cast<unsigned char>(text[i + k]); };
        const unsigned char lead = byte(0);
        const std::size_t length = lead < 0x80 ? 1 : lead >= 0xC2 && lead <= 0xDF ? 2 : lead >= 0xE0 && lead <= 0xEF ? 3 : lead >= 0xF0 && lead <= 0xF4 ? 4 : 0;
        bool whole = length != 0 && length <= text.size() - i;
        char32_t letter = length <= 1 ? lead : lead & (0x7F >> length);
        for (std::size_t k = 1; whole && k < length; ++k) whole = (byte(k) & 0xC0) == 0x80, letter = letter << 6 | (byte(k) & 0x3F);
        if (length == 3) whole = whole && letter >= 0x800 && (letter < 0xD800 || letter > 0xDFFF);
        if (length == 4) whole = whole && letter >= 0x10000 && letter <= 0x10FFFF;
        const std::size_t step = whole ? length : 1;
        const bool unseen = letter == 0xAD || letter == 0x34F || letter == 0x61C || letter == 0x180E || (letter >= 0x200B && letter <= 0x200F) ||
                            (letter >= 0x2028 && letter <= 0x202E) || (letter >= 0x2060 && letter <= 0x206F) || (letter >= 0xFE00 && letter <= 0xFE0F) ||
                            letter == 0xFEFF || (letter >= 0xE0000 && letter <= 0xE0FFF) || (letter >= 0x80 && letter < 0xA0);
        if (!whole) letter = '?';
        if (!whole || !unseen) {
            if (out.size() + step > most) break;
            if (!whole) out += '?';
            else if (letter < 32 || letter == 127) out += ' ';
            else out.append(text, i, length);
        }
        i += step;
        if (i > most * 64) break; // (nothing but unseen ones)
    }
    return out;
}
} // namespace Eden::Multiplayer
