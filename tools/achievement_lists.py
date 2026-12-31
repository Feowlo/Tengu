#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The achievement lists on this PC, for the checks and for the servers' tables: none of them is in this tree.

  python tools/achievement_lists.py          fetch what is missing, and say where the lists are

Those of other projects ("fetched" in third_party/trophynx/SOURCE.json and third_party/homenx/SOURCE.json) are fetched from their
repositories at the pinned commit, and each file is taken only when it is byte for byte the one we know: what the console does
(headless/achievements/list_sources.h), with the same folders. They are kept in $EG_LISTS, or in the cache of tools/deps.py.

Our own are in the folder that $EG_OWN_LISTS names, <title ID>.json each. Without it there are none: the app is then built without
them, and what needs them says so.
"""
import hashlib
import io
import os
import pathlib
import re
import sys
import tarfile
import urllib.request

import deps
import importlib.util

_spec = importlib.util.spec_from_file_location('list_sources', pathlib.Path(__file__).with_name('make-list-sources.py'))
list_sources = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(list_sources)


def _sha256(data):
    return hashlib.sha256(data).hexdigest()


def others():
    """The folder with trophynx/, homenx/ and trophynx-drafts/, whole and checked."""
    top = pathlib.Path(os.environ.get('EG_LISTS') or deps.CACHE / 'achievement-lists')
    archives = {}
    for source in list_sources.sources():
        folder, there = top / source['folder'], source['files'].split(source['commit'] + '/')[1]
        wanted = {name: (there + name, sha256) for name, sha256 in source['lists'].values()}
        wanted['LICENSE'] = ('LICENSE', source['licence_file'][1])
        for name, (path, sha256) in wanted.items():
            file = folder / name
            if file.is_file() and _sha256(file.read_bytes()) == sha256:
                continue
            address = f'{source["repository"]}/archive/{source["commit"]}.tar.gz'
            if address not in archives:
                print(f'achievement lists: fetching {address}', file=sys.stderr)
                with urllib.request.urlopen(address, timeout=60) as answer:
                    archives[address] = tarfile.open(fileobj=io.BytesIO(answer.read()), mode='r:gz')
            archive = archives[address]
            data = archive.extractfile(archive.getnames()[0].split('/')[0] + '/' + path).read()
            if _sha256(data) != sha256:
                sys.exit(f'achievement lists: {path} of {source["repository"]} is not the file we know')
            folder.mkdir(parents=True, exist_ok=True)
            fresh = file.with_name(f'{name}.{os.getpid()}')
            fresh.write_bytes(data)
            fresh.replace(file)
        for file in folder.iterdir(): # (of an older commit)
            if file.name not in wanted:
                file.unlink()
    return top


def own():
    """The folder with our own lists, or None."""
    named = os.environ.get('EG_OWN_LISTS')
    if not named:
        return None
    folder = pathlib.Path(named)
    files = sorted(folder.glob('*.json'))
    if not files or not all(re.fullmatch('[0-9A-F]{16}', file.stem) for file in files):
        sys.exit(f'EG_OWN_LISTS: {folder} has no lists, or something else in it')
    return folder


if __name__ == '__main__':
    print(others())
    print(own() or 'our own lists: not here (EG_OWN_LISTS)')
