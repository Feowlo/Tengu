#!/usr/bin/env python3
# EglantinePS5 - Bake the loading screen's lettering.
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes the lettering of the loading screen (loading_scene.glsl) in Montserrat Medium:

- headless/loading_glyphs.h: kLoadingWords, the data the shader reads at run time. Both graphics
  paths hand it to the shader once (graphics.cpp: an integer texture in the OpenGL window;
  window_adapt_pass.cpp: a storage buffer in the Vulkan window pass). It holds the lines of text,
  each glyph's place in the atlas, and the atlas: one 8-bit signed distance field per glyph, CAP
  texels to a capital, packed tightly.
- headless/loading_text.glsl: only the scalar constants the shader needs to find its way in those
  words (where each part starts, the line numbers by name). No tables: a console's shader compiler
  takes about a millisecond for every constant word, so the glyphs were kept tiny (12 texels to a
  capital, 4 bits) while they lived in the shader; out of it they can be sharp at 4K and cost the
  compiler nothing.

Only the letters the lines use, the digits and the comma of the figures are baked. The digits are
tabular (one advance, each centred in it), so a count that changes does not shift the line; the dot
between a line's parts, the dash of an error code and the buttons' symbols are drawn by the shader.

The words (32 bits each, kLoadingWordsRow to a row of the OpenGL texture, padded to whole rows):
  kLineAt + line:   first glyph of the line in the text | glyph count << 16
  kTextAt + i:      one per glyph of the lines: glyph index (255: a space) | advance << 8, the
                    advance in 1/256 texels
  kGlyphAt + 2 * g: the glyph's box in the atlas: x | y << 16 (texels, rows from the top),
                    then w | h << 8 | (left + 128) << 16 | (bottom + 128) << 24: its size, and where
                    its left and bottom edges lie from the pen on the baseline (texels, up positive)
  kAtlasAt + ...:   the atlas, kAtlasWidth texels to a row, four to a word (lowest byte first):
                    127.5 on the outline, 255 SPREAD texels inside, 0 SPREAD texels outside.

Needs Python with numpy, scipy and Pillow. Run it again after changing the lines or the font:
    python3 tools/launcher/bake-loading-text.py
"""

from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy.ndimage import distance_transform_edt

ROOT = Path(__file__).resolve().parents[2]
# The app's name has one place, the short one here.
APP_NAME = (ROOT / "headless/app_name.h").read_text(encoding="utf-8").split('#define EDEN_APP_SHORT_NAME "')[1].split('"')[0]
FONT = ROOT / "third_party/fonts/Montserrat-Medium.ttf"
GLSL = ROOT / "headless/loading_text.glsl"
HEADER = ROOT / "headless/loading_glyphs.h"

# The lines the screen shows, named for the shader (loading_scene.glsl), in sentence case as the
# console's own screens write. The four steps of a start (hud.h, Loading::Step) are lines 1 to 4,
# so line number `step` is the step's name; the shader puts the figures (counts, seconds) after the
# detail lines itself.
LINES = [
    ("Brand", APP_NAME),
    ("StepGame", "Reading game data"),
    ("StepGraphics", "Starting graphics"),
    ("StepShaders", "Preparing shaders"),
    ("StepStarting", "Starting the game"),
    ("Slow", "This can take a minute"),
    # What each step is doing right now, under the bar: then " · 12 s".
    ("DoingGame", "Loading code and files"),
    ("DoingGraphics", "Setting up the renderer"),
    ("DoingCache", "Reading the shader cache"),   # step 3 before the shaders are counted
    ("DoingStarting", "Running the game to its first picture"),
    # Any step, while the game waits for a large file of it: "Preparing a large file · 37% · 12 s".
    ("DoingPrepare", "Preparing a large file"),
    ("Percent", "%"),
    # Step 3 once counted: "1,204 of 3,018 shaders · 9 s".
    ("Of", "of"),
    ("Shaders", "shaders"),
    ("Seconds", "s"),
    # The small list of the steps above the step's name: done, the current one, the next ones.
    ("ListGame", "Game data"),
    ("ListGraphics", "Graphics"),
    ("ListShaders", "Shaders"),
    ("ListStarting", "Starting"),
    # A start that failed or seems stuck (headless/boot_monitor.h), in place of the steps: what
    # happened, with why after it in smaller type ("The game couldn't start" "because it ran out
    # of memory", "The game seems stuck" " - no progress for 95 s"), "Error code 2001-0103" under
    # it (the dash drawn), then one quiet row of hints as the console's own screens give them: a
    # DualSense button's drawn symbol and a word or two for what it does.
    ("FailTitle", "The game couldn't start"),
    ("StuckTitle", "The game seems stuck"),
    ("ReasonBreak", "because it stopped with an error"),
    ("ReasonMemory", "because it ran out of memory"),
    ("ReasonExit", "because it closed while starting"),
    ("ReasonFatal", "because it reported a fatal error"),
    ("ReasonCrash", "because its code crashed"),
    ("ErrorCode", "Error code"),
    ("NoProgress", "no progress for"),
    ("HintLibrary", "Library"),
    ("HintHome", "Home"),
    ("HintPs5Home", "PS5 Home"),
    ("HintTryAgain", "Try again"),
    ("HintStay", "Stay"),
    ("HintKeepWaiting", "Keep waiting"),
    # A game being closed (hud.h, Loading::Step::closing), from the press until the launcher: in the
    # step name's place, with a turning mark the shader draws beside it.
    ("ClosingTitle", "Closing the game"),
    # A game that asks for more controllers than there are (headless/pad_screen.h), over the game:
    # "This game needs 4 controllers", "Connected: 1 of 4", how to add one, then the hints.
    ("PadsNeeds", "This game needs"),
    ("PadsControllers", "controllers"),
    ("PadsConnected", "Connected:"),
    ("PadsHow", "Press the PS button on another controller and choose a user for it."),
    ("PadsUser", "Every controller needs a user of its own."),
    ("PadsEnough", "All controllers are connected."),
    ("HintContinue", "Continue"),
    ("HintBack", "Go back"),
]
assert [name for name, _ in LINES[1:5]] == ["StepGame", "StepGraphics", "StepShaders", "StepStarting"]
TEXTS = [text for _, text in LINES]
DIGITS = "0123456789"
# Only the glyphs the lines use, and the digits and comma of the figures.
GLYPHS = "".join(sorted(set("".join(TEXTS) + DIGITS + ",") - {" "}))
CAP = 48                  # texels to a capital's height
SPREAD = 8.0              # texels of distance stored each side of the outline
PAD = 9                   # texels around a glyph's ink in its box (more than SPREAD: the box's edge reads as outside)
SCALE = 8                 # a glyph is drawn this much larger, then measured
SPACE = 0.30 / 0.70       # a space's advance, in capitals (as the shader had it)
ATLAS_WIDTH = 512         # texels; a multiple of 4
ROW = 1024                # words to a row of the OpenGL texture


def glyph_field(font, letter, shift):
    """The glyph's distance field and its box: (field, left, bottom), left and bottom in texels
    from the pen on the baseline, the field's rows top first. `shift` moves it right (texels)."""
    size = 4 * CAP + 2 * PAD
    origin = np.array([2 * PAD, 2 * CAP + PAD])  # the pen in texels (x, y down), whole texels
    image = Image.new("L", (size * SCALE, size * SCALE))
    ImageDraw.Draw(image).text(((origin[0] + shift) * SCALE, origin[1] * SCALE), letter, font=font, fill=255,
                               anchor="ls")
    mask = np.asarray(image) >= 128
    rows, cols = np.nonzero(mask)
    assert rows.size and rows.min() >= SCALE and cols.min() >= SCALE and rows.max() < mask.shape[0] - SCALE and \
        cols.max() < mask.shape[1] - SCALE, f"{letter!r} needs a larger canvas"
    # The box: the ink's texels and PAD more each side.
    x0, x1 = cols.min() // SCALE - PAD, cols.max() // SCALE + 1 + PAD
    y0, y1 = rows.min() // SCALE - PAD, rows.max() // SCALE + 1 + PAD
    x0, y0 = max(x0, 0), max(y0, 0)
    region = mask[y0 * SCALE:y1 * SCALE, x0 * SCALE:x1 * SCALE]
    # Signed distance to the outline at each fine pixel (half a pixel either side of the edge),
    # then at the texels' centres: the mean of the four fine pixels around each.
    inside = distance_transform_edt(region) - 0.5
    outside = distance_transform_edt(~region) - 0.5
    fine = np.where(region, inside, -outside) / SCALE
    h, w = y1 - y0, x1 - x0
    c = SCALE // 2
    field = 0.25 * (fine[c - 1::SCALE, c - 1::SCALE][:h, :w] + fine[c - 1::SCALE, c::SCALE][:h, :w] +
                    fine[c::SCALE, c - 1::SCALE][:h, :w] + fine[c::SCALE, c::SCALE][:h, :w])
    return field, x0 - origin[0], origin[1] - y1


def pack(sizes):
    """Shelf packing, tallest first: each box's (x, y) in an ATLAS_WIDTH-wide atlas, and its height."""
    order = sorted(range(len(sizes)), key=lambda i: (-sizes[i][1], -sizes[i][0]))
    places = [None] * len(sizes)
    x = y = shelf = 0
    for i in order:
        w, h = sizes[i]
        if x + w > ATLAS_WIDTH:
            x, y, shelf = 0, y + shelf, 0
        places[i] = (x, y)
        x += w
        shelf = max(shelf, h)
    return places, y + shelf


def main():
    font = ImageFont.truetype(str(FONT), round(CAP * SCALE / 0.70))  # Montserrat capitals are 0.70 em
    tabular = max(font.getlength(digit) for digit in DIGITS) / SCALE
    fields, boxes, advances = [], [], []
    for letter in GLYPHS:
        advance = font.getlength(letter) / SCALE
        shift = (tabular - advance) / 2 if letter in DIGITS else 0.0
        field, left, bottom = glyph_field(font, letter, shift)
        fields.append(np.clip(np.round(127.5 + field / SPREAD * 127.5), 0, 255).astype(np.uint8))
        boxes.append((left, bottom))
        advances.append(tabular if letter in DIGITS else advance)
    places, height = pack([(f.shape[1], f.shape[0]) for f in fields])
    atlas = np.zeros((height, ATLAS_WIDTH), np.uint8)
    for field, (x, y) in zip(fields, places):
        atlas[y:y + field.shape[0], x:x + field.shape[1]] = field

    def fixed(value):
        return int(round(value * 256))

    line_words, text_words = [], []
    for line in TEXTS:
        line_words.append(len(text_words) | len(line) << 16)
        for letter in line:
            if letter == " ":
                text_words.append(255 | fixed(SPACE * CAP) << 8)
            else:
                glyph = GLYPHS.index(letter)
                text_words.append(glyph | fixed(advances[glyph]) << 8)
    glyph_words = []
    for field, (x, y), (left, bottom) in zip(fields, places, boxes):
        h, w = field.shape
        assert w < 256 and h < 256 and -128 <= left < 128 and -128 <= bottom < 128
        glyph_words += [x | y << 16, w | h << 8 | (left + 128) << 16 | (bottom + 128) << 24]
    atlas_words = atlas.reshape(-1).view("<u4")
    parts = [("Line", line_words), ("Text", text_words), ("Glyph", glyph_words), ("Atlas", list(atlas_words))]
    words, starts = [], {}
    for name, part in parts:
        starts[name] = len(words)
        words += [int(word) for word in part]
    words += [0] * (-len(words) % ROW)

    glsl = [
        "// Generated by tools/launcher/bake-loading-text.py from Montserrat Medium (SIL Open Font",
        "// License 1.1). Do not edit: change the script and run it again.",
        "// The lettering itself is not here: the shader reads it from kLoadingWords (loading_glyphs.h)",
        "// through loading_word(), which each graphics path defines (the words' layout: the script).",
        f"const float kGlyphCap = {CAP:.1f};      // texels to a capital",
        f"const float kGlyphSpread = {SPREAD:.1f};   // texels of distance each side of the outline",
        f"const float kSpaceAdvance = {SPACE * CAP:.4f}; // texels",
        f"const int kAtlasWidth = {ATLAS_WIDTH};",
        f"const int kLineAt = {starts['Line']};",
        f"const int kTextAt = {starts['Text']};",
        f"const int kGlyphAt = {starts['Glyph']};",
        f"const int kAtlasAt = {starts['Atlas']};",
        "// The figures' glyphs: kDigit + 0 to 9 (in order), and the comma between thousands; the digits'",
        "// one advance and the comma's, in texels.",
        f"const int kDigit = {GLYPHS.index('0')};",
        f"const int kComma = {GLYPHS.index(',')};",
        f"const float kDigitAdvance = {fixed(advances[GLYPHS.index('0')]) / 256:.8f};",
        f"const float kCommaAdvance = {fixed(advances[GLYPHS.index(',')]) / 256:.8f};",
        "// The lines, by number.",
        *[f"const int kLine{name} = {index};" for index, (name, _) in enumerate(LINES)],
    ]
    GLSL.write_text("\n".join(glsl) + "\n", encoding="utf-8", newline="\n")

    header = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "// Generated by tools/launcher/bake-loading-text.py from Montserrat Medium (SIL Open Font",
        "// License 1.1). Do not edit: change the script and run it again.",
        "// The loading screen's lettering (loading_scene.glsl reads it through loading_word()): its lines,",
        f"// the glyphs' boxes and a {ATLAS_WIDTH}x{height} atlas of 8-bit distance fields, {len(GLYPHS)} glyphs at {CAP}",
        "// texels to a capital. The OpenGL window loads it as a texture kLoadingWordsRow words wide, the",
        "// Vulkan window pass as a storage buffer.",
        "#pragma once",
        "#include <cstdint>",
        "",
        "namespace Eden {",
        f"inline constexpr int kLoadingWordsRow = {ROW};",
        f"alignas(16) inline constexpr std::uint32_t kLoadingWords[{len(words)}] = {{",
    ]
    for start in range(0, len(words), 12):
        header.append("    " + ",".join(f"0x{word:x}" for word in words[start:start + 12]) + ",")
    header += ["};", "} // namespace Eden"]
    HEADER.write_text("\n".join(header) + "\n", encoding="utf-8", newline="\n")
    print(f"{HEADER.name}: {len(GLYPHS)} glyphs, atlas {ATLAS_WIDTH}x{height}, {len(words)} words "
          f"({len(words) * 4 // 1024} KiB); {GLSL.name}: {len(LINES)} lines")


if __name__ == "__main__":
    main()
