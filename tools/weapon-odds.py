"""Patch weaponstats_*.xml in a PSARC copy so every pickup is the given weapon (a test aid).

usage: weapon-odds.py <archive copy, patched in place> [weapon=Quake] [ai=same|none]
(normally run by tools/weapon-test-hdd0.sh)

Each Pickupodds <Stats ai= human= back= front=> weight (back and front are the
odds when last and when leading) becomes zeros of the same
width, except the chosen weapon's, which become 9s, so the XML keeps its length.
ai=none zeroes the chosen weapon's AI weight too -- but the pickup roll
(guest 0x00291798) then has nothing to offer anyone, the player included.

For Quake: the roll withholds it while another quake is in progress (a
counter the roll checks before counting Quake's weight), so with every AI
ship holding quakes the player rarely gets one. The AI fire them nearly
nonstop, though, which is what a track-lift test needs.
The entry's zlib blocks are re-encoded to exactly their original slot sizes
(deflate plus a final stored block sized to fit; no padding).
"""
import re, struct, sys, zlib

path = sys.argv[1]
weapon = sys.argv[2] if len(sys.argv) > 2 else 'Quake'
ai_same = not (len(sys.argv) > 3 and sys.argv[3] == 'ai=none')
f = open(path, 'r+b')
h = f.read(32)
magic, ver, comp, toc_len, ent_sz, n, block, flags = struct.unpack('>4sI4sIIIII', h)
assert magic == b'PSAR' and comp == b'zlib', (magic, comp)
toc = f.read(toc_len - 32)
ents = []
for i in range(n):
    e = toc[i * ent_sz:(i + 1) * ent_sz]
    ents.append((struct.unpack('>I', e[16:20])[0], int.from_bytes(e[20:25], 'big'), int.from_bytes(e[25:30], 'big')))
zb = 2 if block <= 0x10000 else 3 if block <= 0x1000000 else 4
zt = toc[n * ent_sz:]
zs = [int.from_bytes(zt[i:i + zb], 'big') for i in range(0, len(zt) - zb + 1, zb)]


def blocks(k):
    idx, size, off = ents[k]
    out = []; pos = off; b = idx; got = 0
    while got < size:
        c = zs[b] or block; want = min(block, size - got)
        f.seek(pos); raw = f.read(c)
        data = zlib.decompress(raw) if zs[b] and c != want else raw
        out.append((pos, c, data[:want], zs[b] and c != want)); pos += c; b += 1; got += want
    return out


names = b''.join(d for _, _, d, _ in blocks(0)).decode().split('\n')


def exact_zlib(data, size):
    """A zlib stream of exactly `size` bytes, with no padding after it (the
    game's inflater may not accept trailing bytes in a block's slot): deflate
    all but the last k bytes, end that with a sync flush (byte-aligned), then
    store the last k bytes in a final stored block. Searches k and a few
    compressor settings; None if nothing fits."""
    adler = struct.pack('>I', zlib.adler32(data) & 0xFFFFFFFF)
    for level, mem, strat in [(9, 9, zlib.Z_DEFAULT_STRATEGY), (9, 8, zlib.Z_DEFAULT_STRATEGY),
                              (9, 9, zlib.Z_FILTERED), (6, 9, zlib.Z_DEFAULT_STRATEGY)]:
        for k in range(0, min(len(data), 65535) + 1):
            co = zlib.compressobj(level, zlib.DEFLATED, 15, mem, strat)
            head = co.compress(data[:len(data) - k]) + co.flush(zlib.Z_SYNC_FLUSH)
            z = head + bytes([1]) + struct.pack('<HH', k, k ^ 0xFFFF) + data[len(data) - k:] + adler
            if len(z) == size: return z
            if len(z) > size + 64: break   # storing more only grows it from here
    return None


def fix(m):
    body = m.group(0)
    def stat(w):
        typ = w.group(1)
        def num(a):
            v = a.group(2)
            on = typ == weapon and (ai_same or not a.group(1).startswith('ai'))
            return a.group(1) + ('9' * len(v) if on else '0' * len(v)) + '"'
        return re.sub(r'((?:ai|human|back|front)=")(\d+)"', num, w.group(0))
    return re.sub(r'<Weapon type="(\w+)">\s*<Stats[^>]*>', stat, body)


for k, nm in enumerate(names):
    if 'weaponstats_' not in nm.lower():
        continue
    bl = blocks(k + 1)
    xml = b''.join(d for _, _, d, _ in bl).decode('utf-8')
    new = re.sub(r'<Pickupodds.*?</Pickupodds>', fix, xml, flags=re.S)
    assert len(new) == len(xml)
    nb = new.encode('utf-8'); at = 0; writes = []
    for pos, c, data, compressed in bl:
        chunk = nb[at:at + len(data)]; at += len(data)
        z = chunk if not compressed else exact_zlib(chunk, c)
        if z is None or len(z) != c or (compressed and zlib.decompress(z) != chunk):
            writes = None; break
        writes.append((pos, z))
    if writes is None:
        # Written all or nothing. Only the race file is required.
        assert 'race' not in nm.lower(), ('cannot fit the rewritten file in its slots', nm)
        print('skipped', nm, '(the rewrite does not fit its slots; left as it was)')
        continue
    for pos, z in writes:
        f.seek(pos); f.write(z)
    # Every pickup weight must now be all 0s or all 9s: one left as it was
    # (as back/front were at first) keeps its weapon in play.
    odds = ''.join(re.findall(r'<Pickupodds.*?</Pickupodds>', new, flags=re.S))
    for w in re.findall(r'(?:ai|human|back|front)="(\d+)"', odds):
        assert set(w) <= {'0'} or set(w) <= {'9'}, ('weight left unchanged', nm, w)
    q = len(re.findall(r'type="%s">\s*<Stats ai="(?:0+|9+)" back="9+" front="9+" human="9+"' % weapon, new))
    print('patched', nm, 'classes with only %s:' % weapon, q)
