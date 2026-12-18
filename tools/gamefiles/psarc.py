#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# The game's PSARC archives (USRDIR/data0*.psarc), from the format as
# PSDevWiki describes it: a big-endian header, a table of entries (an MD5 of
# the name, the first block, the size and offset), the block sizes, and
# zlib/LZMA blocks; entry 0 is the manifest of names.
#   psarc.py list <archive>...               name and size of every file
#   psarc.py extract <archive> <dir> [part]  files whose name contains a part
# Extracted files are the game's: they stay on your machine (never in git).
# PSARC reader (the format as PSDevWiki describes it): list / extract.
import struct, sys, zlib, lzma, os
def open_psarc(path):
    f = open(path, 'rb')
    h = f.read(32)
    magic, vmaj, vmin, comp, toc_len, ent_size, n_ent, block, flags = struct.unpack('>4sHH4sIIIII', h)
    assert magic == b'PSAR', path
    toc = f.read(toc_len - 32)
    ents = []
    for i in range(n_ent):
        e = toc[i*ent_size:(i+1)*ent_size]
        md5 = e[:16]; bi = struct.unpack('>I', e[16:20])[0]
        usize = int.from_bytes(e[20:25], 'big'); off = int.from_bytes(e[25:30], 'big')
        ents.append((bi, usize, off))
    # block size table after entries
    bsz_bytes = 2 if block <= 0x10000 else (3 if block <= 0x1000000 else 4)
    tbl = toc[n_ent*ent_size:]
    sizes = [int.from_bytes(tbl[i:i+bsz_bytes], 'big') for i in range(0, len(tbl) - bsz_bytes + 1, bsz_bytes)]
    return f, comp, block, ents, sizes
def read_entry(f, comp, block, ent, sizes):
    bi, usize, off = ent
    out = bytearray(); f.seek(off)
    while len(out) < usize:
        z = sizes[bi]; bi += 1
        raw = f.read(z if z else block)
        want = min(block, usize - len(out))
        if z == 0 or len(raw) == want:
            out += raw if len(raw) == want else raw[:want]
        else:
            try:
                out += zlib.decompress(raw) if comp == b'zlib' else lzma.decompress(raw)
            except Exception:
                out += raw
    return bytes(out[:usize])
def names(path):
    f, comp, block, ents, sizes = open_psarc(path)
    man = read_entry(f, comp, block, ents[0], sizes).decode('utf-8', 'replace').split('\n')
    return f, comp, block, ents[1:], sizes, man
if __name__ == '__main__':
    cmd = sys.argv[1]
    if cmd == 'list':
        for p in sys.argv[2:]:
            f, comp, block, ents, sizes, man = names(p)
            for n, e in zip(man, ents): print(f"{os.path.basename(p)}\t{e[1]}\t{n}")
    elif cmd == 'extract':
        p, outdir = sys.argv[2], sys.argv[3]
        pats = sys.argv[4:]
        f, comp, block, ents, sizes, man = names(p)
        for n, e in zip(man, ents):
            if pats and not any(x in n for x in pats): continue
            dst = os.path.join(outdir, n.lstrip('/'))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            open(dst, 'wb').write(read_entry(f, comp, block, e, sizes))
