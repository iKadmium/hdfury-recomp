"""Shared loading for Edge captures: snapshots, registers, PUTs, GETs, the term."""
import struct, glob
CTX = 0x3F680

def load(stem):
    j = {"stem": stem}
    j["ls"] = open(stem + ".ls", "rb").read()
    j["pre"] = open(stem + ".pre.ls", "rb").read()
    regs = open(stem + ".pre.regs", "rb").read()
    j["reg"] = lambda n, r=regs: struct.unpack_from("<I", r, n * 16)[0]
    j["nv"], j["ni"] = struct.unpack_from(">HH", j["ls"], CTX + 8)
    raw = open(stem + ".puts", "rb").read(); puts, o = [], 0
    while o + 16 <= len(raw):
        ea, size, lsa, _ = struct.unpack_from("<4I", raw, o)
        puts.append((ea, size, lsa, raw[o + 16:o + 16 + size])); o += 16 + size
    j["puts"] = puts
    try:
        g = open(stem + ".gets", "rb").read()
        j["gets"] = [struct.unpack_from("<3I", g, o) for o in range(0, len(g), 12)]
    except OSError:
        j["gets"] = []
    blk = j["reg"](84) & 0x3FFFF
    j["blk"] = blk
    j["hole_ea"] = struct.unpack_from(">I", j["pre"], blk + 4)[0]
    j["stride"] = struct.unpack_from(">I", j["pre"], blk + 0x34)[0]
    j["src"] = j["reg"](82) & 0x3FFFF
    hole = next((d for ea, s, l, d in puts if ea == j["hole_ea"]), b"")
    j["hole"] = hole
    # the term: the array-offset command (0x1680..0x16BC) in the hole names its EA
    j["term"], j["term_lsa"], j["slot"] = None, None, None
    w = [struct.unpack_from(">I", hole, i)[0] for i in range(0, len(hole) - 3, 4)]
    for i, h in enumerate(w[:-1]):
        m = h & 0xFFFC
        if 0x1680 <= m < 0x16C0 and (h >> 18) & 0x7FF == 1:
            off = w[i + 1] & 0x7FFFFFFF
            ea = 0x40000000 + off
            j["slot"] = (m - 0x1680) // 4
            for pea, s, l, d in puts:
                if pea == ea and s >= j["nv"] * 4:
                    j["term"], j["term_lsa"] = d[:j["nv"] * 4], l
    return j

def jobs(prefix):
    return [load(p[:-5]) for p in sorted(glob.glob(prefix + "_*.puts"))]

def table(j, k, i):
    t = struct.unpack_from(">I", j["ls"], CTX + 0x10 + 4 * k)[0]
    return struct.unpack_from(">4f", j["ls"], t + 16 * i)
