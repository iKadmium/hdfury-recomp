"""Is Edge's 4-byte per-vertex output a copy of input record bytes?"""
import struct, sys, glob, collections
CTX = 0x3F680
for p in sorted(glob.glob(sys.argv[1] + "_*.puts")):
    stem = p[:-5]
    pre = open(stem + ".pre.ls", "rb").read(); ls = open(stem + ".ls", "rb").read()
    regs = open(stem + ".pre.regs", "rb").read()
    raw = open(p, "rb").read()
    puts, o = [], 0
    while o + 16 <= len(raw):
        ea, size, lsa, _ = struct.unpack_from("<4I", raw, o)
        puts.append((ea, size, raw[o + 16:o + 16 + size])); o += 16 + size
    nv, ni = struct.unpack_from(">HH", ls, CTX + 8)
    reg = lambda n: struct.unpack_from("<I", regs, n * 16)[0] & 0x3FFFF
    src, blk = reg(82), reg(84)
    stride = struct.unpack_from(">I", pre, blk + 0x34)[0]
    stream = next((d for ea, s, d in puts[:3] if s == nv * 4), None)
    if stream is None:
        print(f"{stem[-7:]} nv={nv:5d} stride={stride}: no per-vertex stream"); continue
    vals = collections.Counter(stream[i:i+4] for i in range(0, len(stream), 4))
    hits = []
    for off in range(0, stride - 3):
        if all(pre[src + stride * i + off: src + stride * i + off + 4] == stream[4 * i: 4 * i + 4] for i in range(nv)):
            hits.append(off)
    top = ", ".join(f"{v.hex()}x{c}" for v, c in vals.most_common(3))
    print(f"{stem[-7:]} nv={nv:5d} stride={stride}: {len(vals):4d} distinct ({top}); "
          f"copied from record offset {hits if hits else 'none'}")
    if not hits and len(vals) > 1:
        print("     stream v0..3: " + " ".join(stream[4*i:4*i+4].hex() for i in range(4)))
        for i in range(4):
            print("     record v%d:   " % i + pre[src + stride * i: src + stride * (i + 1)].hex(" ", 2))
