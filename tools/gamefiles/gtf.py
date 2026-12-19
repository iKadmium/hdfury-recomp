#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# .gtf textures: each one's format, dimension and cube flag from its header
# (the documented GTF layout: version, size, count; then per texture its
# attributes and the GPU's texture descriptor). Reads only the first block.
#   gtf.py <archive>...   writes gtf.json here, prints the formats
import sys, struct, collections, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import psarc
def first_block(f, comp, block, ent, sizes):
    bi, usize, off = ent
    f.seek(off); z = sizes[bi]; raw = f.read(z if z else block)
    want = min(block, usize)
    if z == 0 or len(raw) == want: return raw[:want]
    import zlib, lzma
    try: return zlib.decompress(raw) if comp == b'zlib' else lzma.decompress(raw)
    except Exception: return raw
out = {}
for p in sys.argv[1:]:
    f, comp, block, ents, sizes, man = psarc.names(p)
    for n, e in zip(man, ents):
        if not n.lower().endswith('.gtf'): continue
        h = first_block(f, comp, block, e, sizes)
        ver, size, ntex = struct.unpack_from('>III', h, 0)
        texs = []
        for i in range(min(ntex, 4)):
            a = 12 + i * 36
            tid, off, tsz = struct.unpack_from('>III', h, a)
            fmt, mip, dim, cube = h[a+12], h[a+13], h[a+14], h[a+15]
            remap, w, hh, d = struct.unpack_from('>IHHH', h, a + 16)
            texs.append((fmt, mip, dim, cube, remap, w, hh, d))
        out[n.lower().lstrip('/')] = texs
import json; json.dump(out, open('gtf.json', 'w'))
c = collections.Counter(); dims = collections.Counter()
for t in out.values():
    for x in t: c[(x[0] & 0x9F, x[0] & 0x20, x[0] & 0x40)] += 1; dims[(x[2], x[3])] += 1
print('gtf files', len(out)); print('format (base, linear, unnormalized):', c.most_common(15)); print('(dimension, cube):', dims.most_common())
