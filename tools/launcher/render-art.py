#!/usr/bin/env python3
# EglantinePS5 - Launcher art from the source images (run by tools/launcher/assets.sh).
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes headless/eglantineps5/ui/art:

  bg/<name>.jpg        each app background (art_source.py) at 2560x1440: the PS5 home screen's
                       pictures are made from it on the console (headless/home_art.h)
  bg/<name>-card.jpg   the same at 480x270: the chooser's thumbnail, and what the launcher blurs
                       behind its pages
  bg/<name>-icon.png   its 512x512 home screen tile
  controller.tga       a controller in white on transparent, tinted by the home screen: 144x100,
                       twice the size it is drawn at

render-art.py [name...] renders only the named pictures (backgrounds, controller). A
background whose source is not in sce_sys/art is left as it is. brand.tga and logo/ are the app's
logo, drawn elsewhere (ui/art/logo/LICENSE.md).
"""

import sys

from pathlib import Path

from PIL import Image, ImageDraw

import art_source

ROOT = Path(__file__).resolve().parents[2]
ART = ROOT / "headless/eglantineps5/ui/art"


def save_tga(image, name):
    image.convert("RGBA").save(ART / name, orientation=1)
    print(f"{name}: {image.size[0]}x{image.size[1]}")


def backgrounds():
    (ART / "bg").mkdir(exist_ok=True)
    for name in art_source.BACKGROUNDS:
        if not art_source.source(name).is_file():
            print(f"bg/{name}: no sce_sys/art/{name}.jpg, left as it is")
            continue
        art_source.cover(name, 2560, 1440).save(ART / f"bg/{name}.jpg", quality=86, optimize=True)
        art_source.cover(name, 480, 270).save(ART / f"bg/{name}-card.jpg", quality=88, optimize=True)
        art_source.icon(512, name).save(ART / f"bg/{name}-icon.png", optimize=True)
        print(f"bg/{name}: done")


def controller():
    """The controller as a mask: the shell is opaque, its touchpad, sticks and buttons are holes.

    Drawn in a 72x50 box (the size on screen) at 16 times that, then reduced to 144x100.
    """
    k = 16
    mask = Image.new("L", (72 * k, 50 * k), 0)
    draw = ImageDraw.Draw(mask)

    def box(x0, y0, x1, y1, radius, fill):
        draw.rounded_rectangle((x0 * k, y0 * k, x1 * k, y1 * k), radius * k, fill=fill)

    def disc(x, y, radius, fill):
        draw.ellipse(((x - radius) * k, (y - radius) * k, (x + radius) * k, (y + radius) * k), fill=fill)

    def bar(x0, y0, x1, y1, width, fill):
        draw.line((x0 * k, y0 * k, x1 * k, y1 * k), fill=fill, width=round(width * k))
        disc(x0, y0, width / 2, fill)
        disc(x1, y1, width / 2, fill)

    # The shell: a wide body and two grips that lean outwards.
    box(3.5, 5, 68.5, 34.5, 13, 255)
    bar(15.5, 25, 10, 40.5, 13.5, 255)
    bar(56.5, 25, 62, 40.5, 13.5, 255)
    # Touchpad, with the two small buttons beside it.
    box(25, 8.5, 47, 20.5, 3.2, 0)
    bar(21.6, 9.6, 21.2, 12.6, 1.5, 0)
    bar(50.4, 9.6, 50.8, 12.6, 1.5, 0)
    # Direction pad and the four buttons.
    box(9.2, 15.4, 18.2, 18.2, 1.2, 0)
    box(12.3, 12.3, 15.1, 21.3, 1.2, 0)
    for dx, dy in ((0, -3.7), (3.7, 0), (0, 3.7), (-3.7, 0)):
        disc(58.3 + dx, 16.8 + dy, 1.55, 0)
    # Sticks (a ring around a cap) and the round button between them.
    for x in (26.2, 45.8):
        disc(x, 27.6, 4.7, 0)
        disc(x, 27.6, 2.9, 255)
    disc(36, 27.4, 1.5, 0)
    mask = mask.resize((144, 100), Image.Resampling.LANCZOS)
    icon = Image.new("RGBA", mask.size, (255, 255, 255, 0))
    icon.putalpha(mask)
    return icon


def main():
    ART.mkdir(parents=True, exist_ok=True)
    wanted = set(sys.argv[1:]) or {"backgrounds", "controller"}
    if "backgrounds" in wanted:
        backgrounds()
    if "controller" in wanted:
        save_tga(controller(), "controller.tga")


if __name__ == "__main__":
    main()
