#!/usr/bin/env python3
# EglantinePS5 - The app's pictures, cropped and scaled from David Revoy's paintings.
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""The app's pictures are four paintings by David Revoy (https://www.davidrevoy.com), under CC BY
4.0; "AI derivation prohibited" (sce_sys/art/CREDITS.md has each title and page). Nothing here does
more than crop, scale and darken them: no upscaling or other AI tool may touch them.

    cover(name, width, height)   the painting filling the shape, cut around its focus
    icon(size, name)             a square of it: the home screen tile, the header

The sources are sce_sys/art/<name>.jpg, as downloaded from the pages. Only the tree house's is
kept in the repository (the package's own home screen pictures are made from it); the others are
fetched again from their pages when their pictures are to be made anew.
"""

from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ROOT / "sce_sys/art"
# The app backgrounds (pe/ui/tokens.hpp kBackgrounds), and where each is cut around: fractions of
# the painting.
BACKGROUNDS = {
    "tree-house": (0.50, 0.50),
    "village-in-the-air": (0.50, 0.50),
    "low-tide-island": (0.55, 0.50),
    "fantasy-landscape": (0.50, 0.50),
}
# Each picture's icon square: its centre (fractions of the painting) and its side (a fraction of
# the painting's height). The tree house's is its door and trunk, which read at a tile's size.
ICONS = {
    "tree-house": (0.605, 0.585, 0.64),
    "village-in-the-air": (0.62, 0.38, 0.70),
    "low-tide-island": (0.56, 0.37, 0.58),
    "fantasy-landscape": (0.22, 0.55, 0.68),
}


def source(name):
    return SOURCES / f"{name}.jpg"


def cover(name, width, height):
    """The painting cut to the shape of width x height around its focus, and scaled to it."""
    image = Image.open(source(name)).convert("RGB")
    focus = BACKGROUNDS[name]
    w = min(image.width, image.height * width / height)
    h = w * height / width
    x = min(max(focus[0] * image.width - w / 2, 0.0), image.width - w)
    y = min(max(focus[1] * image.height - h / 2, 0.0), image.height - h)
    return image.resize((width, height), Image.Resampling.LANCZOS, box=(x, y, x + w, y + h))


def darken_left(image, amount):
    """A dark ramp over the left part, where a screen's text stands."""
    a = np.asarray(image).astype(np.float32)
    x = np.arange(image.width, dtype=np.float32) / image.width
    ramp = (np.clip(1.0 - x / 0.62, 0.0, 1.0) ** 1.4 * amount)[None, :, None]
    graphite = np.array([14, 16, 19], np.float32)
    a = a * (1.0 - ramp) + graphite * ramp
    return Image.fromarray(np.clip(a + 0.5, 0, 255).astype(np.uint8))


def icon(size, name="tree-house"):
    """A part of the painting filling a square: the home screen tile, the header."""
    image = Image.open(source(name)).convert("RGB")
    x, y, share = ICONS[name]
    side = share * image.height
    cx = min(max(x * image.width, side / 2), image.width - side / 2)
    cy = min(max(y * image.height, side / 2), image.height - side / 2)
    box = (cx - side / 2, cy - side / 2, cx + side / 2, cy + side / 2)
    return image.resize((size, size), Image.Resampling.LANCZOS, box=box)
