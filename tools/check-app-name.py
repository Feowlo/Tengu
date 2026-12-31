#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The app's name, as the player reads it, comes from one line: EDEN_APP_NAME in headless/app_name.h.

Fails when
  - sce_sys/param.json (the console's title) or the baked lettering of the loading screen has another name, or the logo is not there,
  - a text marked for the launcher (tr("..."), TR("...")) or a notification of the home screen tiles
    writes the present name or the former project's out, except where that project is thanked,
  - a catalog (ui/lang/*.po) does so instead of {app}."""

import json
import re
import runpy
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FORMER = "EglantinePS5"
# About the former project itself, which keeps its name.
THANKS = {"The PS5 port EglantinePS5 is based on, by BlackBearReloaded"}


def main():
    problems = []
    name = re.search(r'^#define EDEN_APP_NAME "([^"]+)"$', (ROOT / "headless/app_name.h").read_text(encoding="utf-8"), re.M).group(1)

    title = json.loads((ROOT / "sce_sys/param.json").read_text(encoding="utf-8"))["localizedParameters"]["en-US"]["titleName"]
    if title != name:
        problems.append(f"sce_sys/param.json: titleName is {title!r}, not {name!r}")

    short = re.search(r'^#define EDEN_APP_SHORT_NAME "([^"]+)"$', (ROOT / "headless/app_name.h").read_text(encoding="utf-8"), re.M).group(1)
    # The first line of the baked lettering is the short name: its count of glyphs, and those glyphs.
    header = (ROOT / "headless/loading_glyphs.h").read_text(encoding="utf-8")
    words = [int(word, 16) for word in re.findall(r"0x([0-9a-f]+),", header)]
    glsl = (ROOT / "headless/loading_text.glsl").read_text(encoding="utf-8")
    places = {key: int(value) for key, value in re.findall(r"const int (k\w+) = (\d+);", glsl)}
    first = words[places["kLineAt"] + places["kLineBrand"]]
    baked = [words[places["kTextAt"] + (first & 0xFFFF) + i] & 0xFF for i in range(first >> 16)]
    # Glyphs are numbered in the letters' order: the same letters the same number, a later letter a higher one.
    # (A space is 255.)
    order = sorted(set(short) - {" "})
    ranks = {glyph: rank for rank, glyph in enumerate(sorted(set(baked) - {255}))}
    if [None if glyph == 255 else ranks[glyph] for glyph in baked] != [None if c == " " else order.index(c) for c in short]:
        problems.append("headless/loading_glyphs.h: the first line is not the app's short name; run tools/launcher/bake-loading-text.py")

    strings = runpy.run_path(str(ROOT / "tools/launcher/strings.py"))
    for text, files in strings["marked_text"]().items():
        if (name in text or FORMER in text) and text not in THANKS:
            problems.append(f"{files[0]}: write EDEN_APP_NAME for the name in {text!r}")
    for path in sorted((ROOT / "headless/home_forwarder").glob("*.c")):
        for call in re.findall(r"\bnotify\((.*?)\);", path.read_text(encoding="utf-8"), re.S):
            if name in call or FORMER in call:
                problems.append(f"{path.name}: a notification writes the name out: {call[:60]}")
    for path in sorted(strings["CATALOGS"].glob("*.po")):
        for text, translation in strings["parse_po"](path).items():
            if text not in THANKS and any(word in part for word in (name, FORMER) for part in (text, translation)):
                problems.append(f"{path.name}: write {{app}} for the name in {text!r}")

    logo = re.search(r'^#define EDEN_APP_LOGO "([^"]+)"$', (ROOT / "headless/app_name.h").read_text(encoding="utf-8"), re.M).group(1)
    if not (strings["LAUNCHER"] / "ui" / logo).is_file():
        problems.append(f"headless/app_name.h: the logo ui/{logo} is missing")

    for problem in problems:
        print(f"check-app-name: {problem}", file=sys.stderr)
    if not problems:
        print(f"check-app-name: {name}, from one place")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
