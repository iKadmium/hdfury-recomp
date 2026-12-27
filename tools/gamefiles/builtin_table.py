#!/usr/bin/env python3
"""The draws that use the executable's own effects, as a table.

    builtin_table.py game/shader_builtin.inc <late.txt>...

adds the logs' draws to the table (or makes it).

The front end, HUD, particles, sky and post chain use effects built into the
executable (`SHO` records, docs/RENDERER.md), paired and given their render
state by its code. HDFURY_LATE_LOG=<file> logs each such pipeline a run
builds: the two effects' addresses and the registers they are drawn with.
This merges logs into the table shader_catalogue.cpp describes them from: the
addresses and register values only; the programs are read from the player's
own copy."""
import collections
import os
import re
import sys

rows = set()
table = sys.argv[1]
if os.path.exists(table):
    pairs = lambda s: {int(k, 16): int(x, 16) for k, x in re.findall(r"\{ 0x(\w{4}), 0x(\w+)u \}", s)}
    head, body = open(table).read().split("const Builtin kBuiltins[]")
    for v, p, regs in re.findall(r"\{ 0x(\w{6}), 0x(\w{6}), (.*) \},", body):
        rows.add((int(v, 16), int(p, 16), tuple(sorted((k, x) for k, x in {**pairs(head), **pairs(regs)}.items() if x))))
for path in sys.argv[2:]:
    for line in open(path):
        f = line.split()
        v, p = int(f[1], 16), int(f[2], 16)
        if not v or not p:
            continue   # a material's: its files describe it
        regs = {}
        for x in f[5:]:
            k, val = x.split("=")
            k, val = int(k, 16), int(val, 16)
            if 0x1A00 <= k < 0x1C00 and k % 32 in (0, 0x1C):
                continue   # a texture's address, its border colour: in no pipeline
            if k in (0x030C, 0x031C, 0x1E98):
                continue   # alpha reference, blend colour, timeouts: not either
            if 0x1A00 <= k < 0x1C00 and k % 32 == 0x18 or 0x1840 <= k < 0x1880:
                unit = (k - 0x1A00) // 32 if k >= 0x1A00 else (k - 0x1840) // 4
                fmt = next(int(y.split("=")[1], 16) for y in f[5:] if y.startswith("%04x=" % (0x1A04 + 32 * unit)))
                if not fmt >> 14 & 1:   # normalized coordinates: its size is in no pipeline
                    val = (512 << 16 | 512) if k >= 0x1A00 else 0x00100800
            regs[k] = val
        rows.add((v, p, tuple(sorted((k, x) for k, x in regs.items() if x))))   # 0: as not set

rows = sorted(rows)
count = collections.Counter(r for _, _, regs in rows for r in regs)
common = {}
for (k, val), n in count.items():
    if n * 2 > len(rows):
        common[k] = val
sys.stdout = open(table, "w", newline=chr(10))
print("/* Made by tools/gamefiles/builtin_table.py: %d draws. */" % len(rows))
print("const std::pair<uint16_t, uint32_t> kBuiltinCommon[] = {")
items = ["{ 0x%04X, 0x%08Xu }" % kv for kv in sorted(common.items())]
for i in range(0, len(items), 5):
    print("    " + ", ".join(items[i:i + 5]) + ",")
print("};\nconst Builtin kBuiltins[] = {")
for v, p, regs in rows:
    d = dict(regs)
    diff = [(k, x) for k, x in regs if common.get(k) != x] + [(k, 0) for k in common if k not in d]
    print("    { 0x%06X, 0x%06X, { %s } }," % (v, p, ", ".join("{ 0x%04X, 0x%Xu }" % kv for kv in sorted(diff))))
print("};")
