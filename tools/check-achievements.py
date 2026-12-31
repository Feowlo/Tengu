#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The achievements (headless/achievements), on the PC with made-up saves.

Built with the address and undefined-behaviour sanitizers (and with the thread sanitizer for the commit storm), it
goes through every list there is:
  - each achievement decided from a save gets a save that just meets it, and a save that does not. Saves of fixed
    offsets and of hashes are made in the game's own form; for the readers of trees (JSON, BYML, GVAS...) the rule is
    tried on the same tree as JSON, and the forms themselves are tried apart (BYML, XML, Lua, GameMaker, encrypted
    ES3, JSON under XOR). GVAS, NRBF, SGB, Theatrhythm, Deltarune and Hyper Light Drifter files are not made here:
    those readers only get broken data.
  - play time, launches, days, streaks, screenshots; play reports.
  - each build of each of HomeNX's packs and of TrophyNX's drafts gets a memory whose values come up and count on past
    its goals, and some get one that is there at once and stands still; made by a reading of the formats of their own.
    What a value has to do to be believed is gone through look by look, with what a starting game's memory holds.
  - what was true before is told from what is unlocked now, once; what is known survives a restart and a broken file.
  - an achievement that waits for another one (kUntil) needs it in the same save. While a cheat is on nothing is
    unlocked but what the save had before the first one, and what comes later says so where they help. The two groups, and a memory rule that confirmed.json moves to the first.
  - packs that players made come beside the lists, never in their place.
  - of what is not confirmed yet, only what was seen going from not earned to earned while playing is noted for the server.
  - lists that leave the app and are fetched later: what was earned with them stays.
  - each save has its own state, and only what the save that is there holds, or had earned in its time, is
    shown: swapped for an emptier, a fuller or another one, and back; spent after it was earned; gone; unreadable; an older backup; changed while no game ran.
  - cut, garbled and half-written saves unlock nothing and break nothing; saves are never written.
Then the source: the hooks are where the save is committed and do nothing else, and the switch is there.
"""
import copy
import concurrent.futures
import functools
import hashlib
import itertools
import json
import math
import os
import pathlib
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

import achievement_lists

root = pathlib.Path(__file__).resolve().parents[1]
trophynx = root / 'third_party/trophynx'
fetched, own_lists = achievement_lists.others(), achievement_lists.own()  # (none of them is in the tree; ours only with EG_OWN_LISTS)
USER = '00112233445566778899AABBCCDDEEFF'
PLAY = {'playtime_hours', 'launches', 'days_played', 'streak_days', 'screenshots'}
SAVE = {'flag', 'count', 'sum'}
rng = random.Random(1)


# ---- the build ----

def build(folder, sanitizer):
    """(What is built and not older than its source is kept: ACHIEVEMENTS_BUILD=<folder> keeps it between runs.)"""
    folder.mkdir(parents=True, exist_ok=True)
    flags = ['-std=c++20', '-O1', '-g1', '-fno-rtti', f'-I{trophynx}/include', f'-I{trophynx}/source/formats', *sanitizer]
    jobs = []
    for source in sorted([*trophynx.glob('source/*.cpp'), *trophynx.glob('source/formats/*.cpp')]):
        wrapped = folder / f'tnx_{source.stem}.cpp'
        wrapped.write_text(f'#include "{root}/headless/achievements/trophynx_std.h"\nnamespace TrophyNx {{\n#include "{source}"\n}}\n')
        jobs.append(['clang++-18', *flags, '-w', '-c', wrapped, '-o', wrapped.with_suffix('.o')])
    jobs.append(['clang-18', '-O1', '-w', *sanitizer, f'-I{trophynx}/include', '-c', trophynx / 'source/cJSON.c', '-o', folder / 'cJSON.o'])
    for source in [root / 'headless/achievements/achievements.cpp', root / 'tools/check-achievements.cpp']:
        jobs.append(['clang++-18', *flags, '-Wall', '-Wextra', '-Werror', '-c', source, '-o', folder / (source.stem + '.o')])
    newest = max(p.stat().st_mtime for p in (root / 'headless/achievements').glob('*.h'))
    fresh = lambda job: pathlib.Path(job[-1]).exists() and pathlib.Path(job[-1]).stat().st_mtime > max(newest, pathlib.Path(job[-3]).stat().st_mtime if 'tnx_' not in str(job[-3]) else 0)
    jobs = [job for job in jobs if not fresh(job)]
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for done in pool.map(lambda job: subprocess.run(list(map(str, job)), capture_output=True, text=True), jobs):
            assert done.returncode == 0, done.stderr
    program = folder / 'check'
    subprocess.run(['clang++-18', *sanitizer, *map(str, folder.glob('*.o')), '-pthread', '-o', str(program)], check=True)
    return program


def run(program, commands, env=None):
    done = subprocess.run([str(program)], input='\n'.join('\t'.join(map(str, c)) for c in commands) + '\n', capture_output=True, text=True,
                          env={**os.environ, 'TZ': 'UTC', 'ASAN_OPTIONS': 'allocator_may_return_null=1:detect_leaks=1',
                               'UBSAN_OPTIONS': 'halt_on_error=1', **(env or {})})
    assert done.returncode == 0, done.stderr[-6000:]
    assert 'runtime error' not in done.stderr and 'WARNING: ThreadSanitizer' not in done.stderr, done.stderr[-6000:]
    return done


def rows(done, kind):
    return [line.split('\t')[1:] for line in done.stdout.split('\n') if line.startswith(kind + '\t')]


# ---- saves that meet a rule ----

def murmur3(text):
    data, h = text.encode(), 0
    mask = 0xffffffff
    for i in range(0, len(data) // 4 * 4, 4):
        k = int.from_bytes(data[i:i + 4], 'little') * 0xcc9e2d51 & mask
        k = (k << 15 | k >> 17) & mask
        h ^= k * 0x1b873593 & mask
        h = (h << 13 | h >> 19) & mask
        h = (h * 5 + 0xe6546b64) & mask
    tail = data[len(data) // 4 * 4:]
    if tail:
        k = int.from_bytes(tail, 'little') * 0xcc9e2d51 & mask
        k = (k << 15 | k >> 17) & mask
        h ^= k * 0x1b873593 & mask
    h ^= len(data)
    h = (h ^ h >> 16) * 0x85ebca6b & mask
    h = (h ^ h >> 13) * 0xc2b2ae35 & mask
    return h ^ h >> 16


def number(text):
    return int(text, 0) if isinstance(text, str) else int(text)


def hash_save(game, rule, meet=True):
    if rule['type'] in ('any', 'all'): # (of several, the pairs of all; a name that is asked for twice has the higher value)
        parts = [hash_save(game, part, meet) for part in rule['rules'][:1 if rule['type'] == 'any' else None]]
        start, pairs = 0x28 if game['reader'] == 'totk_progress' else 0x0c, {}
        for name, value in (p for part in parts for p in struct.iter_unpack('<II', part[start:part.index(struct.pack('<II', 0x22222222, 0))])):
            pairs[name] = max(value, pairs.get(name, 0))
        end = parts[0].index(struct.pack('<II', 0x22222222, 0))
        return parts[0][:start] + b''.join(struct.pack('<II', *p) for p in pairs.items()) + parts[0][end:]
    typed = game['reader'] == 'totk_progress'
    of = lambda name: int(name, 16) if name.startswith('0x') else murmur3(name) if typed else zlib.crc32(name.encode())
    names = [rule[k] for k in ('name', 'hash') if k in rule] + rule.get('names', [])
    if 'pattern' in rule:
        names += [rule['pattern'] % i for i in range(rule['from'], rule['to'] + 1)]
    target = rule.get('target', 1)
    pairs = []
    if meet:
        if 'equals' in rule:
            value = of(rule['equals'])
        else:
            value = 1 if rule['type'] == 'count' else math.ceil(target)
        raw = struct.pack('<f', value) if rule.get('float') else struct.pack('<I', value)
        pairs = [struct.pack('<I', of(n)) + raw for n in names[:math.ceil(target) if rule['type'] == 'count' else 1]]
    pairs = [struct.pack('<II', 0x11111111, 5)] + pairs + [struct.pack('<II', 0x22222222, 0)] * 8
    if typed:
        return struct.pack('<I', 0x01020304) + bytes(0x24) + b''.join(pairs) + struct.pack('<II', 0xa3db7114, 0) + bytes(64)
    return struct.pack('<III', 0x2a24, 0xffffffff, 1) + b''.join(pairs)


def binary_save(game, rule, meet=True):
    if rule['type'] in ('any', 'all'): # (of several, the bits of all)
        parts = [binary_save(game, part, meet) for part in rule['rules'][:1 if rule['type'] == 'any' else None]]
        return bytes(functools.reduce(lambda a, b: a | b, column) for column in itertools.zip_longest(*parts, fillvalue=0))
    magic = game.get('magic', '').encode()
    size = rule.get('size', 4)
    offsets = [number(o) for o in ([rule['offset']] if 'offset' in rule else rule['offsets'])]
    masks = [number(m) for m in rule['masks']] if 'masks' in rule else [number(rule.get('mask', 0))] * len(offsets)
    target = rule.get('target', 1)
    data = bytearray(max([*offsets, number(rule.get('needs', {}).get('offset', 0))]) + 64)
    data[:len(magic)] = magic
    if not meet and rule.get('equals') == 0:
        data[offsets[0]] = 1
    left = target
    for offset, mask in zip(offsets, masks) if meet else []:
        if left <= 0:
            break
        room = rule.get('max') or (1 << 8 * size) - 1
        if 'equals' in rule:
            value, left = rule['equals'], left - 1
        elif rule.get('bits'):
            value = mask or (1 << 8 * size) - 1
            left -= bin(value).count('1')
        elif mask:
            value, left = mask, left - 1
        elif rule['type'] == 'count':
            value, left = 1, left - 1
        else:
            value = min(math.ceil(left), room)
            left -= value
        data[offset:offset + size] = (int.from_bytes(data[offset:offset + size], 'little') | value).to_bytes(size, 'little')
    if 'needs' in rule:
        needs = rule['needs']
        data[number(needs['offset']):][:0] = b''
        data[number(needs['offset']):number(needs['offset']) + needs.get('size', 4)] = int(needs.get('min', 1)).to_bytes(needs.get('size', 4), 'little')
    slots = game.get('slots', {}).get(file_of(game, rule))
    if slots:
        base, stride = number(slots['base']), number(slots['stride'])
        slot = data.ljust(stride, b'\0')
        slot[:len(slots.get('magic', ''))] = slots.get('magic', '').encode()
        check = slots.get('check')
        if check:
            at, bytes_ = number(check['offset']), check.get('size', 4)
            slot[at:at + bytes_] = int(number(check.get('min', 1))).to_bytes(bytes_, 'little')
        # In the second slot, after one that is not a save.
        data = bytearray(base + stride) + slot if slots.get('count', 1) > 1 else bytearray(base) + slot
        data[:len(magic)] = magic
    return bytes(data).ljust(game.get('file_size', 0), b'\0')


def atoms(path):
    out, i = [], 0
    while i < len(path):
        if path[i] == '/':
            i += 1
        elif path[i] == '[':
            end = path.index(']', i)
            out.append(path[i:end + 1])
            i = end + 1
        else:
            end = min((path.find(c, i) for c in '/[' if path.find(c, i) >= 0), default=len(path))
            out.append(path[i:end])
            i = end
    return out


def plain(text):
    if text in ('true', 'false'):
        return text == 'true'
    try:
        return float(text) if '.' in text else int(text)
    except ValueError:
        return text


def insert(tree, path, value):
    """`value` at `path`, among what is in the tree already. The last [*] gets an element of its own."""
    parts = atoms(path)
    last_star = max((i for i, a in enumerate(parts) if a == '[*]'), default=-1)
    holder, key = tree, 0  # the root is tree[0]
    for i, atom in enumerate(parts):
        node = holder[key]
        if atom.startswith('[@'):  # the element beside X in the list Keys
            keys, wanted = atom[2:-1].split('=', 1)
            names = holder.setdefault(keys, [])
            node = holder[key] = node or []
            if wanted not in names:
                names.append(wanted)
                node.append(None)
            holder, key = node, names.index(wanted)
            continue
        if atom[0] != '[':
            if not isinstance(node, dict):
                assert node is None, (path, atom, node)
                node = holder[key] = {}
            node.setdefault(atom, None)
            holder, key = node, atom
            continue
        if node is None:
            node = holder[key] = []
        assert isinstance(node, list), (path, atom, node)
        inner = atom[1:-1]
        if inner == '*':
            if i == last_star or not node:
                node.append(None)
            key = len(node) - 1
        elif '=' in inner:
            field, wanted = inner.split('=', 1)
            if field == '':
                node.append(plain(wanted))
                return
            def of(element):
                for name in field.split('.'):
                    element = element.get(name) if isinstance(element, dict) else None
                return element
            found = [n for n, e in enumerate(node) if of(e) == plain(wanted)]
            if not found:
                made = plain(wanted)
                for name in reversed(field.split('.')):
                    made = {name: made}
                node.append(made)
                found = [len(node) - 1]
            key = found[0]
        else:
            while len(node) <= int(inner):
                node.append(None)
            key = int(inner)
        holder = node
    if holder[key] is None:
        holder[key] = value


def tree_save(rule, tree=None):
    tree = tree or [None]
    if rule['type'] in ('any', 'all'):
        for part in rule['rules'][:1 if rule['type'] == 'any' else None]:
            tree_save(part, tree)
        return tree[0]
    paths = [rule['path']] if 'path' in rule else rule['paths']
    target = rule.get('target', 1)
    if rule.get('diff'):
        high, low = (2, 1) if 'each_below' in rule else (target + 1, 1)
        insert(tree, paths[0], high)
        insert(tree, paths[1], low)
    else:
        value = rule.get('equals', 1 if rule['type'] == 'count' else target)
        left = math.ceil(target) if rule['type'] == 'count' else 1
        while left > 0:
            for path in paths:
                if left > 0:
                    insert(tree, path, value)
                    left -= 1
            assert left <= 0 or any('[*]' in path for path in paths), rule
    for condition in rule.get('requires', []):
        if 'min' in condition:
            insert(tree, condition['path'], condition['min'])
    return tree[0]


def typed_save(fields, tree):
    """What gamedata_view.h reads: the tree's values as a GameData save, in the parts of their types."""
    kinds = {'bool': 0, 'int': 2, 'float': 4, 'text': 16, 'uint': 20, 'int64': 22, 'uint64': 24}
    pack = {'int': '<i', 'float': '<f', 'uint': '<I', 'int64': '<q', 'uint64': '<Q'}
    sections, places, data = [[(0x11111111 + i, b'')] for i in range(33)], [], b''
    for key, text in fields.items():
        if key not in tree:
            continue
        kind, _, name = text.partition(' ')
        plain_kind, value = kind.removesuffix('[]'), tree[key]
        one = lambda v: str(v or '').encode().ljust(64, b'\0') if plain_kind == 'text' else struct.pack(pack[plain_kind], int(v or 0) if plain_kind != 'float' else v or 0)
        if kind.endswith('[]'):
            bits = sum(bool(v) << i for i, v in enumerate(value)).to_bytes((len(value) + 7) // 8, 'little') if kind == 'bool[]' else b''.join(map(one, value))
            value = struct.pack('<I', len(value)) + bits
        else:
            value = struct.pack('<I', bool(value)) if kind == 'bool' else one(value)
        name = name or key
        sections[kinds[plain_kind] + kind.endswith('[]')].append((int(name, 16) if name.startswith('0x') else murmur3(name), value))
    end = 0x28 + 8 * sum(len(s) for s in sections) + 8 * 32
    table = b''
    for i, section in enumerate(sections):
        table += bytes(8) if i else b''
        for name, value in section:
            if i in (0, 2, 4, 20):
                table += struct.pack('<I', name) + value.ljust(4, b'\0')
            else:
                table += struct.pack('<II', name, end + len(data))
                data += (value or bytes(4)).ljust((len(value) + 7) // 8 * 8, b'\0') + bytes(8)
    return struct.pack('<III', 0x01020304, 1, end) + bytes(0x1c) + table + data


def crc64(text):
    crc = 0xffffffffffffffff
    for byte in text.encode():
        crc ^= byte
        for _ in range(8):
            crc = crc >> 1 ^ (0xC96C5795D7870F42 if crc & 1 else 0)
    return crc


def blackboard_save(fields, tree):
    """What blackboard_view.h reads: the tree's values as an exploration game save, every section of the list in each file."""
    u32, u64 = lambda v: struct.pack('<I', v), lambda v: struct.pack('<Q', v)
    cstr = lambda t: t.encode() + b'\0'
    one = lambda name, kind, value: cstr(name) + u64(crc64(kind)) + struct.pack({'bool': '<?', 'int': '<i', 'float': '<f'}[kind], value)
    sections = {}
    for key, text in fields.items():
        if key not in tree:
            continue
        kind, section, name = text.split(' ')
        values = sections.setdefault(section, [])
        if kind == 'cleared':
            values += [one(name + ':SPAWNGROUP:NumDeaths', 'int', 1), one(name + ':SPAWNGROUP:Enabled', 'bool', not tree[key])]
        else:
            values.append(one(name, kind, {'bool': bool, 'int': int, 'float': float}[kind](tree[key])))
    body = b''.join(cstr(section) + u64(crc64('CBlackboard::CSection')) + u32(1) + u64(crc64('dctProps')) + u32(len(values)) + b''.join(values)
                    for section, values in sections.items())
    return (u64(crc64('CGameBlackboard')) + bytes([3, 0, 1, 0]) + u64(crc64('Root')) + u32(2) + u64(crc64('hashSections')) + u32(len(sections))
            + body + u64(0x7059995F8C21C448) + u32(0))


# ---- the forms ----

def byml(tree):
    keys, strings = set(), set()

    def names(node):
        if isinstance(node, dict):
            keys.update(node)
        for child in (node.values() if isinstance(node, dict) else node if isinstance(node, list) else []):
            names(child)
        if isinstance(node, str):
            strings.add(node)
    names(tree)
    keys, strings = sorted(keys), sorted(strings)

    def table(texts):
        head = bytes([0xC2]) + len(texts).to_bytes(3, 'little')
        at, offsets, body = 4 + 4 * (len(texts) + 1), [], b''
        for text in texts:
            offsets.append(at + len(body))
            body += text.encode() + b'\0'
        offsets.append(at + len(body))
        blob = head + struct.pack(f'<{len(offsets)}I', *offsets) + body
        return blob + bytes(-len(blob) % 4)
    out = bytearray(16)
    key_at = len(out)
    out += table(keys)
    string_at = len(out) if strings else 0
    if strings:
        out += table(strings)

    def put(node):
        if isinstance(node, bool):
            return 0xD0, int(node)
        if isinstance(node, int):
            return 0xD1, node & 0xffffffff
        if isinstance(node, float):
            return 0xD2, struct.unpack('<I', struct.pack('<f', node))[0]
        if isinstance(node, str):
            return 0xA0, strings.index(node)
        if node is None:
            return 0xFF, 0
        at = len(out)
        if isinstance(node, list):
            types = (len(node) + 3) // 4 * 4
            out.extend(bytes([0xC0]) + len(node).to_bytes(3, 'little') + bytes(types + 4 * len(node)))
            for i, child in enumerate(node):
                kind, value = put(child)
                out[at + 4 + i] = kind
                struct.pack_into('<I', out, at + 4 + types + 4 * i, value)
            return 0xC0, at
        out.extend(bytes([0xC1]) + len(node).to_bytes(3, 'little') + bytes(8 * len(node)))
        for i, key in enumerate(sorted(node)):
            kind, value = put(node[key])
            out[at + 4 + 8 * i:at + 12 + 8 * i] = keys.index(key).to_bytes(3, 'little') + bytes([kind]) + struct.pack('<I', value)
        return 0xC1, at
    _, root_at = put(tree)
    out[:16] = b'YB\x03\x00' + struct.pack('<III', key_at, string_at, root_at)
    return bytes(out)


def lua(node):
    if isinstance(node, dict):
        return '{' + ','.join(f'[{json.dumps(k)}]={lua(v)}' for k, v in node.items()) + '}'
    if isinstance(node, list):
        return '{' + ','.join(f'[{i + 1}]={lua(v)}' for i, v in enumerate(node)) + '}'
    return json.dumps(node) if node is not None else 'nil'


def deflated(data):
    made = zlib.compressobj(9, zlib.DEFLATED, -15)
    return made.compress(data) + made.flush()


def es3(text, password):
    salt = bytes(range(16))
    key = hashlib.pbkdf2_hmac('sha1', password.encode(), salt, 100, 16)
    return salt + subprocess.run(['openssl', 'enc', '-aes-128-cbc', '-K', key.hex(), '-iv', salt.hex()], input=text, capture_output=True, check=True).stdout


# ---- the tests ----

games = {f.stem: json.loads(f.read_text('utf8')) for f in sorted((fetched / 'trophynx').glob('*.json'))}
own = {f.stem: json.loads(f.read_text('utf8')) for f in (sorted(own_lists.glob('*.json')) if own_lists else [])}
KNIGHT = '0100633007D48000'
UNTIL = {(t, i): u for t, i, u in re.findall(r'\{0x([0-9A-F]{16}), "([^"]+)", "([^"]+)"\},\n', (root / 'headless/achievements/achievements.cpp').read_text('utf8').split('kUntil[] = {')[1].split('};')[0])}
TREES = {'json', 'byml', 'gvas', 'nrbf', 'sgb', 'xml', 'lua', 'deltarune', 'drifter', 'gamemaker', 'theatrhythm', 'es3'}


def base(title):
    return title[:13] + '000'


class Bench:
    """One game's folders: its list, its save and its state."""
    count = 0

    def __init__(self, work, title, game=None, own_list=None):
        Bench.count += 1
        self.dir = work / f'b{Bench.count}'
        self.title, self.save_root = title, self.dir / 'save'
        self.save = self.save_root / '0000000000000000' / USER / base(title)
        self.state_file = self.dir / 'state/users' / USER / f'{base(title)}.json'
        for name in ('lists', 'own', 'album'):
            (self.dir / name).mkdir(parents=True)
        if game:
            (self.dir / 'lists' / f'{title}.json').write_text(json.dumps(game))
        if own_list:
            (self.dir / 'own' / f'{title}.json').write_text(json.dumps(own_list))

    def write(self, name, data):
        path = self.save / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def places(self):
        return ['places', self.dir / 'lists', self.dir / 'own', self.dir / 'state', self.dir / 'album']

    def begin(self, seconds='', sessions='', game='', build=''):
        return [self.places(), ['begin', USER, self.title, self.save_root, seconds, sessions, game, build]]

    def state(self):
        return json.loads(self.state_file.read_text('utf8'))

    def earned(self):
        return {k: v for k, v in self.state()['achievements'].items() if 'earned' in v}


def file_of(game, rule):
    return (rule.get('file') or game['save_files'][0]).replace('*', 'a').replace('?', '1')


def every_achievement(program, work):
    """Each achievement on a save that meets it and on one that does not."""
    meet, commands, counted = [], [], 0
    for title, game in [*games.items(), *((t, g) for t, g in own.items() if 'reader' in g)]:
        for ach in game['achievements']:
            rule = ach['rule']
            if rule['type'] not in SAVE | ({'any', 'all'} if title in own else set()) or (title, ach['id']) in UNTIL:
                continue
            one = {**game, 'achievements': [ach]}
            tree = game['reader'] in TREES
            if 'gamedata' in game:
                typed = lambda ok: typed_save(game['gamedata'], tree_save(rule) if ok else {})
            elif 'blackboard' in game:
                typed = lambda ok: blackboard_save(game['blackboard'], tree_save(rule) if ok else {})
            elif tree:
                one = {k: v for k, v in one.items() if k not in ('decrypt', 'decrypt_skip', 'decrypt_headerless', 'key_file', 'xor_key')}
                one['reader'] = 'json'
            make = (lambda ok: json.dumps(tree_save(rule) if ok else {'nothing': 0}).encode()) if tree else \
                (lambda ok: (binary_save if game['reader'] == 'binary_le' else hash_save)(game, rule, ok))
            if 'gamedata' in game or 'blackboard' in game:
                make = typed
            for ok in (True, False):
                bench = Bench(work, title, *([one] if title in games and 'blackboard' not in game else [None, one]))  # (a blackboard is ours)
                bench.write(file_of(game, rule), make(ok))
                commands += [*bench.begin(), ['end']]
                meet.append((bench, ach, ok, game))
    run(program, commands)
    wrong = []
    for bench, ach, ok, game in meet:
        known = bench.state()['achievements'].get(ach['id'], {})
        expected = ok and game.get('close_scan', True)
        if ('earned' in known) != expected:
            wrong.append((bench.title, game['reader'], ach['id'], ok, known, ach['rule']))
        counted += ok
    assert not wrong, (len(wrong), wrong[:6])
    return counted


def our_lists():
    """What is the same in all of our own lists, whatever they read."""
    ours = 0
    for title, game in own.items():
        others = games.get(title, {}).get('achievements', [])
        ids, names = [a['id'] for a in game['achievements']], [a['name'] for a in game['achievements']]
        assert game['title_id'] == title and len(set(ids)) == len(ids) and len(set(names)) == len(names), title
        assert not set(ids) & {a['id'] for a in others} and not {n.lower() for n in names} & {a['name'].lower() for a in others}, title
        if 'reader' in game and games.get(title, {}).get('reader'):
            assert game['reader'] == games[title]['reader'] and game['save_files'] == games[title]['save_files'], (title, 'TrophyNX reads the save')
        used = set()
        for ach in game['achievements']:
            where = (title, ach['id'])
            assert re.fullmatch('[a-z0-9_]+', ach['id']) and ach['name'].isascii() and 0 < len(ach['name']) <= 40 and 0 < len(ach['desc']) <= 170, where
            assert ach['points'] in (10, 25, 50, 100) and ach['confirmed'] in (True, False) and ach['confirmed'] == bool(ach.get('evidence')), where
            rules = ach['rule']['rules'] if ach['rule']['type'] in ('any', 'all') else [ach['rule']]
            assert 1 <= len(rules) <= 16, where
            for rule in rules:
                if rule['type'] == 'report':
                    continue
                assert rule['type'] in SAVE and rule.get('target', 1) > 0, where
                names_of = rule.get('names', []) + [rule[k] for k in ('name', 'hash') if k in rule]
                paths = rule.get('paths', []) + [rule[k] for k in ('path',) if k in rule]
                size = len(names_of) + (rule['to'] - rule['from'] + 1 if 'pattern' in rule else 0)
                places = rule.get('offsets', []) + [rule[k] for k in ('offset',) if k in rule]
                assert len(set(names_of)) == len(names_of) and [bool(size), bool(paths), bool(places)].count(True) == 1, where
                assert not places or game['reader'] == 'binary_le' and all(number(o) + rule.get('size', 4) <= number(s['stride']) for o in places for s in game['slots'].values()), where
                assert rule['type'] != 'count' or paths or rule['target'] <= max(size, len(places)), (where, 'more than there are')
                if 'gamedata' in game:
                    used |= {re.split(r'[\[/]', p)[0] for p in paths}
                    for path in paths:
                        kind = game['gamedata'][re.split(r'[\[/]', path)[0]].split(' ')[0]
                        assert ('[' in path) == kind.endswith('[]') and ('equals' in rule) == kind.startswith('text'), (where, path, kind)
            ours += 1
        assert sum(a['points'] == 100 for a in game['achievements']) <= 1 or title == '0400486024DEC000', (title, 'one for everything')
        fields = game.get('gamedata', game.get('blackboard', {}))
        if 'blackboard' in game:
            used |= {p for a in game['achievements'] for r in a['rule'].get('rules', [a['rule']]) for p in r.get('paths', []) + [r.get('path')] if p}
        assert used == set(fields), (title, 'fields nobody asks for', set(fields) ^ used)
    return ours


def dread_saves(program, work):
    """blackboard_view.h: a boss needs both of its values, a value counts in its own section only, and a file that is cut
    off unlocks nothing."""
    title = '010093801237C000'
    game = own[title]
    fields = game['blackboard']
    good = blackboard_save(fields, {'boss_kraid': True, 'items_artaria': 29, 'items': 29, 'has_varia': 1})
    alive = blackboard_save(fields, {'boss_kraid': False, 'items_cataris': 20})
    def earned(data):
        bench = Bench(work, title, None, game)
        bench.write('profile1/common.bmssv', data)
        run(program, [*bench.begin(), ['end']])
        return set(bench.earned())
    assert earned(good) == {'boss_kraid', 'items_artaria', 'power_varia'}, earned(good)
    assert earned(alive) == set(), earned(alive)
    for cut in (0, 4, 12, len(good) // 2, len(good) - 13, len(good) - 1):
        assert earned(good[:cut]) == set(), cut
    broken = 0
    for i in range(48):
        data = bytearray(good)
        for _ in range(rng.choice([1, 4, 40])):
            data[rng.randrange(len(data))] = rng.randrange(256)
        earned(bytes(data) if i % 2 else good[:12] + rng.randbytes(rng.choice([1, 100, 5000])) + good[-12:])
        broken += 1
    return broken


def typed_saves(program, work):
    """gamedata_view.h: each type is read in its own part only; what is cut or points outside is refused whole."""
    fields = {'yes': 'bool', 'few': 'int', 'low': 'int', 'part': 'float', 'word': 'text', 'big': 'uint', 'long': 'int64', 'wide': 'uint64 0x1234', 'bits': 'bool[]',
              'ints': 'int[]', 'floats': 'float[]', 'words': 'text[]', 'uints': 'uint[]', 'longs': 'int64[]', 'wides': 'uint64[]'}
    tree = {'yes': 1, 'few': 7, 'low': -5, 'part': 2.5, 'word': 'Under"Stage', 'big': 4000000000, 'long': 5 << 40, 'wide': 3 << 41, 'bits': [0, 1] * 9,
            'ints': [4, -1, 6], 'floats': [0.5, 1.5], 'words': ['', 'one', 'two'], 'uints': [4000000001, 0], 'longs': [1 << 33, 2], 'wides': [9]}
    rule = lambda kind, path, target=1, **more: {'type': kind, 'path': path, 'target': target, **more}
    holds = {'yes': rule('flag', 'yes'), 'few': rule('flag', 'few', 7), 'part': rule('flag', 'part', 2.5), 'word': rule('flag', 'word', equals='Under"Stage'), 'big': rule('flag', 'big', 4000000000),
             'long': rule('flag', 'long', 5 << 40), 'wide': rule('flag', 'wide', 3 << 41), 'bits': rule('count', 'bits[*]', 9), 'bit': rule('flag', 'bits[17]'), 'ints': rule('flag', 'ints[2]', 6),
             'floats': rule('sum', 'floats[*]', 2), 'words': rule('count', 'words[*]', equals='two'), 'uints': rule('count', 'uints[*]'), 'longs': rule('sum', 'longs[*]', (1 << 33) + 2), 'wides': rule('flag', 'wides[0]', 9)}
    fails = {'few8': rule('flag', 'few', 8), 'low': rule('flag', 'low'), 'part3': rule('flag', 'part', 2.6), 'words3': rule('count', 'words[*]', equals='three'), 'bit0': rule('flag', 'bits[0]'), 'bits10': rule('count', 'bits[*]', 10),
             'ints9': rule('flag', 'ints[9]')}
    game = {'title_id': KNIGHT, 'name': 'Typed', 'reader': 'json', 'save_files': ['0/a.sav', '1/a.sav'], 'gamedata': fields,
            'achievements': [{'id': i, 'name': i, 'confirmed': True, 'rule': r} for i, r in {**holds, **fails}.items()]}
    good = typed_save(fields, tree)

    def earned(data, change={}):
        bench = Bench(work, KNIGHT, None, {**game, **change})
        path = bench.write('1/a.sav', data)
        out = run(program, [*bench.begin(), ['end']])
        assert path.read_bytes() == data
        return set(bench.earned()) if bench.state_file.exists() else set(), out.stderr
    got, log = earned(good)
    assert got == set(holds), (got ^ set(holds), log)
    end = struct.unpack_from('<I', good, 8)[0]
    # A field of another type is not there; the rest is.
    assert earned(good, {'gamedata': {**fields, 'few': 'uint', 'words': 'int[]', 'long': 'uint64'}})[0] == set(holds) - {'few', 'words', 'long'}
    # Cut, no table, a place or a count outside, another magic: nothing at all.
    at = lambda name: next(i for i in range(0x28, end, 8) if struct.unpack_from('<I', good, i)[0] == murmur3(name))
    place = struct.unpack_from('<I', good, at('ints') + 4)[0]
    put = lambda where, value: good[:where] + struct.pack('<I', value) + good[where + 4:]
    bad = [good[:end], good[:end + 8], good[:0x30], b'', bytes(len(good)), put(0, 0x04030201), put(8, len(good) + 8), put(8, 0), put(8, end + 4), put(place, 0xffffffff), put(place, 19999),
           put(at('ints') + 4, len(good) - 2), put(at('ints') + 4, 0xfffffffc), put(at('long') + 4, 0x28), put(at('word') + 4, len(good) - 8)]
    for i, data in enumerate(bad):
        got, log = earned(data)
        assert not got and 'unlocked=0 found=0' in log, (i, got, log)
    # A list whose fields are not understood is not used.
    for wrong in ({'x': 'bytes'}, {'x/y': 'int'}, {'x': 5}, {'x': 'int 0x0'}):
        assert 'not usable: gamedata' in earned(good, {'gamedata': wrong})[1]
    for _ in range(60):
        data = bytearray(good)
        for _ in range(rng.randrange(1, 12)):
            data[rng.randrange(len(data))] = rng.randrange(256)
        earned(bytes(data))
    return len(bad)


def forms(program, work):
    """The files' own forms, read as the game writes them."""
    done = []

    def met(title, name, data, ids, key=None, folder=''):
        bench = Bench(work, title, games[title])
        path = bench.write(name, data)
        before = (path.read_bytes(), path.stat().st_mtime_ns)
        if key:
            (bench.dir / 'state/keys').mkdir(parents=True)
            (bench.dir / 'state/keys' / games[title]['key_file']).write_text(key)
        out = run(program, [*bench.begin(game=folder), ['end']])
        assert set(ids) <= set(bench.earned()), (title, ids, bench.state(), out.stderr)
        assert before == (path.read_bytes(), path.stat().st_mtime_ns) and len(list(bench.save.rglob('*'))) == len(pathlib.Path(name).parts)
        done.append(games[title]['reader'])
        return bench

    def tree_of(title, count=6):
        chosen = {}
        for ach in games[title]['achievements']:
            if ach['rule']['type'] in SAVE:
                chosen.setdefault(json.dumps(ach['rule'].get('path', ach['rule'].get('paths'))), ach)
        chosen = list(chosen.values())[:count]
        tree = [None]
        for ach in chosen:
            rule = ach['rule']
            for path in ([rule['path']] if 'path' in rule else rule['paths']):
                for _ in range(math.ceil(rule.get('target', 1)) if rule['type'] == 'count' and '[*]' in path else 1):
                    insert(tree, path, rule.get('equals', rule.get('target', 1)))
        return tree[0], [a['id'] for a in chosen]
    tree, ids = tree_of('0100000000010000', 4)
    met('0100000000010000', 'File1.bin', byml(tree), ids)
    tree, ids = tree_of('0100CD801CE5E000')
    met('0100CD801CE5E000', '1-profile.jkr', deflated(b'return ' + lua(tree).encode()), ids)
    title = '0100307018934000'
    tree, ids = tree_of(title)
    key = games[title]['xor_key'].encode()
    met(title, games[title]['save_files'][0], bytes(b ^ key[i % len(key)] for i, b in enumerate(json.dumps(tree).encode())), ids)
    title = '01002B30028F6000'
    stats = '<Modes>' + ''.join(f'<AreaModeStats Completed="true" />' for _ in range(3)) + '</Modes>'
    xml = f'<?xml version="1.0"?><SaveData><Areas><AreaStats ID="1">{stats}</AreaStats></Areas></SaveData>'
    met(title, '0.celeste', xml.encode(), [next(a['id'] for a in games[title]['achievements'] if a['rule'].get('path', '').endswith('AreaStats[ID=1]/Modes[0]/AreaModeStats[0]/Completed'))])
    title = '010000C013C42000'
    chosen = [a for a in games[title]['achievements'] if a['rule']['type'] == 'flag'][:3]
    lines = [''] * 200
    for ach in chosen:
        lines[int(ach['rule']['path'][6:-1])] = ach['rule']['equals']
    met(title, 'Savegames/profile.dat', '\r\n'.join(lines).encode(), [a['id'] for a in chosen])
    title = '01004CA01B77E000'
    tree, ids = tree_of(title)
    for wrap in (tree, {k: {'__type': 'x', 'value': v} for k, v in tree.items()}):
        try:
            met(title, 'slot_1', es3(json.dumps(wrap).encode(), 'open sesame'), ids, key='open sesame')
            break
        except AssertionError:
            if wrap is not tree:
                raise
    # No password: nothing is unlocked, and the list says why.
    bench = Bench(work, title, games[title])
    bench.write('slot_1', es3(json.dumps(tree).encode(), 'open sesame'))
    out = run(program, [*bench.begin(), ['end'], ['list', 'x']])
    assert not bench.earned() and all('encrypted' in r[9] for r in rows(out, 'item') if r[1] in ids)
    return sorted(set(done))


def life(program, work):
    """A game's life with the achievements: old saves, commits, restarts, play time, reports."""
    game = {'title_id': KNIGHT, 'name': 'Life', 'reader': 'json', 'save_files': ['a.dat', 'b.dat'], 'achievements': [
        {'id': 'old', 'name': 'Old', 'rule': {'type': 'flag', 'path': 'old'}},
        {'id': 'new', 'name': 'New', 'points': 50, 'rule': {'type': 'flag', 'path': 'new'}},
        {'id': 'ten', 'name': 'Ten', 'rule': {'type': 'count', 'path': 'list[*]', 'target': 10}},
        {'id': 'later', 'name': 'Later', 'rule': {'type': 'sum', 'paths': ['x', 'y'], 'target': 5}},
        {'id': 'hours1', 'name': 'An hour', 'rule': {'type': 'playtime_hours', 'target': 1}},
        {'id': 'hours9', 'name': 'Nine', 'rule': {'type': 'playtime_hours', 'target': 9}},
        {'id': 'start2', 'name': 'Twice', 'rule': {'type': 'launches', 'target': 2}},
        {'id': 'day1', 'name': 'A day', 'rule': {'type': 'days_played', 'target': 1}},
        {'id': 'day3', 'name': 'Three days', 'rule': {'type': 'days_played', 'target': 3}},
        {'id': 'streak3', 'name': 'In a row', 'rule': {'type': 'streak_days', 'target': 3}},
        {'id': 'shots2', 'name': 'Pictures', 'rule': {'type': 'screenshots', 'target': 2}},
        {'id': 'live', 'name': 'Live', 'rule': {'type': 'videos', 'target': 1}}]}
    reports = {'title_id': KNIGHT, 'name': 'Life', 'achievements': [
        {'id': 'won', 'name': 'Won', 'rule': {'type': 'report', 'event': 'finish', 'field': 'Rank', 'cmp': '==', 'value': 0}},
        {'id': 'won3', 'name': 'Won 3', 'rule': {'type': 'report', 'event': 'finish', 'field': 'Rank', 'cmp': '==', 'value': 0, 'target': 3}},
        {'id': 'named', 'name': 'Named', 'rule': {'type': 'report', 'event': 'finish', 'field': 'at/name', 'cmp': '==', 'value': 'home'}},
        {'id': 'any', 'name': 'Any', 'rule': {'type': 'report', 'event': 'other'}},
        {'id': 'broken', 'name': 'Broken', 'rule': {'type': 'report', 'event': 'other', 'field': 'x'}}]}
    bench = Bench(work, KNIGHT, game, reports)
    save = bench.write('a.dat', b'{"old": true, "list": [1,1,1]}')
    better = bench.dir / 'better'
    better.write_bytes(b'{"old": true, "new": 1, "list": [1,1,1,1,1,1,1]}')
    broken = bench.dir / 'broken'
    broken.write_bytes(b'{"old": true, "new": 1, "x": 9, "list": [1,1,1,1,1')
    commit = ['commit', bench.save]
    finish = lambda rank: '82a452616e6b' + f'{rank:02x}' + 'a2617481a46e616d65a4686f6d65'
    out = run(program, [
        *bench.begin(seconds=2 * 3600, sessions=1), ['wait', .3], ['events', 'first'],
        ['copy', broken, save], commit, ['wait', .3], ['events', 'broken'], ['list', 'broken'],
        ['copy', better, save], commit, ['wait', .3], ['events', 'better'], commit, ['wait', .3], ['events', 'again'],
        ['commit', '/save/0000000000000000/' + USER + '/0100000000010000'],
        ['report', 'finish', finish(3)], ['wait', .1], ['events', 'fourth'], ['report', 'finish\0\0', finish(0)], ['report', 'finish', finish(0)],
        ['report', 'finish', finish(0), '0100000000010000'], ['report', 'finish', 'ff'], ['report', 'finish', ''], ['report', 'other', '80'],
        ['wait', .1], ['events', 'reports'], ['end'], ['events', 'end'], ['list', 'end']])
    events = {}
    for where, *event in rows(out, 'event'):
        events.setdefault(where, []).append(tuple(event[:3]))
    assert set(events) == {'first', 'better', 'fourth', 'reports'}, (events, out.stderr)
    # The play time that was there and the save as it was: found, one notice each. The day is new.
    assert sorted(events['first']) == [('found', '1', ''), ('found', '1', ''), ('unlocked', '1', 'day1'), ('unlocked', '1', 'start2')], events['first']
    assert events['better'] == [('unlocked', '1', 'new')]
    assert events['fourth'] == [('unlocked', '1', 'named')]
    assert sorted(events['reports']) == [('unlocked', '1', 'any'), ('unlocked', '1', 'won')]
    known, state = bench.state()['achievements'], bench.state()
    assert known['old']['existing'] and known['old']['when'] == 'start' and known['hours1']['existing']
    assert not known['new']['existing'] and known['new']['when'] == 'commit' and known['new']['source'] == 'save' and known['new']['before'] == 0
    assert known['won']['source'] == 'report' and known['won3']['value'] == 2 and 'earned' not in known['won3']
    assert known['ten'] == {'looked': known['ten']['looked'], 'value': 7, 'target': 10} and 'earned' not in known['later']
    assert known['new']['origin'] == 'trophynx' and known['won']['origin'] == 'eglantineps5' and known['new']['build'] == '0011223344556677'
    assert abs(known['new']['earned'] - time.time()) < 300 and len(known['new']['rule']) == 16
    assert state['list']['commit'] and state['list']['sha256'] == hashlib.sha256((bench.dir / 'lists' / f'{KNIGHT}.json').read_bytes()).hexdigest()
    assert state['play']['seeded_seconds'] == 7200 and state['play']['sessions'] == 2 and len(state['play']['days']) == 1
    items = {r[1]: r for r in rows(out, 'item') if r[0] == 'end'}
    assert items['ten'][2:7] == ['0', '0', '7', '10', '1'] and items['new'][2] == '1' and items['new'][8] == 'gold'
    assert 'not used' in items['live'][9] and 'not complete' in items['broken'][9]
    assert save.read_bytes() == better.read_bytes() and [p.name for p in bench.save.iterdir()] == ['a.dat']

    # A restart: nothing is told twice. A commit just before the end is still seen. Three days in a row, two pictures.
    state['play']['days'] = [state['play']['days'][0] - 2, state['play']['days'][0] - 1]
    bench.state_file.write_text(json.dumps(state))
    for i in range(2):
        (bench.dir / 'album' / f'{KNIGHT.lower()}_{i}.png').write_bytes(b'x')
    (bench.dir / 'album/0100000000010000_1.png').write_bytes(b'x')
    last = bench.dir / 'last'
    last.write_bytes(b'{"list": [], "x": 3, "y": 2}')
    out = run(program, [['pace', 60, 60, 60, 60, 600], *bench.begin(seconds=99 * 3600, sessions=99), ['wait', .2], ['events', 'start'],
                        ['copy', last, save], commit, ['end'], ['events', 'end']])
    events = [(r[0], *r[1:4]) for r in rows(out, 'event')]
    assert sorted(events) == [('end', 'unlocked', '1', 'later'), ('start', 'unlocked', '1', 'day3'), ('start', 'unlocked', '1', 'shots2'),
                              ('start', 'unlocked', '1', 'streak3')], (events, out.stderr)
    known = bench.state()['achievements']
    assert known['later']['when'] == 'exit' and known['new']['earned'] == state['achievements']['new']['earned']
    assert known['ten']['value'] == 0, 'progress follows the save'
    assert bench.state()['play']['seconds'] < 7300, 'the play time from before is taken once'

    # The state is broken: kept aside, and what is true counts as found.
    bench.state_file.write_bytes(bench.state_file.read_bytes()[:200])
    out = run(program, [*bench.begin(), ['wait', .1], ['events', 'x'], ['end']])
    assert (bench.state_file.parent / (bench.state_file.name + '.bad')).exists() and bench.earned()['later']['existing']
    # No save yet: what it brings is new. Another user knows nothing of this one.
    save.unlink()
    bench.state_file.unlink()
    out = run(program, [*bench.begin(), ['wait', .1], ['copy', better, save], commit, ['wait', .3], ['end'], ['list', 'other', '1' * 32]])
    assert not bench.earned()['new']['existing'] and {r[2] for r in rows(out, 'item')} == {'0'}
    # Saves of the other places: the device's, and the newer folders.
    for place in ('0000000000000000/' + '0' * 32 + '/' + KNIGHT, 'account/' + bytes.fromhex(USER)[::-1].hex() + '/' + KNIGHT + '/0', 'device/' + KNIGHT + '/0'):
        there = Bench(work, KNIGHT, game)
        path = there.save_root / place / 'a.dat'
        path.parent.mkdir(parents=True)
        path.write_bytes(better.read_bytes())
        run(program, [*there.begin(), ['end']])
        assert 'new' in there.earned(), place
    # Off: nothing is written, nothing is listed.
    off = Bench(work, KNIGHT, game)
    off.write('a.dat', better.read_bytes())
    out = run(program, [*off.begin(), ['commit', off.save], ['wait', .1], ['end'], ['list', 'off']], {'EDEN_ACHIEVEMENTS': '0'})
    assert not (off.dir / 'state').exists() and rows(out, 'item') == [] and 'EDEN_ACHIEVEMENT' not in out.stderr


def saves(program, work):
    """What the save that is there holds, or had earned in its time, is what is shown. (`own`: a version's own save beside the usual one.)"""
    flags = [f'f{i}' for i in range(6)]
    game = {'title_id': KNIGHT, 'name': 'Saves', 'reader': 'json', 'save_files': ['a.dat'], 'achievements': [
        *({'id': f, 'name': f, 'rule': {'type': 'flag', 'path': f}} for f in flags),
        {'id': 'ten', 'name': 'Ten', 'rule': {'type': 'count', 'path': 'list[*]', 'target': 10}},
        {'id': 'day1', 'name': 'A day', 'rule': {'type': 'days_played', 'target': 1}}]}
    reports = {'title_id': KNIGHT, 'name': 'Saves', 'achievements': [
        {'id': 'won', 'name': 'Won', 'rule': {'type': 'report', 'event': 'finish'}}, {'id': 'won9', 'name': 'Won 9', 'rule': {'type': 'report', 'event': 'finish', 'target': 9}}]}
    data = lambda *on, things=0, note='': json.dumps({**{f: True for f in on}, 'list': [1] * things, 'note': note}).encode()
    SUFFIX = '.version-2'

    class Place:
        def __init__(self):
            self.bench = Bench(work, KNIGHT, game, reports)
            self.own = self.bench.save.parent / (self.bench.save.name + SUFFIX)

        def put(self, content, own=False):
            """A save copied in: another file in the place of the old one. None: it is taken away."""
            folder = self.own if own else self.bench.save
            shutil.rmtree(folder, ignore_errors=True)
            if content is not None:
                folder.mkdir(parents=True)
                (folder / 'a.dat').write_bytes(content)

        def state(self, own=False):
            return json.loads(self.bench.state_file.with_name(self.bench.state_file.stem + (SUFFIX if own else '') + '.json').read_text())

        def play(self, *commands, own=False, seconds=''):
            """A session. What is shown after it, what was told."""
            begin = self.bench.begin(seconds=seconds)
            if own:
                begin[1] = [*begin[1], '', SUFFIX]
            return self.shown(run(program, [*begin, ['wait', .1], *commands, ['end'], ['events', 'x'], ['list', 'x', USER, KNIGHT, SUFFIX if own else '']]))

        def away(self, own=False, stop='', known=True):
            """The menu, no game."""
            out = run(program, [self.bench.places(), ['away', 'x', self.bench.save_root, SUFFIX if known else '', stop], ['events', 'x'],
                                ['list', 'x', USER, KNIGHT, SUFFIX if own else ''], ['saves', 'x', USER]])
            self.changed, self.there = int(rows(out, 'away')[0][1]), {r[2] for r in rows(out, 'save')}
            shown, told = self.shown(out)
            assert not told, 'nothing pops up in the menu'
            return shown

        def shown(self, out):
            self.items = {r[1]: r for r in rows(out, 'item')}
            self.out = out
            earned = {i for i, r in self.items.items() if r[2] == '1'}
            assert int(rows(out, 'list')[0][3]) == len(earned), 'the counts follow what is shown'
            return earned, [(r[1], r[2]) for r in rows(out, 'event')]
    full, few, live = data(*flags, things=12), data('f0', things=1), {'won', 'day1'}
    all_of = {*flags, 'ten'}
    won = ['report', 'finish', '80']

    # Two saves of one title: each has its own state, marks and play time.
    p = Place()
    p.put(full), p.put(few, own=True)
    assert p.play(won, ['wait', .1], seconds=7200)[0] == all_of | live
    assert p.play(own=True, seconds=7200)[0] == {'f0', 'day1'} and p.play()[0] == all_of | live
    assert p.state(own=True)['play']['seconds'] < 100 and p.state()['play']['seconds'] >= 7200
    p.away()
    assert p.there == {'', SUFFIX} and p.changed == 0
    # A version's save that is there and was never looked at gets a state in the menu; without a save there is none.
    p = Place()
    p.put(full)
    p.play()
    assert p.away(own=True) == set() and p.there == {''}
    p.put(few, own=True)
    assert p.away(own=True) == {'f0'} and p.there == {'', SUFFIX} and p.changed == 1

    # Swapped for an emptier save, before a start of the game or seen by the menu. What came while playing goes with its save,
    # and all of it returns with it: the same times, the same details, and nothing pops up.
    for menu in (False, True):
        p = Place()
        p.put(full)
        shown, told = p.play(won, ['wait', .1])
        assert shown == all_of | live and ('found', '7') in told
        before = p.state()['achievements']
        p.put(few)
        shown, told = (p.away(), []) if menu else p.play()
        assert shown == ({'f0'} if menu else {'f0', 'day1'}) and p.items['ten'][4] == '1' and p.items['won9'][4] == '0', (shown, p.out.stderr)
        p.put(full)
        shown, told = (p.away(), []) if menu else p.play()
        after = p.state()['achievements']
        assert shown == all_of | live and not told and {i: k for i, k in after.items() if 'earned' in k} == {i: k for i, k in before.items() if 'earned' in k}, (told, p.out.stderr)
        assert after['won9']['value'] == 1
        # A fuller save than the first: one notice for all of it, whoever finds it; the usual pop-up at the next start.
        p = Place()
        p.put(few)
        p.play()
        p.put(full)
        if menu:
            assert p.away() == all_of | {'day1'} and p.changed == 1 and p.state()['untold'] == 6 and p.away() and p.changed == 0
        shown, told = p.play()
        assert shown == all_of | {'day1'} and told == [('found', '6')] and p.play()[1] == [], told
        assert p.state()['achievements']['f1']['existing'] and p.state()['achievements']['f1']['when'] == ('away' if menu else 'start')

    # No save: nothing is shown. A new one that the game then makes is another; the old one returns with its own.
    p = Place()
    p.put(full)
    p.play(won, ['wait', .1])
    p.put(None)
    assert p.away() == set() and p.changed == 1 and p.away() == set() and p.changed == 0
    fresh = p.bench.dir / 'fresh'
    fresh.write_bytes(few)
    p.bench.save.mkdir(parents=True)
    shown, told = p.play(['copy', fresh, p.bench.save / 'a.dat'], ['commit', p.bench.save], ['wait', .3])
    assert shown == {'f0', 'day1'} and ('unlocked', '1') in told and not p.state()['achievements']['f0']['existing']
    p.put(full)
    assert p.away() == all_of | live and p.play()[1] == []

    # It cannot be read now: garbage, cut off, or only being written. The last known state stays, and is right again later.
    p = Place()
    p.put(full)
    p.play(won, ['wait', .1])
    for bad in (b'', full[:30], b'\x01\x02nothing'):
        p.put(bad)
        assert p.away() == all_of | live and p.play()[0] == all_of | live and 'other_saves' not in p.state()
    p.put(few)
    assert p.away() == {'f0'}
    p.put(full)
    assert p.away(stop='stop') == {'f0'} and p.changed == 0, 'a game starts: nothing more is read'
    assert p.away() == all_of | live

    # A backup from a little earlier, which was never seen, and a game that went on elsewhere: the same save, as far as can be
    # told. What was earned stays.
    p = Place()
    p.put(full)
    p.play(won, ['wait', .1])
    p.put(data(*flags[:5], things=9, note='older'))
    assert p.away() == all_of | live and p.state()['achievements']['ten']['value'] == 9 and 'other_saves' not in p.state()
    p.put(data(*flags, things=14, note='later'))
    assert p.away() == all_of | live and p.play()[1] == []
    # Earned, then spent, while the app sees it and while it does not: it stays earned.
    p = Place()
    p.put(few)
    rich, poor = p.bench.dir / 'rich', p.bench.dir / 'poor'
    rich.write_bytes(data('f0', things=10)), poor.write_bytes(data('f0', things=2))
    commit = lambda file: [['copy', file, p.bench.save / 'a.dat'], ['commit', p.bench.save], ['wait', .3]]
    shown, told = p.play(*commit(rich), *commit(poor))
    assert shown == {'f0', 'ten', 'day1'} and ('unlocked', '1') in told and p.play() == (shown, []) and p.away() == shown
    p.put(data('f0', things=1, note='spent elsewhere'))
    assert p.away() == shown and p.play() == (shown, [])

    # An older backup from before things were earned: they are not shown unless it holds them, and return with the newer save.
    # What is earned after it is its own, told of nothing it had in the other one, and not sent again.
    p = Place()
    p.put(few)
    assert p.play()[0] == {'f0', 'day1'}
    p.put(data('f0', 'f1', things=1))
    assert p.play(won, won, ['wait', .1], seconds=0)[0] == {'f0', 'f1'} | live
    hours = p.state()['play']['sessions']
    first = p.state()['achievements']
    p.put(few)
    assert p.away() == {'f0', 'day1'} and p.items['won'][4] == '0' and p.state()['play']['sessions'] == 1 and hours == 2
    assert p.play() == ({'f0', 'day1'}, [])
    newer = p.bench.dir / 'newer'
    newer.write_bytes(data('f0', 'f2', things=1))
    shown, told = p.play(['copy', newer, p.bench.save / 'a.dat'], ['commit', p.bench.save], ['wait', .3], won, ['wait', .1])
    assert shown == {'f0', 'f2'} | live and told == [('unlocked', '1')], told
    p.put(data('f0', 'f1', things=1))
    assert p.away() == {'f0', 'f1'} | live and p.play()[1] == [] and {i: k for i, k in p.state()['achievements'].items() if i in ('f0', 'f1')} == {i: first[i] for i in ('f0', 'f1')}
    p.put(newer.read_bytes())
    assert p.away() == {'f0', 'f2'} | live and len(p.state()['branches']) == 1 and 'other_saves' not in p.state()
    p.put(few) # (once more: that was the first content of the branch, and there is one after it)
    assert p.away() == {'f0', 'day1'}
    # A session in which the save did not change: what came in it belongs to that content too.
    p = Place()
    p.put(few)
    p.play(), p.play(won, ['wait', .1])
    p.put(data('f0', 'f1', things=1))
    assert p.away() == {'f0', 'f1'} | live
    p.put(few)
    assert p.away() == {'f0'} | live
    # An old backup, from the end of a session: it is known, however little it holds.
    p = Place()
    p.put(few)
    p.play(won, ['wait', .1])
    p.put(full)
    p.play()
    p.put(few)
    assert p.away() == {'f0'} | live and 'other_saves' not in p.state()
    # The game itself starts anew in the same place: the app saw it, so it is the same save.
    p = Place()
    p.put(full)
    fresh = p.bench.dir / 'fresh'
    fresh.write_bytes(few)
    assert p.play(won, ['copy', fresh, p.bench.save / 'a.dat'], ['commit', p.bench.save], ['wait', .3])[0] == all_of | live
    # The last commit just before the end, and a session that never ended (the state is as the commit before left it).
    p = Place()
    p.put(few)
    more = p.bench.dir / 'more'
    more.write_bytes(data('f0', 'f1', things=3))
    shown, told = p.play(['pace', 60, 60, 60, 60, 600], ['copy', more, p.bench.save / 'a.dat'], ['commit', p.bench.save])
    assert shown == {'f0', 'f1', 'day1'} and p.items['ten'][4] == '3'
    (p.bench.save / 'a.dat').write_bytes(data('f0', 'f1', 'f2', things=4))
    assert p.away() == {'f0', 'f1', 'f2', 'day1'} and p.items['ten'][4] == '4'

    # A copy with the old times and the old size is another save all the same.
    p = Place()
    p.put(data('f1', note='x'))
    p.play()
    old = (p.bench.save / 'a.dat').stat()
    p.put(data('f2', note='x'))
    os.utime(p.bench.save / 'a.dat', ns=(old.st_atime_ns, old.st_mtime_ns))
    assert (p.bench.save / 'a.dat').stat().st_size == old.st_size and p.away() == {'f1', 'f2', 'day1'}, 'read again (and too little to tell it from the first)'

    # A state of before the saves were told apart: nothing in it is taken for another save's.
    p = Place()
    p.put(full)
    p.play(won, ['wait', .1])
    state = p.state()
    del state['save_ids']
    p.bench.state_file.write_text(json.dumps({**state, 'save_mark': 'OLD'}))
    p.put(few)
    assert p.away() == all_of | live
    # A broken state: the menu leaves it, the next start puts it right from the save. The other save's is not touched.
    p = Place()
    p.put(full), p.put(few, own=True)
    p.play(), p.play(own=True)
    p.bench.state_file.write_text('{"format": 1, "achi')
    assert p.away() == set() and p.changed == 0 and p.play()[0] == all_of | {'day1'} and p.away(own=True) == {'f0', 'day1'}
    assert p.bench.state_file.with_name(p.bench.state_file.name + '.bad').exists()

    # Without a reader for the save: what the game left is known by its bytes alone, and nothing is ever hidden for less.
    p = Place()
    (p.bench.dir / 'lists' / f'{KNIGHT}.json').unlink()
    p.put(full)
    assert p.play(won, ['wait', .1])[0] == {'won'}
    p.put(few)
    assert p.away() == {'won'}
    p.put(None)
    assert p.away() == set()
    p.put(full)
    assert p.away() == {'won'}


def waiting(program, work):
    """Those that count only in a save that has another achievement too: alone, in two saves, together."""
    assert UNTIL
    for (title, name), until in UNTIL.items():
        game = games[title]
        rule, other = (next(a['rule'] for a in game['achievements'] if a['id'] == i) for i in (name, until))
        only, begun = hash_save(game, rule), hash_save(game, other)
        cut = begun.index(struct.pack('<II', 0x11111111, 5))
        both = begun[:cut] + only[cut:cut + 16] + begun[cut:]
        for saves, met in (([only], set()), ([only, begun], {until}), ([begun, only], {until}), ([only, both], {until, name})):
            bench = Bench(work, title, game)
            for file, data in zip(game['save_files'], saves):
                bench.write(file, data)
            run(program, [*bench.begin(), ['end']])
            assert set(bench.earned()) & {name, until} == met, (name, met, bench.earned())
        # The other one is earned already, and only then the save of a new beginning comes.
        bench = Bench(work, title, game)
        bench.write(game['save_files'][0], begun)
        run(program, [*bench.begin(), ['end']])
        bench.write(game['save_files'][1], only)
        run(program, [*bench.begin(), ['end']])
        assert until in bench.earned() and name not in bench.earned()
        bench.write(game['save_files'][0], both)
        run(program, [*bench.begin(), ['end']])
        assert name in bench.earned()


def counting_up(poke, value, width='<I'):
    """The looks at a value that comes up from nothing, as a loaded save does, and then goes on counting."""
    at = lambda v: ['poke', poke, struct.pack(width, v).hex()]
    return [at(0), ['looks', 12], at(value), ['looks', 5], at(value + 1), ['looks', 5], at(value), ['looks', 5], at(value + 1), ['looks', 70]]


def cheats(program, work):
    game = {'title_id': KNIGHT, 'name': 'Cheats', 'reader': 'json', 'save_files': ['a.dat'], 'achievements': [
        {'id': 'old', 'name': 'Old', 'rule': {'type': 'flag', 'path': 'old'}},
        {'id': 'rich', 'name': 'Rich', 'rule': {'type': 'flag', 'path': 'coins', 'target': 100}},
        {'id': 'hours1', 'name': 'An hour', 'rule': {'type': 'playtime_hours', 'target': 1}}]}
    reports = {'title_id': KNIGHT, 'name': 'Cheats', 'achievements': [
        {'id': 'won', 'name': 'Won', 'confirmed': True, 'rule': {'type': 'report', 'event': 'finish'}}, {'id': 'won2', 'name': 'Won', 'confirmed': True, 'rule': {'type': 'report', 'event': 'finish', 'target': 2}},
        {'id': 'skill', 'name': 'Skill', 'rule': {'type': 'report', 'event': 'finish', 'cheats_help': False}}]}
    bench = Bench(work, KNIGHT, game, reports)
    save = bench.write('a.dat', b'{"old": true}')
    rich = bench.dir / 'rich'
    rich.write_bytes(b'{"old": true, "coins": 500}')
    (bench.dir / 'packs').mkdir()
    (bench.dir / f'packs/{KNIGHT}.txt').write_text(f'game {KNIGHT} Cheats\na coins | Coins | x\na more | More | x\nbuild 0011223344556677\nc coins | u32 main >= 5\nc more | u32 main >= 9\n')

    def session(on, *commands, later=False):
        places, begin = bench.begin(seconds=7200)
        return run(program, [['mempace', .002, 0, 60], ['poke', '10000000', '00000000'], ['cheats', int(on)], [*places, bench.dir / 'packs', '', bench.dir / 'confirmed'],
                             [*begin, 'memory'], *([['wait', .1], ['cheats', 1]] if later else []), *commands, ['wait', .3], ['stop'], ['end'], ['events', 'x'], ['list', 'x']])
    out = session(False, *counting_up('10000000', 5))
    assert set(bench.earned()) == {'old', 'hours1', 'homenx:coins'} and 'cheats' not in bench.state()
    assert [r[1:] for r in rows(out, 'group')] == [['confirmed', '5', '2', '20', '50', '0'], ['unconfirmed', '3', '1', '10', '30', '0']] # ('skill' is ours, and nobody has seen it)
    # A cheat goes on after the start: from there on nothing is unlocked, the title remembers it.
    out = session(False, ['copy', rich, save], ['commit', bench.save], ['report', 'finish', '80'], *counting_up('10000000', 9), later=True)
    state = bench.state()
    assert len(bench.earned()) == 3 and not rows(out, 'event') and abs(state['cheats']['first'] - time.time()) < 300 and state['cheats']['sessions'] == 1
    # The next session without: all of it, marked, outside the counts. A rule that is confirmed changes its group.
    rule = state['achievements']['homenx:coins']['rule']
    (bench.dir / 'confirmed').write_text(json.dumps({'version': 1, 'confirmed': {KNIGHT: {'homenx:coins': {'rule': rule, 'builds': ['0011223344556677']}, 'homenx:more': {'rule': 'another'}}}}))
    out = session(False, ['report', 'finish', '80'], *counting_up('10000000', 9))
    earned, items = bench.earned(), {r[1]: r for r in rows(out, 'item')}
    assert set(earned) == {'old', 'hours1', 'homenx:coins', 'rich', 'won', 'skill', 'homenx:more'} and bench.state()['cheats'] == state['cheats'], earned
    assert {i for i, k in earned.items() if k.get('after_cheats')} == {'rich', 'won', 'homenx:more'} == {i for i, r in items.items() if r[11] == '1'}
    assert [r[1:] for r in rows(out, 'group')] == [['confirmed', '6', '3', '30', '60', '3'], ['unconfirmed', '2', '1', '10', '20', '3']]
    assert items['homenx:coins'][10] == 'confirmed' and items['homenx:more'][10] == 'unconfirmed'
    # A newer confirmed.json beside the state takes the place of the app's; one for another build does not fit.
    (bench.dir / 'state/confirmed.json').write_text(json.dumps({'version': 2, 'confirmed': {KNIGHT: {'homenx:coins': {'rule': rule, 'builds': ['FF']}}}}))
    assert {r[1]: r[10] for r in rows(session(False), 'item')}['homenx:coins'] == 'unconfirmed'
    # A cheat from the first session on: what the save has before the game runs was earned without, what it has after is not.
    fresh = Bench(work, KNIGHT, game, reports)
    save = fresh.write('a.dat', b'{"old": true}')
    out = run(program, [['cheats', 1], *fresh.begin(seconds=7200), ['events', 'start'], ['copy', rich, save], ['commit', fresh.save], ['report', 'finish', '80'], ['wait', .3], ['end'], ['events', 'end']])
    assert set(fresh.earned()) == {'old', 'hours1'} and not [k for k in fresh.earned().values() if 'after_cheats' in k] and {r[0] for r in rows(out, 'event')} == {'start'}
    out = run(program, [['cheats', 1], *fresh.begin(), ['wait', .2], ['end']]) # not in the second one
    assert set(fresh.earned()) == {'old', 'hours1'} and fresh.state()['cheats']['sessions'] == 2
    run(program, [*fresh.begin(), ['report', 'finish', '80'], ['wait', .1], ['end']])
    assert {i: k.get('after_cheats', False) for i, k in fresh.earned().items()} == {'old': False, 'hours1': False, 'rich': True, 'won': True, 'skill': False}


def msgpack(value):
    if value is None or isinstance(value, bool):
        return {None: b'\xc0', False: b'\xc2', True: b'\xc3'}[value]
    if isinstance(value, int):
        return bytes([value]) if 0 <= value < 128 else b'\xd3' + struct.pack('>q', value)
    if isinstance(value, float):
        return b'\xcb' + struct.pack('>d', value)
    if isinstance(value, str):
        return b'\xda' + struct.pack('>H', len(value.encode())) + value.encode()
    if isinstance(value, list):
        return b'\xdc' + struct.pack('>H', len(value)) + b''.join(map(msgpack, value))
    return b'\xde' + struct.pack('>H', len(value)) + b''.join(msgpack(k) + msgpack(v) for k, v in value.items())


def report(event, **fields):
    return ['report', event, msgpack(fields).hex()]


def our_reports(program, work):
    """Our lists that go by play reports, on reports with the fields that the games' own had in our logs."""
    def after(title, *sessions):
        bench = Bench(work, title, None, own[title])
        for commands in sessions:
            run(program, [*bench.begin(), *commands, ['end']])
        return {i[7:] for i in bench.earned()}, {i[7:]: k for i, k in bench.state()['achievements'].items()}
    kart = '0400C3F00006E000'

    def race(rank=23, **more):
        return report('game_repo_race_finalize', **{'Class': 2, 'CoinNum': 13, 'CourseName': 'Race_FirstCircuit_A_00', 'IsRetire': False, 'IsSpectator': False,
                                                    'ModeType': 1, 'Rank': rank, 'ViewIndex': 0, **more})
    whole = lambda crash=1, drifts=(0, 0, 0): {'CrashCount': crash, **{f'DriftCountLevel{i + 1}': n for i, n in enumerate(drifts)}}
    assert after(kart, [race(17, CoinNum=17), race(10, **whole())])[0] == {'first_race'}
    assert after(kart, [race(3)])[0] == {'first_race'} and after(kart, [race(2)])[0] == {'first_race', 'top_three'}
    assert after(kart, [race(0, CoinNum=20)])[0] == {'first_race', 'top_three', 'first_win', 'coins_20'}
    assert after(kart, [race(5, **whole(0, (3, 2, 1)))])[0] == {'first_race', 'no_crash', 'drift_3'}
    assert after(kart, [race(0, **whole(0))])[0] == {'first_race', 'top_three', 'first_win', 'no_crash', 'no_crash_win'}
    assert after(kart, [race(0, **{field: value}, **whole(0, (9, 9, 9))) for field, value in
                        (('ModeType', 0), ('ModeType', 2), ('IsRetire', True), ('IsSpectator', True), ('ViewIndex', 1))])[0] == set()
    # Different courses and sums go on over sessions; the same course again is nothing new.
    part = [race(0, CourseName=f'Course_{i}') for i in (1, 2, 3, 3, 3, 2)]
    earned, known = after(kart, part, part, [race(0, CourseName='Course_4')])
    assert 'courses_5' not in earned and known['courses_5']['value'] == 4 and known['courses_5']['seen'] == [f'Course_{i}' for i in (1, 2, 3, 4)]
    assert known['coins_500']['value'] == 13 * 13 and 'ten_wins' in earned
    earned, known = after(kart, part, [race(0, CourseName=f'Course_{i}') for i in (4, 5)])
    assert 'courses_5' in earned and 'seen' not in known['courses_5']
    earned, known = after(kart, [race(0, CourseName=f'Course_{i % 15}', CoinNum=20, **whole(0, (1, 1, 1))) for i in range(50)])
    assert earned == {a['id'][7:] for a in own[kart]['achievements'] if a['rule']['type'] == 'report'}, known

    resort = '04008E001F098000'

    def played(sports='Skateboard', reason='EndSports', bonuses=(), points=1200, seconds=310, guest=False):
        return [report('sports_end_common', EndReason=reason, PlayTime=seconds, Sports=sports, UserNum=1),
                report('sports_end_common_by_user', EndReason=reason, EarnedSpoccoPoint=points, IsGuest=guest, ObtainedRewardBonuses=list(bonuses), Result='None', Sports=sports)]
    assert after(resort, played(bonuses=('PlayBonus', 'DailyBonus')))[0] == {'play_1', 'skate_1', 'daily_1'}
    assert after(resort, played('Golf', points=9999), played('Golf', 'StartOver', ('DailyBonus',), 9000, 9000))[0] == {'play_1'}
    earned, known = after(resort, [*played('Golf', guest=True, bonuses=('DailyBonus',)), *played('Tennis')], played('Bowling'))
    assert earned == {'play_1', 'sports_3'} and known['points_10000']['value'] == 2400 and known['hour']['value'] == 930
    # (200 rounds at once: what waits is limited, so some at a time)
    earned, known = after(resort, *[[c for i in range(50) for c in played(('Skateboard', 'Golf', 'Tennis')[i % 3], bonuses=('DailyBonus',))] for _ in range(4)])
    assert earned == {a['id'][7:] for a in own[resort]['achievements']}, known


def real_lists(program, work):
    """The lists as they ship: ours and TrophyNX's, by any version's title ID, and Load's time."""
    commands = [['places', fetched / 'trophynx', own_lists or '-', work / 'none', '']]
    for title in dict.fromkeys([*games, *own]):
        commands.append(['list', title, USER, title[:13] + '800'])
    out = run(program, commands)
    heads = {r[0]: r for r in rows(out, 'list')}
    for title in heads: # (a game can have a list of both)
        assert int(heads[title][2]) == sum(len(of[title]['achievements']) for of in (games, own) if title in of), title
    items = rows(out, 'item')
    assert all(r[3] == '0' for r in items)
    # TrophyNX's are taken as proven; each of ours says whether it is, and by what.
    ours = {(t, a['id']): a for t, g in own.items() for a in g['achievements']}
    assert all(isinstance(a.get('confirmed'), bool) and a['confirmed'] == bool(a.get('evidence')) for a in ours.values())
    assert all((r[10] == 'confirmed') == ((r[0], r[1]) not in ours or ours[r[0], r[1]]['confirmed']) for r in items)
    reasons = {}
    for r in items:
        reasons[r[9]] = reasons.get(r[9], 0) + 1
    if not own:
        return reasons, max(float(h[6]) for h in heads.values())
    # An adventure game: what takes several things takes them in one save.
    bench = Bench(work, '0400486024DEC000', None, own['0400486024DEC000'])
    rule = next(a['rule'] for a in own[bench.title]['achievements'] if a['id'] == 'medals_all')
    for slot, part in enumerate((rule['names'][:3], rule['names'][3:])):
        bench.write(f'slot_{slot:02}/progress.sav', hash_save(own[bench.title], {**rule, 'names': part, 'target': 3}))
    run(program, [*bench.begin(), ['end']])
    assert set(bench.earned()) == {f'medal_{m}' for m in ('light', 'forest', 'fire', 'water', 'shadow', 'spirit')} and bench.state()['achievements']['medals_all']['value'] == 3
    # The same for ours of "all": halves in two saves are not enough, one whole save is.
    for title in ('01007EF00011E000', '01008CF01BAAC000', '040074A01BF12000'):
        game = own[title]
        rule = next(a['rule'] for a in game['achievements'] if a['id'] == 'everything')
        make = (lambda r: typed_save(game['gamedata'], tree_save(r))) if 'gamedata' in game else lambda r: (binary_save if game['reader'] == 'binary_le' else hash_save)(game, r)
        halves = [make({**rule, 'rules': rule['rules'][i::2]}) for i in (0, 1)]
        for saves, met in ((halves, False), ([halves[0], make(rule)], True)):
            bench = Bench(work, title, None, game)
            for file, data in zip(game['save_files'], saves):
                bench.write(file, data)
            run(program, [*bench.begin(), ['end']])
            assert ('everything' in bench.earned()) == met, (title, met)
    our_reports(program, work)
    return reasons, max(float(h[6]) for h in heads.values())


def sharing(program, work):
    """What a session notes for the server that counts who earned what is not confirmed yet (sharing_queue.h), and the server's table."""
    title, build = '0100000000AAA000', '0011223344556677'
    always = {'type': 'flag', 'path': 'version'}
    lists = {'title_id': title, 'name': 'Shared', 'reader': 'json', 'save_files': ['a.dat'], 'achievements': [
        {'id': 'proven', 'name': 'x', 'confirmed': True, 'rule': {'type': 'flag', 'path': 'boss'}}, {'id': 'boss', 'name': 'x', 'rule': {'type': 'flag', 'path': 'boss'}},
        {'id': 'old', 'name': 'x', 'rule': {'type': 'flag', 'path': 'old'}}, {'id': 'always', 'name': 'x', 'rule': always},
        {'id': 'won', 'name': 'x', 'rule': {'type': 'report', 'event': 'finish', 'field': 'Rank', 'value': 0}}, {'id': 'any', 'name': 'x', 'rule': {'type': 'report', 'event': 'finish'}},
        {'id': 'long', 'name': 'x', 'rule': {'type': 'playtime_hours', 'target': 0.00001}}]}
    pack = f'game {title} Shared\na coins | Coins | x\nbuild {build}\nc coins | u32 main >= 100\n'
    before, after = b'{"version": 3, "old": true, "coins": 1}', b'{"version": 3, "old": true, "boss": true}'

    class Player:
        def __init__(self, first=before):
            self.bench = Bench(work, title, None, lists)
            (self.bench.dir / 'packs').mkdir()
            (self.bench.dir / f'packs/{title}.txt').write_text(pack)
            if first:
                self.bench.write('a.dat', first)
            self.after = self.bench.dir / 'after'
            self.after.write_bytes(after)

        def play(self, *commands, share='1', cheats=0, build=build):
            commands = [c for part in commands for c in (part if isinstance(part[0], list) else [part])]
            begin = self.bench.begin(build=build + '0' * 24)
            run(program, [['mempace', .002, 0, 60], ['poke', '10000000', '00000000'], ['cheats', cheats], *([['share', share]] if share else []),
                          [*begin[0], self.bench.dir / 'packs'], [*begin[1], 'memory'], ['wait', .3], *commands, ['wait', .3], ['stop'], ['end']])
            queue = self.bench.dir / 'state/sharing.txt'
            lines = [line.split(' ') for line in queue.read_text().split('\n') if line] if queue.exists() else []
            known = self.bench.state()['achievements']
            assert all(line[0] == title and line[2] == known[line[1]]['rule'] and line[3] == build for line in lines)
            return [line[1] for line in lines]

        def save(self, data=None):
            if data is not None:
                self.after.write_bytes(data)
            return [['copy', self.after, self.bench.save / 'a.dat'], ['commit', self.bench.save], ['wait', .3]]
    lose, win = report('finish', Rank=3), report('finish', Rank=0)
    at = lambda v: ['poke', '10000000', struct.pack('<I', v).hex()]
    crossing = [at(98), ['looks', 75], at(99), ['looks', 10], at(100), ['looks', 60]]
    # Seen going from not earned to earned while playing: a save, a report, a value in memory. Not what was there at the
    # first look, not a rule that is always true, not what is proven, not the play time.
    player = Player()
    assert player.play(player.save(), lose, win, crossing) == ['boss', 'won', 'homenx:coins']
    assert set(player.bench.earned()) == {'proven', 'boss', 'old', 'always', 'won', 'any', 'long', 'homenx:coins'}
    assert all('open' not in k for k in player.bench.earned().values())
    assert player.play(player.save(before), player.save(after), lose, win, crossing) == ['boss', 'won', 'homenx:coins'], 'each once'
    # Without a save at the first look: a rule that is always true is unlocked with the first save there is, and is not sent.
    player = Player(first=None)
    player.bench.save.mkdir(parents=True)
    assert player.play(player.save(before)) == [] and {'always', 'old'} <= set(player.bench.earned()) and not player.bench.earned()['always']['existing']
    assert player.play(player.save(after)) == ['boss']
    # The first report there is says it at once: nobody saw it not hold.
    player = Player()
    assert player.play(win) == [] and 'won' in player.bench.earned()
    # The save changed while the game did not run (one copied in, say).
    player = Player()
    assert player.play(['wait', .1]) == [] and player.bench.state()['achievements']['boss']['open'].endswith(' ' + build)
    player.bench.write('a.dat', after)
    assert player.play(['wait', .1]) == [] and 'boss' in player.bench.earned()
    # Another build of the game, or another rule, since it was seen not to hold: looked at anew.
    player = Player()
    player.play(['wait', .1])
    assert player.play(player.save(), build='8899AABBCCDDEEFF') == [] and 'boss' in player.bench.earned()
    # A loaded save brings a value that is past its goal, and it goes on counting: earned, but not seen being earned.
    player = Player()
    assert player.play(*counting_up('10000000', 500)) == [] and 'homenx:coins' in player.bench.earned()
    # Cheats, ever; mods; turned off.
    player = Player()
    assert player.play(player.save(), lose, win, cheats=1) == [] and player.play(player.save(before), player.save(after), lose, win) == [] and 'won' in player.bench.earned()
    player = Player()
    assert player.play(player.save(), lose, win, share='modified') == [] and 'boss' in player.bench.earned()
    player = Player()
    assert player.play(player.save(), lose, win, share='') == [] and 'boss' in player.bench.earned()



def packs(program, work):
    """The trophy packs a player took (pack_lists.h): beside the game's lists, never in their place, and not confirmed until theirs says so."""
    title, build = '0100000000AAB000', '0011223344556677'
    ach = lambda id, path: {'id': id, 'name': id.title(), 'desc': 'x', 'points': 10, 'rule': {'type': 'flag', 'path': path}}
    read = {'reader': 'json', 'save_files': ['a.dat']}
    ours = {'title_id': title, 'name': 'Ours', **read, 'achievements': [ach('boss', 'boss')]}

    def bench_with(own_list, packs, order=None):
        bench = Bench(work, title, None, own_list)
        for code, extra in packs.items():
            folder = bench.dir / 'state/packs' / code
            folder.mkdir(parents=True)
            (folder / f'{title}.json').write_text(json.dumps({'title_id': title, 'name': f'Pack {code}', **read, 'achievements': [ach('boss', 'boss'), ach('coins', 'coins')], **extra}))
        (bench.dir / 'state/packs/order.txt').write_text(''.join(f'{code} 1 1 0 0\n' for code in order or packs))
        bench.write('a.dat', b'{"boss": false}')
        (bench.dir / 'after').write_bytes(b'{"boss": true}')
        return bench

    def play(bench, *before):
        done = run(program, [['share', '1'], *before, *bench.begin(build=build + '0' * 24), ['wait', .3], ['copy', bench.dir / 'after', bench.save / 'a.dat'], ['commit', bench.save],
                             ['wait', .5], ['stop'], ['end'], ['list', 'x', USER, title]])
        return {r[1]: r for r in rows(done, 'item')}, rows(done, 'list')[0]
    queue = lambda bench, name: [line.split(' ')[1] for line in (bench.dir / 'state' / name).read_text().split('\n') if line] if (bench.dir / 'state' / name).exists() else []

    # The same ID in our list and in two packs: three achievements. What packs unlock goes to their own server, and is not confirmed.
    bench = bench_with(ours, {'K7Q2': {}, 'Z9Z9': {}})
    items, head = play(bench)
    assert set(items) == {'boss', *(f'pack:{code}:{id}' for code in ('K7Q2', 'Z9Z9') for id in ('boss', 'coins'))} and head[1] == 'Ours', (items, head)
    assert set(bench.earned()) == {'boss', 'pack:K7Q2:boss', 'pack:Z9Z9:boss'}
    assert all(items[f'pack:{code}:boss'][10] == 'unconfirmed' and bench.earned()[f'pack:{code}:boss']['origin'] == 'pack' for code in ('K7Q2', 'Z9Z9'))
    assert queue(bench, 'sharing.txt') == ['boss'] and queue(bench, 'packs/sharing.txt') == ['pack:K7Q2:boss', 'pack:Z9Z9:boss']
    # Confirmed for this rule and this build, by the pack's own list. The app's list cannot name a pack's, nor one pack another's.
    rule = items['pack:K7Q2:boss'][12]
    confirmed = lambda **more: json.dumps({'version': 2, 'confirmed': {title: {'boss': {'rule': rule, 'builds': [build], **more}, 'pack:Z9Z9:boss': {'rule': rule, 'builds': [build]}}}})
    state = lambda text: ((bench.dir / 'state/packs/K7Q2/confirmed.json').write_text(text), {r[1]: r[10] for r in rows(run(program, [bench.places(), ['list', 'x', USER, title]]), 'item')})[1]
    assert state(confirmed()) == {**{i: 'unconfirmed' for i in items}, 'pack:K7Q2:boss': 'confirmed'}
    for text in (confirmed(rule='0' * 16), confirmed(builds=['8899AABBCCDDEEFF']), confirmed(builds=[]), confirmed()[:40], ''):
        assert set(state(text).values()) == {'unconfirmed'}, text
    # Removed: gone from the list, kept in the records.
    (bench.dir / 'state/packs/order.txt').write_text('')
    assert {r[1] for r in rows(run(program, [bench.places(), ['list', 'x', USER, title]]), 'item')} == {'boss'} and 'pack:K7Q2:boss' in bench.earned()
    # A pack alone, for a game without a list.
    bench = bench_with(None, {'K7Q2': {}})
    items, head = play(bench)
    assert set(bench.earned()) == {'pack:K7Q2:boss'} and head[1] == 'Pack K7Q2'
    # One that reads the save in another way than what is there before it says so, and the others go on.
    bench = bench_with(ours, {'K7Q2': {'save_files': ['b.dat']}, 'Z9Z9': {}})
    items, _ = play(bench)
    assert set(bench.earned()) == {'boss', 'pack:Z9Z9:boss'} and 'another way' in items['pack:K7Q2:boss'][9], items['pack:K7Q2:boss']
    # Rules a pack may not have are not taken from one, whatever put them there; nor what is no code.
    bench = bench_with(ours, {'K7Q2': {'achievements': [{**ach('mem', 'x'), 'rule': {'type': 'memory', 'builds': {build: 'main+10'}, 'cmp': '>=', 'value': 1}},
        {**ach('rep', 'x'), 'rule': {'type': 'report', 'event': 'x'}}, {**ach('hours', 'x'), 'rule': {'type': 'playtime_hours', 'target': 0.00001}}]}, 'QQQA': {}}, ['K7Q2', 'QQQA', '../x'])
    assert set(play(bench)[0]) == {'boss'}
    # Too much work: the packs rest, also in the next session, and ours go on.
    bench = bench_with(ours, {'K7Q2': {}})
    play(bench, ['packwork', '0'])
    assert (bench.dir / 'state/packs/K7Q2/slow').exists() and 'too long' in play(bench)[0]['pack:K7Q2:coins'][9]
    assert 'boss' in bench.earned()


def fetched_later(program, work):
    """An update takes the lists out of the app, and the console fetches the same ones: what was earned stays as it was, before, meanwhile and after."""
    title, build = '0100000000AAC000', '0011223344556677'
    read = {'title_id': title, 'reader': 'json', 'save_files': ['a.dat']}
    theirs = {**read, 'name': 'Theirs', 'achievements': [{'id': i, 'name': i, 'rule': {'type': 'flag', 'path': i}} for i in ('old', 'boss', 'never')]}
    mine = {'title_id': title, 'name': 'Ours', 'achievements': [{'id': 'won', 'name': 'won', 'rule': {'type': 'report', 'event': 'finish'}}, {'id': 'lost', 'name': 'lost', 'rule': {'type': 'report', 'event': 'lose'}}]}
    pack = f'game {title} Theirs\na coins | Coins | x\na more | More | x\nbuild {build}\nc coins | u32 main >= 100\nc more | u32 main >= 200\n'
    bench = Bench(work, title, theirs, mine)
    bench.write('a.dat', b'{"old": true}')
    (bench.dir / 'after').write_bytes(b'{"old": true, "boss": true}')
    (bench.dir / 'packs').mkdir()
    (bench.dir / f'packs/{title}.txt').write_text(pack)
    at = lambda v: ['poke', '10000000', struct.pack('<I', v).hex()]
    crossing = [at(98), ['looks', 75], at(99), ['looks', 10], at(100), ['looks', 60]]
    none, state = bench.dir / 'none', bench.dir / 'state'
    lists = lambda theirs, ours, packs: ['places', theirs, ours, state, bench.dir / 'album', packs, none, bench.dir / 'confirmed.json']
    bundled, gone = lists(bench.dir / 'lists', bench.dir / 'own', bench.dir / 'packs'), lists(none, none, none)
    begin = ['begin', USER, title, bench.save_root, '', '', '', build + '0' * 24, 'memory']
    run(program, [['mempace', .002, 0, 60], at(0), bundled, begin, ['wait', .3], ['copy', bench.dir / 'after', bench.save / 'a.dat'], ['commit', bench.save], ['wait', .3],
                  report('finish', Rank=0), *crossing, ['wait', .3], ['stop'], ['end']])
    assert set(bench.earned()) == {'old', 'boss', 'won', 'homenx:coins'}, bench.earned()
    known = bench.earned()['homenx:coins']
    (bench.dir / 'confirmed.json').write_text(json.dumps({'version': 1, 'confirmed': {title: {'homenx:coins': {'rule': known['rule'], 'builds': [known['build'][:16]]}}}}))
    shown = lambda places: {r[1]: r[2:] for r in rows(run(program, [places, ['list', 'x', USER, title]]), 'item')}
    before, record = shown(bundled), bench.state_file.read_bytes()
    assert before['homenx:coins'][8] == 'confirmed' and before['homenx:more'][8] == 'unconfirmed' and int(before['boss'][11]) > 0, before
    # The update, and the console is offline: nothing is shown, a session and the menu's look change nothing of the record.
    assert shown(gone) == {}
    run(program, [gone, begin, ['wait', .1], ['stop'], ['end'], ['away', 'x', bench.save_root, '', '']])
    assert bench.state_file.read_bytes() == record
    # They come, first only some of them (another project's host has a bad day), then all, into the folders the app names.
    for name, source in (('trophynx', 'lists'), ('homenx', 'packs')):
        (state / 'fetched' / name).mkdir(parents=True)
        for file in (bench.dir / source).iterdir():
            (state / 'fetched' / name / file.name).write_bytes(file.read_bytes())
        there = lists(state / 'fetched/trophynx', none, state / 'fetched/homenx')
        run(program, [there, ['away', 'x', bench.save_root, '', ''], begin, ['wait', .2], ['stop'], ['end']])
        now = shown(there)
        assert now == {i: before[i] for i in now} and 'boss' in now, (now, before)
    assert set(now) == {'old', 'boss', 'never', 'homenx:coins', 'homenx:more'}
    # (and ours, when they are there again: in the app, or later as a pack of its own)
    assert shown(lists(state / 'fetched/trophynx', bench.dir / 'own', state / 'fetched/homenx')) == before
    assert {i: k for i, k in bench.earned().items()} == {i: k for i, k in json.loads(record)['achievements'].items() if 'earned' in k}


def broken(program, work):
    """Cut, garbled and random files for every reader."""
    commands, watched = [], []
    for title, game in games.items():
        if not game['reader']:
            continue
        rule = next(a['rule'] for a in game['achievements'] if a['rule']['type'] in SAVE)
        name = file_of(game, rule)
        if game['reader'] in ('binary_le', 'gamedata_hash', 'totk_progress'):
            good = (binary_save if game['reader'] == 'binary_le' else hash_save)(game, rule)
        elif game['reader'] == 'byml':
            good = byml(tree_save(rule))
        elif game['reader'] == 'lua':
            good = deflated(b'return ' + lua(tree_save(rule)).encode())
        else:
            good = json.dumps(tree_save(rule)).encode()
            head = {'gvas': b'GVAS' + struct.pack('<III', 2, 522, 1008), 'nrbf': bytes([0, 1, 0, 0, 0, 255, 255, 255, 255, 1, 0, 0, 0, 0, 0, 0, 0]),
                    'sgb': b'SGB1' + bytes(12)}.get(game['reader'], b'')
            good = head + good
        key = game.get('xor_key', '').encode()
        if key:
            good = bytes(b ^ key[i % len(key)] for i, b in enumerate(good))
        for i in range(24):
            data = bytearray(good)
            if i % 3 == 0:
                data = data[:rng.randrange(len(data) + 1)]
            elif i % 3 == 1:
                for _ in range(rng.choice([1, 4, 40])):
                    data[rng.randrange(min(len(data), 400) if rng.random() < .5 else len(data))] = rng.randrange(256)
            else:
                data = bytearray(good[:rng.choice([0, 2, 4])] + rng.randbytes(rng.choice([1, 100, 5000])))
            bench = Bench(work, title, game)
            bench.write(name, bytes(data))
            if game.get('key_file'):
                (bench.dir / 'state/keys').mkdir(parents=True)
                (bench.dir / 'state/keys' / game['key_file']).write_text('0' * 32)
            commands += [*bench.begin(), ['end']]
            watched.append((bench, i, bytes(data), name, game['reader']))
    run(program, commands)
    for bench, i, data, name, reader in watched:
        assert (bench.save / name).read_bytes() == data
        assert i % 3 != 2 or reader in ('binary_le', 'gamemaker', 'xml', 'deltarune') or not [k for k in bench.earned().values() if k['source'] == 'save'], (bench.title, bench.earned())
    return len(watched)


def storm(program, work):
    """The save is rewritten and committed all the time, half of it now and then, from three threads."""
    game = {'title_id': KNIGHT, 'name': 'Storm', 'reader': 'json', 'save_files': ['a.dat'], 'achievements': [
        {'id': 'never', 'name': 'Never', 'rule': {'type': 'flag', 'path': 'zz'}},
        {'id': 'many', 'name': 'Many', 'rule': {'type': 'count', 'path': 'list[*]', 'target': 2000}}]}
    reports = {'title_id': KNIGHT, 'name': 'Storm', 'achievements': [
        {'id': 'n', 'name': 'N', 'rule': {'type': 'report', 'event': 'storm_event', 'field': 'N', 'value': 1, 'target': 5}}]}
    bench = Bench(work, KNIGHT, game, reports)
    bench.write('a.dat', b'{}')
    whole = bench.dir / 'whole'
    whole.write_text(json.dumps({'list': [1] * 2000, 'zz': 0}))
    packs = bench.dir / 'packs'
    packs.mkdir()
    (packs / f'{KNIGHT}.txt').write_text(f'game {KNIGHT} Storm\na coins | Coins | x\na off | Off | x\nbuild 0011223344556677\nc coins | u32 [main+8]+4 >= 5\nc off | u32 heap >= 5\n')
    places, begin = bench.begin()
    run(program, [['mempace', .001, 0, 1], ['poke', '10000008', struct.pack('<Q', 0x50000000).hex()], ['poke', '50000004', '05000000'],
                  [*places, packs], [*begin, 'memory'], ['storm', 2, bench.save, 'a.dat', whole], ['copy', whole, bench.save / 'a.dat'], ['commit', bench.save], ['stop'], ['end']])
    known = bench.state()['achievements']
    assert 'earned' in known['many'] and 'earned' not in known['never'] and known['n']['source'] == 'report'
    assert 'earned' not in known['homenx:coins'] and 'earned' not in known['homenx:off'], 'a value that never was below the goal is not believed'


def cost(program, work):
    """The time of one look at a big save of each kind (as in its log line), without sanitizers."""
    cases = []
    for title, size in (('01007EF00011E000', 1_020_648), ('0100F2C0115B6000', 2_307_656)):
        rule = games[title]['achievements'][0]['rule']
        data = hash_save(games[title], rule)
        cut = data.index(struct.pack('<II', 0x11111111, 5))
        filler = b''.join(struct.pack('<II', 0x33330000 + i, i) for i in range((size - len(data)) // 8))
        cases.append((title, file_of(games[title], rule), data[:cut] + filler + data[cut:]))
    tree = {'ShineData': [{'IsGet': i % 2 == 0, 'Name': f'shine_{i}', 'Hint': i} for i in range(1200)], 'World': [{'x': i, 'y': [i] * 40} for i in range(500)]}
    cases.append(('0100000000010000', 'File0.bin', byml(tree)))
    tree = {'playerData': {f'thing{i}': i for i in range(6000)}, 'sceneData': [{'id': f'item_{i}', 'on': True, 'scene': 'Crossroads_01'} for i in range(12000)]}
    cases.append((KNIGHT, 'user1.dat', json.dumps(tree).encode()))
    lines = []
    for title, name, data in cases:
        bench = Bench(work, title, games[title])
        bench.write(name, data)
        out = run(program, [*bench.begin(), ['end']])
        line = next(l for l in out.stderr.split('\n') if ' save when=start' in l)
        lines.append(f'{games[title]["name"]} ({games[title]["reader"]}, {len(data) / 1e6:.1f} MB): ' + ' '.join(p for p in line.split() if 'ms=' in p))
    return lines


NOWHERE = ['places', '-', '-', '-', '']


def chain(text):
    """A cheat's address: region, then the offsets, a pointer read between two of them."""
    depth = len(text) - len(text.lstrip('['))
    region = re.match(r'main|heap|alias', text[depth:])[0]
    parts = text[depth + len(region):].split(']')
    assert len(parts) == depth + 1, text
    return region, [sum(int(sign + digits, 16) for sign, digits in re.findall(r'([+-])(?:0x)?([0-9A-Fa-f]+)', part)) for part in parts]


def memory_rules():
    """title: {build: {id: [(type, address, low, high)]}}, from the packs and the drafts."""
    rules, names = {}, {}
    for path in (fetched / 'homenx').glob('*.txt'):
        for line in path.read_text('utf8').split('\n'):
            word, _, rest = line.partition(' ')
            if word == 'a':
                names.setdefault(path.stem, []).append('homenx:' + rest.split('|')[0].strip())
            elif word == 'build':
                build = rest.strip()
            elif word == 'c':
                name, kind, address, *compare = rest.replace('|', ' ').split()
                assert compare[0] == '>=' and (len(compare) == 2 or compare[2] == '<='), line
                rules.setdefault(path.stem, {}).setdefault(build, {}).setdefault('homenx:' + name, []).append(
                    (kind, address, float(compare[1]), float(compare[3]) if len(compare) > 2 else math.inf))
    for path in (fetched / 'trophynx-drafts').glob('*.json'):
        for ach in json.loads(path.read_text('utf8', 'replace'))['achievements']:
            rule = ach['rule']
            names.setdefault(path.stem, []).append('draft:' + ach['id'])
            for build, addresses in rule['builds'].items():
                for address in [addresses] if isinstance(addresses, str) else addresses:
                    rules.setdefault(path.stem, {}).setdefault(build, {}).setdefault('draft:' + ach['id'], []).append(
                        (rule['value_type'], address, rule['target'], rule.get('max') or math.inf))
    return rules, names


def looks_at_values(program, work):
    """What a value does, look by look, and what is made of it."""
    title, build = '0100000000AAA000', '00112233AABBCCDD'
    folder = work / 'packs'
    folder.mkdir()
    (folder / f'{title}.txt').write_text(f"""# A made-up pack.\r
game {title} Made up\r
a coins | Coins | Have 100\r
a money | Money | Have 10,000 gold\r
a cap | Cap | Find all 50 things in the cap\r
a sea | Sea | Find all 100 things in the sea\r
a level | Level | Reach level 25\r
a flag | Flag | A flag\r
a other | Other | Another version's\r
x what is this\r
build {build}\r
c coins | u32 [[main+10+8-8]+20]+4 >= 100 <= 5000\r
c money | u32 main+800 >= 10000\r
c cap | u16 heap+200 >= 50\r
c sea | u16 heap+204 >= 100\r
c level | u8 main+900 >= 25 <= 99\r
c flag | u8 main+20 == 1\r
c coins | u32 >= 1\r
build FF{build[2:]}\r
c other | u8 main+20 == 1\r
""", newline='')
    where = {'coins': ('40000004', '<I'), 'money': ('10000800', '<I'), 'cap': ('20000200', '<H'), 'sea': ('20000204', '<H'), 'level': ('10000900', '<B'), 'flag': ('10000020', '<B')}
    put = lambda **values: [['poke', where[n][0], struct.pack(where[n][1], v).hex()] for n, v in values.items()]
    pointers = [['poke', '10000010', struct.pack('<Q', 0x50000000).hex()], ['poke', '50000020', struct.pack('<Q', 0x40000000).hex()]]
    look = lambda n: ['looks', n]
    count = [0]

    def session(*script, state=None, play=0, before=put(coins=0, money=0, cap=0, sea=0, level=1, flag=0)):
        if state is None:
            count[0] += 1
            state = work / f'values{count[0]}'
        commands = [['mempace', .002, play, 60], ['forget'], *pointers, *before, ['places', '-', '-', state, '', folder],
                    ['begin', USER, title, work / 'none', '', '', '', build + '5566', 'memory']]
        for part in script:
            commands += part if isinstance(part[0], list) else [part]
        out = run(program, [*commands, ['stop'], ['end'], ['events', 'x'], ['list', 'x']])
        known = json.loads(next(state.rglob(f'{title}.json')).read_text())['achievements']
        earned = {i[7:]: k for i, k in known.items() if 'earned' in k}
        assert {r[3][7:] for r in rows(out, 'event')} == set(earned) and all(k['source'] == 'memory' and not k['existing'] for k in earned.values()) or state in used, (earned, out.stderr)
        used.add(state)
        return earned, {r[1][7:]: r for r in rows(out, 'item')}, out.stderr, state
    used = set()
    gone = 'not available on this game version'
    # Slow, honest progress: in small steps, over the goal.
    slow = [c for v in range(5, 125, 5) for c in (*put(coins=v), look(5))]
    earned, items, log, _ = session(look(12), slow, look(40))
    assert set(earned) == {'coins'} and earned['coins']['proof'] in ('counts', 'crossed') and earned['coins']['before'] == 95 and earned['coins']['unverified'], (earned, log)
    assert 'lines not understood: 2' in log and items['other'][9] == gone and 'not used' in items['flag'][9]
    earned, *_ = session(look(12), put(level=24), look(75), put(level=25), look(40)) # one step is enough when it was watched
    assert set(earned) == {'level'} and earned['level']['proof'] == 'crossed' and earned['level']['before'] == 24
    assert not session(look(12), put(level=24), look(20), put(level=25), look(80))[0], 'one step, and not much watched before it'
    # A loaded save: at once. Exactly all there are is believed; a number that moves on like a counter is; one that does not is not.
    earned, *_ = session(look(12), put(cap=50, sea=30, money=28108, coins=100, level=99), look(105))
    assert set(earned) == {'cap'} and earned['cap']['proof'] == 'complete'
    earned, *_ = session(look(12), put(money=28108), look(20), put(money=28140), look(20), put(money=27500), look(20), put(money=27700), look(50))
    assert set(earned) == {'money'} and earned['money']['proof'] == 'counts'
    assert not session(look(12), put(money=28108), look(12), put(money=28140), look(12), put(money=27500), look(12), put(money=27700), look(5))[0], 'not long enough'
    assert not session(put(money=28108), look(20), put(money=28140), look(20), put(money=27500), look(20), put(money=27700), look(80), before=put(money=28108))[0], 'never below'
    # What a 3D platform game had while it started (run 390): impossible at once. Then the real values, and progress.
    early = put(cap=9720, sea=28108, coins=128, money=0, level=1, flag=0)
    earned, items, log, _ = session(look(20), look(20), put(cap=0, sea=0, coins=0), look(150), [c for v in range(2, 52, 2) for c in (*put(cap=v), look(3))], look(70), before=early, play=.1)
    assert set(earned) == {'cap'} and 'looks wrong' not in log and items['sea'][9] == '', (earned, log)
    # It stays impossible: aside for this build, with what is beside it, and not looked at in the next session. Another rule or build is.
    earned, items, log, state = session(look(12), put(cap=50, sea=28108, level=24), look(140))
    assert not earned and items['cap'][9] == items['sea'][9] == gone and items['coins'][9] == '' and log.count('address looks wrong here') == 1, (earned, log)
    file = next(state.rglob(f'{title}.json'))
    known = json.loads(file.read_text())
    assert known['achievements']['homenx:cap']['wrong_build'] == build and known['achievements']['homenx:sea']['wrong_rule']
    earned, items, log, _ = session(look(12), put(cap=50), look(105), state=state)
    assert not earned and items['cap'][9] == gone and ' memory=3 ' in log, log
    known['achievements']['homenx:cap']['wrong_rule'] = '0' * 16
    file.write_text(json.dumps(known))
    assert set(session(look(12), put(cap=50), look(105), state=state)[0]) == {'cap'}
    # Impossible beside it just now: no.
    assert not session(look(12), put(cap=50), look(20), put(sea=101), look(5), put(sea=3), look(45))[0]
    # It jumps about, or it is a clock.
    jumps = [c for _ in range(70) for c in (*put(money=rng.randrange(0, 1 << 32), coins=rng.randrange(5000)), look(2))]
    earned, items, log, _ = session(look(12), jumps)
    assert not earned and items['money'][9] == gone and 'jumps=' in log, (earned, log)
    clock = [c for v in range(8000, 12000, 25) for c in (*put(money=v), look(1))]
    assert not session(look(12), clock)[0]
    # A pointer to nowhere, a value for a moment.
    broken = [['poke', '10000010', struct.pack('<Q', 0x51000000).hex()], look(20), ['poke', '10000010', struct.pack('<Q', 0x50000000).hex()]]
    assert not session(look(12), put(coins=95), look(70), put(coins=100), look(10), broken, look(10), put(coins=95), look(40))[0]
    # Before the game is in play nothing counts.
    assert not session(look(12), slow, look(90), play=60)[0]
    # Asleep: what was read before counts, nothing is brought back for it. What was never read is, once in a while.
    earned, _, log, _ = session(look(12), put(coins=95), look(35), ['sleep', '50000000'], look(35), put(coins=101), look(40))
    assert set(earned) == {'coins'} and ' woken=0 ' in log, log
    earned, _, log, _ = session(look(80), before=[*put(coins=0), ['sleep', '10000000'], ['sleep', '50000000']])
    assert not earned and ' woken=1 ' in log, log
    # What the first builds took from a game that was still loading is taken back.
    earned, items, log, state = session(look(12), put(level=24), look(75), put(level=25), look(40))
    file = next(state.rglob(f'{title}.json'))
    known = json.loads(file.read_text())
    known['achievements']['homenx:sea'] = {'looked': 1, 'value': 28108, 'target': 100, 'earned': 5, 'source': 'memory', 'existing': False, 'early': True, 'unverified': True}
    file.write_text(json.dumps(known))
    out = run(program, [['places', '-', '-', state, '', folder], ['list', 'x', USER, title]])
    assert {r[1]: r[2] for r in rows(out, 'item')}['homenx:sea'] == '0'
    earned, *_ = session(look(12), state=state)
    assert set(earned) == {'level'}


def memory(program, work):
    rules, names = memory_rules()
    listed = {t: {a['id'] for a in g['achievements']} for t, g in games.items()}
    same = re.findall(r'\{0x([0-9A-F]{16}), "([^"]+)", "([^"]+)"\}', (root / 'headless/achievements/achievements.cpp').read_text('utf8').split('kSame[] = {')[1].split('};')[0])
    for title, pack, ours in same:
        assert 'homenx:' + pack in names[title] and ours in listed[title], (title, pack)
    dropped = {(title, 'homenx:' + pack) for title, pack, _ in same}
    # "All 50": there are no more. And builds where a rule reads 8 bytes over two values of 4: together they are nonsense.
    complete = {(path.stem, 'homenx:' + line[2:].split('|')[0].strip()) for path in (fetched / 'homenx').glob('*.txt')
                for line in path.read_text('utf8').split('\n') if line.startswith('a ') and re.search(r'\ball [\d,]+ ', line.split('|')[2])}

    def limit_of(title, achievements, condition):
        """The most that its value can be, by all the rules on it."""
        limits = [(i, c) for i, cs in achievements.items() for c in cs if c[1] == condition[1]]
        limit = max(c[3] for _, c in limits)
        return min([limit, *(c[2] for i, c in limits if (title, i) in complete)])
    torn = set()
    for title, builds in rules.items():
        for build, achievements in builds.items():
            places = {(*chain(a)[1][:-1], chain(a)[0], chain(a)[1][-1], int(k[1:]) // 8) for c in achievements.values() for k, a, _, _ in c}
            if any(a[:-2] == b[:-2] and 0 < b[-2] - a[-2] < a[-1] for a in places for b in places):
                torn.add((title, build))
    pack_form = {'u': 'BHIQ', 's': 'bhiq'}

    def pokes(conditions, more):
        """The memory of a game in which the chosen conditions hold, by `more` steps (None: every value is 0); and those that cannot hold along with the others
        (a pack may give 'have 1,000' a limit below 'have 100,000', or read 8 bytes where two values of 4 are)."""
        cells, values, fresh, left = {}, {}, 0x7000000000, {}
        for name, (kind, address, low, high) in conditions.items():
            region, offsets = chain(address)
            at = {'main': 0x10000000, 'heap': 0x20000000, 'alias': 0x30000000}[region] + offsets[0]
            for offset in offsets[1:]:
                if at not in cells:
                    cells[at] = struct.pack('<Q', fresh)
                    fresh += 0x100000000
                at = struct.unpack('<Q', cells[at])[0] + offset
            old = values.get(at, (kind, 0, math.inf))
            assert old[0] == kind, address
            if max(old[1], low) > min(old[2], high) or any(o != at and abs(o - at) < 8 and (o + int(v[0][1:]) // 8 > at if o < at else at + int(kind[1:]) // 8 > o)
                                                           for o, v in values.items()):
                left[name] = (kind, address, low, high)
                continue
            values[at] = (kind, max(old[1], low), min(old[2], high))
        for at, (kind, low, high) in values.items():
            assert at not in cells
            value = 0 if more is None else min(low + more * max(1, low // 1000), high)
            size = int(kind[1:]) // 8
            cells[at] = struct.pack('<f' if size == 4 else '<d', value) if kind[0] == 'f' else struct.pack('<' + pack_form[kind[0]][size.bit_length() - 1], math.ceil(value))
        return [['poke', f'{at:x}', data.hex()] for at, data in cells.items()], left

    jobs = []
    folders = ['places', fetched / 'trophynx', '-', '', '', fetched / 'homenx', fetched / 'trophynx-drafts']
    for title, builds in rules.items():
        for build, achievements in builds.items():
            left = {i: rng.choice(c) for i, c in achievements.items()}
            left = {i: (*c[:3], limit_of(title, achievements, c)) for i, c in left.items()}
            for real in (*([False] if rng.random() < .25 else []), True, True, True, True): # (the first for a quarter: each takes 0.3 s)
                if not left:
                    break
                chosen = left
                zeros, rest = pokes(chosen, None)
                held, more = ([poked for poked, _ in (pokes(chosen, n),)][0] for n in (0, 1))
                # The one time the values are there at once and never move: that is not believed, but for "all 50" with 50.
                script = [*held, ['looks', 105]] if not real else [*held, ['looks', 5], *more, ['looks', 5], *held, ['looks', 5], *more, ['looks', 70]]
                wanted = {i for i in chosen if i not in rest and (real or any(c[1] == chosen[i][1] and c[2] == c[3] for c in chosen.values())) and (title, i) not in dropped}
                if real:
                    left = rest
                state = work / f'mem{len(jobs)}'
                places = [*folders]
                places[3] = state
                jobs.append((title, build, wanted, real, state, [
                    ['mempace', .002, 0, 60], places, ['forget'], *zeros,
                    ['begin', USER, title, work / 'none', '', '', '', build + '0' * 24, 'memory'], ['looks', 12], *script, ['end'], ['list', state.name]]))
            assert not left, (title, build, left)
    parts = [jobs[i::4] for i in range(4)]
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        done = list(pool.map(lambda part: run(program, [c for job in part for c in job[5]]), parts))
    met, unbelieved = {'homenx': set(), 'draft': set()}, set()
    for part, out in zip(parts, done):
        items = {}
        for r in rows(out, 'item'):
            items.setdefault(r[0], {})[r[1]] = r
        for title, build, wanted, real, state, _ in part:
            key = state.name
            shown = {i: r for i, r in items[key].items() if i.startswith(('homenx:', 'draft:'))}
            assert set(shown) == {i for i in names[title] if (title, i) not in dropped}, key
            earned = {i for i, r in shown.items() if r[2] == '1'}
            assert earned == wanted if not real else wanted <= earned or (title, build) in torn, (title, build, real, wanted, shown, out.stderr[-3000:])
            if not real:
                continue
            unbelieved.update((title, i) for i in wanted - earned)
            wanted = wanted & earned
            for i, r in shown.items():
                assert (r[9] == 'not available on this game version') == (i not in rules[title][build]) or (title, build) in torn, r
                assert r[7] == ('homenx' if i[0] == 'h' else 'trophynx-draft') and r[10] == 'unconfirmed'
            for i in wanted:
                met[i.split(':')[0]].add((title, i))
    unbelieved -= {x for v in met.values() for x in v}
    print(f'memory rules never believed, as they read two values as one: {len(unbelieved)}')
    return {k: len(v) for k, v in met.items()}, sum(len(b) for b in rules.values()), len(dropped)


def source_checks():
    fsp = root / 'Eglantine/src/core/hle/service/filesystem/fsp'
    text = (fsp / 'fs_i_filesystem.cpp').read_text('utf8')
    commit = text.split('Result IFileSystem::Commit() {', 1)[1].split('\n}\n', 1)[0]
    assert commit.index('backend->Commit()') < commit.index('NoteCommitted()') < commit.index('R_RETURN(result)')
    assert 'for (const auto& filesystem : added) filesystem->NoteCommitted();' in (fsp / 'fs_i_multi_commit_manager.cpp').read_text('utf8')
    assert (root / 'Eglantine/src/core/hle/service/prepo/prepo.cpp').read_text('utf8').count('Core::AchievementHooks::PlayReport(') == 2
    engine = ''.join((root / 'headless/achievements' / name).read_text('utf8') for name in ('achievements.cpp', 'engine_files.h', 'save_files.h'))
    assert 'std::getenv("EDEN_ACHIEVEMENTS")' in engine and engine.count('fopen(') == engine.count('"rb")'), 'saves are opened for reading only'
    assert json.loads((root / 'headless/achievements/confirmed.json').read_text())['version'] >= 1
    assert 'start.cheats_on = &Eden::Cheats::AnyOn;' in (root / 'headless/achievements/host.h').read_text('utf8')
    main = (root / 'headless/main.cpp').read_text('utf8')
    begin = main.index('Eden::Achievements::BeginGame(')
    assert begin < main.index('system.Run();', begin) < main.index('system.ShutdownMainProcess();\n                Eden::Closing::Step("guest memory released");') \
        < main.index('Eden::Achievements::End();  // the save as the game left it')
    # TrophyNX's files are the ones that were taken, and none of its GPL-2.0-only ones is among them.
    pinned = json.loads((trophynx / 'SOURCE.json').read_text())
    there = {p.relative_to(trophynx).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in trophynx.rglob('*') if p.is_file() and p.name != 'SOURCE.json'}
    assert there == pinned['files'] and not [f for f in there if 'dmnt' in f or 'tesla' in f.lower()]
    homenx = root / 'third_party/homenx'
    there = {p.relative_to(homenx).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in homenx.rglob('*') if p.is_file() and p.name != 'SOURCE.json'}
    assert there == json.loads((homenx / 'SOURCE.json').read_text())['files']
    assert main.index('Eden::Achievements::StopMemory();') < main.index('system.ShutdownMainProcess();\n                Eden::Closing::Step("guest memory released");')
    notices = (root / 'THIRD_PARTY_NOTICES.md').read_text('utf8')
    assert all('github.com/' + name in notices for name in ('Imp3r1us/TrophyNX', 'ad3333m/HomeNX-Legacy', 'PracticeROM/sloperina'))
    knowledge = root / 'third_party/save-knowledge'
    for source in json.loads((knowledge / 'SOURCE.json').read_text('utf8'))['sources']:
        assert hashlib.sha256((knowledge / source['license_file']).read_bytes()).hexdigest() == source['license_sha256'] and source['repository'] in notices
        assert (not own or set(source['lists']) <= set(own)) and len(source['commit']) == 40, source['repository']


source_checks()
with tempfile.TemporaryDirectory(prefix='achievements-') as temporary:
    work = pathlib.Path(temporary)
    built = pathlib.Path(os.environ.get('ACHIEVEMENTS_BUILD', work))
    program = build(built / 'asan', ['-fsanitize=address,undefined', '-fno-sanitize-recover=undefined'])
    counted = every_achievement(program, work)
    print(f'{counted} achievements decided from a save: each met by its save, none by an empty one')
    print(f'typed GameData saves read, {typed_saves(program, work)} broken ones refused')
    if own:
        print(f'our own lists: {our_lists()} achievements, sound in form; {dread_saves(program, work)} garbled saves of an exploration game read')
    else:
        print('our own lists: NOT CHECKED, they are not here (EG_OWN_LISTS)')
    print('forms read as written by the game:', ', '.join(forms(program, work)))
    life(program, work)
    saves(program, work)
    print('saves: each has its own; swapped, back, gone, unreadable, older, changed while no game ran: what is there is what is shown')
    waiting(program, work)
    cheats(program, work)
    packs(program, work)
    print("players' packs: beside the lists, not confirmed until theirs says so, nothing but save rules, at rest when they are slow")
    fetched_later(program, work)
    print('lists that leave the app and are fetched again: what was earned stays, with its dates, and what is confirmed')
    print(f'sharing: only what was seen being earned; the server knows the rules of all {sharing(program, work)} that are not confirmed')
    print(f'waiting for the real beginning: {len(UNTIL)}; cheats and the two groups: sound')
    reasons, slowest = real_lists(program, work)
    print(f'lists: {sum(reasons.values())} achievements; not decided here:', {k: v for k, v in reasons.items() if k}, f'; the slowest list takes {slowest:.1f} ms (sanitized)')
    looks_at_values(program, work)
    print('what a value of the memory does: slow progress, loaded saves, impossible, jumping and sleeping ones told apart')
    met, builds, same = memory(program, work)
    print(f'memory rules: {met["homenx"]} achievements of HomeNX\'s packs and {met["draft"]} of TrophyNX\'s drafts, in {builds} builds, each met by its memory; {same} left to the same save rule')
    print(f'{broken(program, work)} broken saves: nothing broke')
    storm(program, work)
    storm(build(built / 'tsan', ['-fsanitize=thread']), work)
    print('a storm of commits: sound, also under the thread sanitizer')
    for line in cost(build(built / 'plain', ['-DNDEBUG', '-O2']), work):
        print('cost', line)
print('achievements check passed')
