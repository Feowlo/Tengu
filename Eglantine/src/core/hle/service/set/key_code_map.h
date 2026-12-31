// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <string_view>

#include "common/common_types.h"

namespace Service::Set {

// Which characters the keys of a USB keyboard give in each language's usual layout (nn::kpr::KeyCodeMap): what is printed
// on such keyboards, written here as rows of characters.
//
// The format: 16 words (the kinds of characters, the 16-bit values per key, the number of keys, whether the right Alt gives
// characters), then for each key from USB number 4 on its flags and its characters, two for each kind (alone, with Shift).
using KeyCodeMap = std::array<u8, 0x1000>;

namespace KeyCodes {

constexpr u32 Latin = 0x1, Hiragana = 0x2, Katakana = 0x4, Cyrillic = 0x8, Hangul = 0x10, Zhuyin = 0x20, Cangjie = 0x40,
              RightAlt = 0x1000000, RightAltShift = 0x2000000;

// A key more than the rows have: its number and its characters.
struct Extra {
    u32 key;
    std::u16string_view characters;
};

// A row has the letters A to Z of a US keyboard, its digits 1 to 0, its keys - = [ ] \ (twice: the one beside Enter) ; ' `
// , . / and the one beside the left Shift. A space: the key gives nothing.
constexpr std::size_t RowKeys = 26 + 10 + 12 + 1;

struct Layout {
    u32 kinds;
    std::size_t levels;
    std::array<std::u16string_view, 6> rows;
    // What Caps Lock acts on, a place each: 1 the first two characters, 2 the right Alt's, 3 both, B the first two and the
    // Cyrillic ones, C only those, 0 nothing, - there is no such key.
    std::string_view caps;
    char16_t decimal = u'.'; // of the number pad
    u32 keys = 100;
    std::array<Extra, 4> extra{};
};

constexpr KeyCodeMap Make(const Layout& layout) {
    KeyCodeMap map{};
    const auto word = [&map](std::size_t at, u32 value) {
        for (std::size_t i = 0; i < 4; ++i) {
            map[at + i] = static_cast<u8>(value >> (8 * i));
        }
    };
    // value 0: the key's flags; from 1 on: its characters.
    const auto put = [&](u32 key, std::size_t value, u32 what) {
        const std::size_t at = 64 + ((key - 4) * (layout.levels + 1) + value) * 2;
        map[at] = static_cast<u8>(what);
        map[at + 1] = static_cast<u8>(what >> 8);
    };
    const auto everywhere = [&](u32 key, char16_t character) {
        put(key, 0, 0x1000);
        for (std::size_t level = 0; level < layout.levels; ++level) {
            put(key, level + 1, character);
        }
    };
    word(0, layout.kinds);
    word(4, static_cast<u32>(layout.levels) + 1);
    word(8, layout.keys);
    word(12, (layout.kinds & RightAlt) != 0 ? 3 : 0);

    for (std::size_t place = 0; place < RowKeys; ++place) {
        const char caps = layout.caps[place];
        if (caps == '-') {
            continue;
        }
        const u32 key = static_cast<u32>(place < 36 ? 0x04 + place : place < 48 ? 0x2D + place - 36 : 0x64);
        put(key, 0, 0x1000 | (caps == 'B' ? 0x11 : caps == 'C' ? 0x10 : static_cast<u32>(caps - '0')));
        for (std::size_t level = 0; level < layout.levels; ++level) {
            const char16_t character = layout.rows[level][place];
            put(key, level + 1, character == u' ' ? 0 : character);
        }
    }
    // The space bar and the number pad, whose digits come with Num Lock, as if with Shift.
    everywhere(0x2C, u' ');
    constexpr std::u16string_view signs = u"/*-+", digits = u"1234567890";
    for (u32 i = 0; i < signs.size(); ++i) {
        everywhere(0x54 + i, signs[i]);
    }
    everywhere(0x67, u'=');
    for (u32 i = 0; i <= digits.size(); ++i) {
        put(0x59 + i, 0, 0x20FF);
        for (std::size_t level = 0; level + 1 < layout.levels; level += 2) {
            put(0x59 + i, level + 1, i == 4 ? u' ' : 0);
            put(0x59 + i, level + 2, i < digits.size() ? digits[i] : layout.decimal);
        }
    }
    for (const Extra& extra : layout.extra) {
        if (extra.key == 0) {
            continue;
        }
        put(extra.key, 0, 0x1000);
        for (std::size_t level = 0; level < extra.characters.size(); ++level) {
            put(extra.key, level + 1, extra.characters[level]);
        }
    }
    return map;
}

} // namespace KeyCodes

// Bopomofo, then Cangjie
inline constexpr KeyCodeMap KeyCodeMapChineseTraditional = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::Zhuyin | KeyCodes::Cangjie,
    .levels = 6,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890-=[]\\\\;'`,./\\",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()_+{}||:\"~<>?|",
             u"ㄇㄖㄏㄎㄍㄑㄕㄘㄛㄨㄜㄠㄩㄙㄟㄣㄆㄐㄋㄔㄧㄒㄊㄌㄗㄈㄅㄉˇˋㄓˊ˙ㄚㄞㄢㄦ=[]\\\\ㄤ'`ㄝㄡㄥ\\",
             u"                                     +{}|| \"~   |",
             u"日月金木水火土竹戈十大中一弓人心手口尸廿山女田難卜Z1234567890-=[]\\\\;'`,./\\",
             u"                          !@#$%^&*()_+{}||:\"~<>?|"},
    .caps = "1111111111111111111111111100000000000000000000000",
});

inline constexpr KeyCodeMap KeyCodeMapChineseSimplified = KeyCodes::Make({
    .kinds = KeyCodes::Latin,
    .levels = 2,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890-=[]\\\\;'`,./ ",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()_+{}||:\"~<>? "},
    .caps = "1111111111111111111111111100000000000000000000000",
});

// Dubeolsik
inline constexpr KeyCodeMap KeyCodeMapKorean = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::Hangul,
    .levels = 4,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890-=[]\\\\;'`,./\\",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()_+{}||:\"~<>?|",
             u"ㅁㅠㅊㅇㄷㄹㅎㅗㅑㅓㅏㅣㅡㅜㅐㅔㅂㄱㄴㅅㅕㅍㅈㅌㅛㅋ1234567890-=[]\\\\;'`,./\\",
             u"ㅁㅠㅊㅇㄸㄹㅎㅗㅑㅓㅏㅣㅡㅜㅒㅖㅃㄲㄴㅆㅕㅍㅉㅌㅛㅋ!@#$%^&*()_+{}||:\"~<>?|"},
    .caps = "1111111111111111111111111100000000000000000000000",
});

inline constexpr KeyCodeMap KeyCodeMapRussian = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::Cyrillic,
    .levels = 4,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890-=[]\\\\;'`,./\\",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()_+{}||:\"~<>?|",
             u"фисвуапршолдьтщзйкыегмцчня1234567890-=хъ\\\\жэёбю.\\",
             u"ФИСВУАПРШОЛДЬТЩЗЙКЫЕГМЦЧНЯ!\"№;%:?*()_+ХЪ//ЖЭЁБЮ,|"},
    .caps = "BBBBBBBBBBBBBBBBBBBBBBBBBB000000000000CC00CCCCC00",
    .decimal = u',',
});

inline constexpr KeyCodeMap KeyCodeMapPortuguese = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt,
    .levels = 3,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890'«+\u0301\u0303\u0303çº\\,.-<",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!\"#$%&/()=?»*\u0300\u0302\u0302Çª|;:_>",
             u"    €                      @£§  {[]}  \u0308          "},
    .caps = "1111111111111111111111111100000000000000001000000",
});

inline constexpr KeyCodeMap KeyCodeMapItalian = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt | KeyCodes::RightAltShift,
    .levels = 4,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890'ìè+ùùòà\\,.-<",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!\"£$%&/()=?^é*§§ç°|;:_>",
             u"    €                         €      ~[]``@#     ",
             u"                                      {}         "},
    .caps = "1111111111111111111111111100000000000000000000000",
    .decimal = u',',
});

inline constexpr KeyCodeMap KeyCodeMapGerman = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt,
    .levels = 3,
    .rows = {u"abcdefghijklmnopqrstuvwxzy1234567890ß\u0301ü+##öä\u0302,.-<",
             u"ABCDEFGHIJKLMNOPQRSTUVWXZY!\"§$%&/()=?\u0300Ü*''ÖÄ°;:_>",
             u"    €       µ   @          ²³   {[]}\\  ~        |"},
    .caps = "1111111111111111111111111111111111111011111101100",
    .decimal = u',',
});

inline constexpr KeyCodeMap KeyCodeMapSpanishLatin = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt,
    .levels = 3,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890'¿\u0301+}}ñ{|,.-<",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!\"#$%&/()=?¡\u0308*]]Ñ[°;:_>",
             u"                @                   \\  ~\u0300\u0300 \u0302¬    "},
    .caps = "1111111111111111111111111100000000000000001000000",
});

inline constexpr KeyCodeMap KeyCodeMapSpanish = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt,
    .levels = 3,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890'¡\u0300+ççñ\u0301º,.-<",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!\"·$%&/()=?¿\u0302*ÇÇÑ\u0308ª;:_>",
             u"    €                     |@#\u0303€¬      []}} {\\    "},
    .caps = "1111111111111111111111111100000000000000111000000",
});

inline constexpr KeyCodeMap KeyCodeMapFrenchCa = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt,
    .levels = 3,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890-=\u0302\u0327<<;\u0300#,.é«",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!\"/$%?&*()_+\u0302\u0308>>:\u0300|'.É»",
             u"            µ §¶          ±@£¢¤¬¦²³¼½¾[]}}~{\\¯-\u0301°"},
    .caps = "1111111111111111111111111100000000000000000000010",
});

inline constexpr KeyCodeMap KeyCodeMapFrench = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt,
    .levels = 3,
    .rows = {u"qbcdefghijkl,noparstuvzxyw&é\"'(-è_çà)=\u0302$**mù²;:!<",
             u"QBCDEFGHIJKL?NOPARSTUVZXYW1234567890°+\u0308£µµM% ./§>",
             u"    €                      \u0303#{[|\u0300\\^@]} ¤         "},
    .caps = "1111111111111111111111111111111111111111111101110",
});

inline constexpr KeyCodeMap KeyCodeMapEnglishUk = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt | KeyCodes::RightAltShift,
    .levels = 4,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890-=[]##;'`,./\\",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!\"£$%^&*()_+{}~~:@¬<>?|",
             u"á   é   í     ó     ú        €              ¦    ",
             u"Á   É   Í     Ó     Ú                            "},
    .caps = "3111311131111131111131111100000000000000000000000",
});

inline constexpr KeyCodeMap KeyCodeMapEnglishUsInternational = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::RightAlt | KeyCodes::RightAltShift,
    .levels = 4,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890-=[]\\\\;\u030D\u0300,./\\",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%\u0302&*()_+{}||:\u030E\u0303<>?|",
             u"á ©ðé   í  øµñóöä®ßþú å üæ¡²³¤€¼½¾‘’¥×«»¬¬¶´ ç ¿ ",
             u"Á ¢ÐÉ   Í  Ø ÑÓÖÄ §ÞÚ Å ÜÆ¹  £       ÷  ¦¦°¨ Ç   "},
    .caps = "3113311131131333311331313300000000000000000002000",
});

// JIS: Hiragana, then Katakana
inline constexpr KeyCodeMap KeyCodeMapJapanese = KeyCodes::Make({
    .kinds = KeyCodes::Latin | KeyCodes::Hiragana | KeyCodes::Katakana,
    .levels = 6,
    .rows = {u"abcdefghijklmnopqrstuvwxyz1234567890-^@[]];: ,./ ",
             u"ABCDEFGHIJKLMNOPQRSTUVWXYZ!\"#$%&'() =~`{}}+* <>? ",
             u"ちこそしいはきくにまのりもみらせたすとかなひてさんつぬふあうえおやゆよわほへ\uFF9E\uFF9Fむむれけ ねるめ ",
             u"ちこそしぃはきくにまのりもみらせたすとかなひてさんっぬふぁぅぇぉゃゅょをほへ\uFF9E\uFF62\uFF63\uFF63れけ \uFF64\uFF61\uFF65 ",
             u"チコソシイハキクニマノリモミラセタストカナヒテサンツヌフアウエオヤユヨワホヘ\uFF9E\uFF9Fムムレケ ネルメ ",
             u"チコソシィハキクニマノリモミラセタストカナヒテサンッヌファゥェォャュョヲホヘ\uFF9E\uFF62\uFF63\uFF63レケ \uFF64\uFF61\uFF65 "},
    .caps = "11111111111111111111111111000000000000000000-0000",
    .keys = 136,
    .extra = {{{0x85, {}}, {0x86, {}}, {0x87, u"\\_ろろロロ"}, {0x89, u"\\|\uFF70\uFF70\uFF70\uFF70"}}},
});

} // namespace Service::Set
