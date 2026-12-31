#!/usr/bin/env python3
# EglantinePS5 - One picture of a character's trophies for the launcher (pe/ui/achievement_icons.hpp TrophyIcons).
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""trophy-icons.py <icons folder> <family> <character>

<icons folder> holds png/<size>/<family>-<1-bronze|2-silver|3-gold|4-platinum>-<won|open>.png for the sizes below; writes
art/characters/<character>/trophies.png: a band for each size, in it bronze to platinum, each won and then not yet won.
"""

import sys
from pathlib import Path

from PIL import Image

SIZES = (96, 48, 36, 34)
TIERS = ("1-bronze", "2-silver", "3-gold", "4-platinum")


def main():
    icons, family, character = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
    sheet = Image.new("RGBA", (SIZES[0] * 8, sum(SIZES)), (0, 0, 0, 0))
    top = 0
    for size in SIZES:
        for tier, name in enumerate(TIERS):
            for column, state in enumerate(("won", "open")):
                icon = Image.open(icons / "png" / str(size) / f"{family}-{name}-{state}.png").convert("RGBA")
                assert icon.size == (size, size), icon.size
                sheet.paste(icon, ((tier * 2 + column) * size, top))
        top += size
    out = Path(__file__).resolve().parents[2] / "art/characters" / character
    out.mkdir(parents=True, exist_ok=True)
    sheet.save(out / "trophies.png", optimize=True)


if __name__ == "__main__":
    main()
