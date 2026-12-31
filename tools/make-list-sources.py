#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Where the app can fetch each achievement list that is somebody else's: made from the SOURCE.json files in this tree ("fetched").

  python tools/make-list-sources.py OUT.json

{"sources": [{"name", "repository", "commit", "licence", "folder", "files": "<address>", "licence_file": ["<address>", "<SHA-256>"],
              "lists": {"<title ID>": ["<file name>", "<SHA-256>"]}}]}

No list and no text of one is in it: IDs, addresses at a fixed commit, and what the file has to be. headless/achievements/list_sources.h
reads it; tools/package-headless-native.sh puts it into the app. Our own lists are not in here.
"""
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
# folder of the app -> (its SOURCE.json, the files' folder there, the same in the repository)
PLACES = {
    'trophynx': ('third_party/trophynx', 'games/', 'romfs/games/'),
    'homenx': ('third_party/homenx', 'packs/', 'projects/achievements/packs/'),
    'trophynx-drafts': ('third_party/trophynx', 'drafts/', 'drafts/memory/'),
}


def sources():
    for folder, (tree, here, there) in PLACES.items():
        source = json.loads((ROOT / tree / 'SOURCE.json').read_text(encoding='utf-8'))
        owner = re.fullmatch(r'https://github\.com/([\w.-]+/[\w.-]+?)(\.git)?', source['repository'])[1]
        raw = f'https://raw.githubusercontent.com/{owner}/{source["commit"]}/'
        lists = {f'{int(name[len(here):][:16], 16) & ~0xFFF:016X}': [name[len(here):], sha] for name, sha in source['fetched'].items() if name.startswith(here)}
        yield {'name': source['name'], 'repository': f'https://github.com/{owner}', 'commit': source['commit'], 'licence': source['license'], 'folder': folder,
               'files': raw + there, 'licence_file': [raw + 'LICENSE', source['files']['LICENSE']], 'lists': lists}


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    made = list(sources())
    pathlib.Path(sys.argv[1]).write_text(json.dumps({'sources': made}, separators=(',', ':')) + '\n', encoding='utf-8', newline='\n')
    print(f'{sys.argv[1]}: ' + ', '.join(f'{len(one["lists"])} of {one["folder"]}' for one in made))
