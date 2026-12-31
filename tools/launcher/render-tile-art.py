#!/usr/bin/env python3
# EglantinePS5 - The PS5 home screen's pictures (sce_sys) from the app's photograph.
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes sce_sys/pic0.dds (3840x2160, the background
behind the tile when it is chosen: the left kept darker for the console's own text) and
sce_sys/pic1.dds (3840x2160, shown while the app starts), all from the tree house,
sce_sys/art/tree-house.jpg (art_source.py; credits in sce_sys/art/CREDITS.md). The DDS files are
BC7 with one mip level, as the console takes them (bc7.py). These are the package's; the app puts
the chosen background's in the console's own copies (headless/home_art.h).

Needs Python with Pillow and numpy; about a minute.
"""

import numpy as np

import art_source
import bc7

SCE_SYS = art_source.ROOT / "sce_sys"


def main():
    picture = art_source.cover("tree-house", 3840, 2160)
    for name, image in (("pic0.dds", art_source.darken_left(picture, 0.45)), ("pic1.dds", picture)):
        bc7.write_dds(SCE_SYS / name, np.asarray(image.convert("RGBA")))
        print(f"{name}: 3840x2160 BC7")


if __name__ == "__main__":
    main()
