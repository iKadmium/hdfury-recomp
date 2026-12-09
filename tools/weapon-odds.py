"""Patch weaponstats_*.xml in a PSARC copy so every pickup is the given weapon (a test aid).

usage: weapon-odds.py <archive copy, patched in place> [weapon=Quake]
(normally run by tools/weapon-test-hdd0.sh)

Each Pickupodds <Stats ai=".." human=".."> weight becomes zeros of the same
width, except the chosen weapon's, which become 9s, so the XML keeps its length.
The entry's zlib blocks are recompressed and must fit in their original slots
(shorter is padded with zeros after the stream end).
"""
import re, struct, sys, zlib

path = sys.argv[1]
weapon = sys.argv[2] if len(sys.argv) > 2 else 'Quake'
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


def fix(m):
    body = m.group(0)
    def stat(w):
        typ = w.group(1)
        def num(a):
            v = a.group(2)
            return a.group(1) + ('9' * len(v) if typ == weapon else '0' * len(v)) + '"'
        return re.sub(r'((?:ai|human)=")(\d+)"', num, w.group(0))
    return re.sub(r'<Weapon type="(\w+)">\s*<Stats[^>]*>', stat, body)


for k, nm in enumerate(names):
    if 'weaponstats_' not in nm.lower():
        continue
    bl = blocks(k + 1)
    xml = b''.join(d for _, _, d, _ in bl).decode('utf-8')
    new = re.sub(r'<Pickupodds.*?</Pickupodds>', fix, xml, flags=re.S)
    assert len(new) == len(xml)
    nb = new.encode('utf-8'); at = 0
    for pos, c, data, compressed in bl:
        chunk = nb[at:at + len(data)]; at += len(data)
        if not compressed:
            assert len(chunk) == c; f.seek(pos); f.write(chunk); continue
        z = zlib.compress(chunk, 9)
        assert len(z) <= c, (nm, len(z), c)
        f.seek(pos); f.write(z + b'\0' * (c - len(z)))
    q = len(re.findall(r'type="%s">\s*<Stats ai="9+"' % weapon, new))
    print('patched', nm, 'classes with %s weighted:' % weapon, q)
