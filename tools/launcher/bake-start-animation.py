#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The launcher's start animation (pe/ui/start_animation.hpp): its pictures and their table.

usage: bake-start-animation.py <layers folder> [output folder]

<layers folder> holds layers.json and the artwork's layers, each the size of the canvas. Writes
start-atlas.png (every layer cropped to what is opaque, at the size the page shows it) and
start.txt (where each lies, and its keys) into the output folder, the app's ui/art/logo.
The artwork has its own licence (ui/art/logo/LICENSE.md): it stays in asset files. Needs Pillow."""

import json
import math
import sys
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
LOGO_WIDTH = 1100.0  # the finished logo on the 1920x1080 page
ATLAS_WIDTH = 1024
MARGIN = 2           # transparent pixels round each picture: filtering never reaches a neighbour
# A group is baked at the largest size it is shown at, so that it is never drawn much larger than baked.
GROUP_SCALE = {"G": 1.25}
BACKGROUND = (14, 15, 20)


def bleed(rgba):
    """Transparent pixels get their neighbours' colour: filtering then draws no dark fringe."""
    alpha = rgba.getchannel("A")
    colour = rgba.convert("RGBa")
    out = Image.new("RGB", rgba.size)
    # Coarse to fine: each pass lays a sharper average over the one before.
    for step in (16, 8, 4, 2):
        size = (max(1, rgba.width // step), max(1, rgba.height // step))
        small = colour.resize(size, Image.BOX).convert("RGBA")
        big = small.resize(rgba.size, Image.BILINEAR)
        out.paste(big.convert("RGB"), (0, 0), big.getchannel("A").point(lambda a: 255 if a else 0))
    out.paste(rgba.convert("RGB"), (0, 0), alpha.point(lambda a: 255 if a else 0))
    out.putalpha(alpha)
    return out


def cut(path, canvas, scale):
    """The layer's opaque box, scaled: (picture, the canvas box the picture covers)."""
    image = Image.open(path).convert("RGBA")
    if list(image.size) != canvas:
        sys.exit(f"{path.name}: {image.size} is not the canvas")
    box = image.getchannel("A").getbbox()
    if box is None:
        sys.exit(f"{path.name}: nothing in it")
    width = math.ceil((box[2] - box[0]) * scale) + 2 * MARGIN
    height = math.ceil((box[3] - box[1]) * scale) + 2 * MARGIN
    x = box[0] - MARGIN / scale
    y = box[1] - MARGIN / scale
    covered = (x, y, x + width / scale, y + height / scale)
    # Room round the canvas: a box at its edge reaches outside.
    room = int(math.ceil((MARGIN + 2) / scale))
    wide = Image.new("RGBa", (image.width + 2 * room, image.height + 2 * room))
    wide.paste(image.convert("RGBa"), (room, room))
    picture = wide.resize((width, height), Image.LANCZOS, box=tuple(v + room for v in covered)).convert("RGBA")
    return bleed(picture), (x, y, width / scale, height / scale)


def boxed(path, box, scale):
    """A picture of its own size that covers `box` of the canvas (the slogan's words): (picture, the box)."""
    image = Image.open(path).convert("RGBA")
    width, height = math.ceil(box[2] * scale), math.ceil(box[3] * scale)
    return bleed(image.convert("RGBa").resize((width, height), Image.LANCZOS).convert("RGBA")), tuple(box)


def number(value):
    return f"{value:.6g}"


def keys_lines(word, keys):
    return [word + " " + " ".join(number(v) for v in key) for key in keys]


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    layers_dir = Path(sys.argv[1])
    out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "headless/eglantineps5/ui/art/logo"
    table = json.loads((layers_dir / "layers.json").read_text(encoding="utf-8"))
    logo = table["logo"]
    canvas = table["canvas"]
    page = LOGO_WIDTH / logo["w"]

    pictures = []  # (layer, picture, covered)
    for layer in table["layers"]:
        if layer.get("times") == []:
            continue  # never drawn
        scale = page * GROUP_SCALE.get(layer["group"], 1.0)
        if "covers" in layer:
            picture, covered = boxed(layers_dir / layer["file"], layer["covers"], scale)
        else:
            picture, covered = cut(layers_dir / layer["file"], canvas, scale)
        pictures.append((layer, picture, covered))

    # Shelves, the tallest first.
    places = {}
    x = y = shelf = 0
    for index in sorted(range(len(pictures)), key=lambda i: (-pictures[i][1].height, i)):
        picture = pictures[index][1]
        if x + picture.width > ATLAS_WIDTH:
            x, y = 0, y + shelf
            shelf = 0
        places[index] = (x, y)
        x += picture.width
        shelf = max(shelf, picture.height)
    atlas = Image.new("RGBA", (ATLAS_WIDTH, y + shelf))
    for index, (_, picture, _) in enumerate(pictures):
        atlas.paste(picture, places[index])

    lines = ["tengu-start 1",
             "# tools/launcher/bake-start-animation.py; canvas units, the page's scale and its middle",
             f"page {number(page)} {number(logo['x'] + logo['w'] / 2)} {number(logo['y'] + logo['h'] / 2)}",
             "background " + " ".join(str(v) for v in BACKGROUND),
             f"length {number(table['length'])} {number(table['wait']['length'])}"]
    for name, group in table["groups"].items():
        lines.append(f"group {name} {number(group['pivot'][0])} {number(group['pivot'][1])} "
                     f"{number(group.get('show', 0))} {number(group.get('hide', 1000))}")
        if "fade" in group:
            lines.append("fade " + " ".join(number(v) for v in group["fade"]))
        lines += keys_lines("key", group["keys"])
    for index, (layer, picture, covered) in enumerate(pictures):
        ax, ay = places[index]
        pivot = layer.get("pivot", [0, 0])
        lines.append(f"layer {layer['name']} {layer['group']} {ax} {ay} {picture.width} {picture.height} "
                     + " ".join(number(v) for v in covered) + f" {number(pivot[0])} {number(pivot[1])}")
        lines += [f"times {number(a)} {number(b)}" for a, b in layer.get("times", [])]
        lines += keys_lines("key", layer.get("keys", []))
        lines += keys_lines("wait", table["wait"]["layers"].get(layer["name"], []))
    lines.append("end")

    out_dir.mkdir(parents=True, exist_ok=True)
    atlas.save(out_dir / "start-atlas.png", optimize=True)
    (out_dir / "start.txt").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    files = [(out_dir / name).stat().st_size for name in ("start-atlas.png", "start.txt")]
    print(f"atlas {atlas.width}x{atlas.height} ({atlas.width * atlas.height * 4} bytes in memory), "
          f"files {files[0]} + {files[1]} bytes")


if __name__ == "__main__":
    main()
