#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Names the EDEN_CLOCK_SITE lines of a stderr.log (src/clock_sites.c, EDEN_CLOCK_SITES=1).

  python3 -I tools/symbolize-clock-sites.py STDERR_LOG ELF [--report N]

Each site is a return address ("+offset" from the app's code start) of a call to the system clock;
the call is the instruction before it. --report picks the report (default -1, the last).
"""
import argparse, importlib.util, subprocess
from pathlib import Path
here = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('symcrash', here / 'symbolize-crash.py')
sc = importlib.util.module_from_spec(spec); spec.loader.exec_module(sc)
ap = argparse.ArgumentParser(); ap.add_argument('log'); ap.add_argument('elf')
ap.add_argument('--report', type=int, default=-1)
a = ap.parse_args()
reports, cur = [], None
for line in open(a.log, errors='replace'):
    if line.startswith('EDEN_CLOCK_SITES ') and ' s: ' in line: cur = (line.strip(), []); reports.append(cur)
    elif line.startswith('EDEN_CLOCK_SITE ') and cur: cur[1].append(line.split())
if not reports: raise SystemExit('no EDEN_CLOCK_SITES report in the log')
head, rows = reports[a.report]
start = sc.sections(Path(a.elf).read_bytes())['.text'][0]
wanted = [int(r[2][1:], 16) - 1 for r in rows if r[2].startswith('+')]
out = subprocess.run([sc.tool('llvm-symbolizer', 'llvm-symbolizer-21', 'llvm-symbolizer-18'), '-e', a.elf, '-f', '-C', '-i'],
                     input=''.join(f'{hex(start + w)}\n' for w in wanted), capture_output=True, text=True).stdout
blocks = out.strip().split('\n\n')
names = {w: ' <- '.join(f'{b.split(chr(10))[i]} ({Path(b.split(chr(10))[i + 1]).name})'
                       for i in range(0, len(b.split('\n')) - 1, 2)) for w, b in zip(wanted, blocks)}
print(head)
for r in rows:
    site = r[2]
    name = names.get(int(site[1:], 16) - 1, '?') if site.startswith('+') else 'outside the app'
    print(f'{r[1]:>3} {r[4]:>10} {r[3]:<7} {site:<10} {name}')
