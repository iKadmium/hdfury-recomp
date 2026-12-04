"""All captured jobs: the shape of Edge's output and the hole's commands."""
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
    blk = struct.unpack_from("<I", regs, 84 * 16)[0] & 0x3FFFF
    hole = struct.unpack_from(">I", pre, blk + 4)[0]
    desc = []
    for ea, size, data in puts:
        if ea == hole:
            # decode RSX methods: header = count<<18 | method (bit 30: non-increment)
            m, i = [], 0
            while i + 4 <= size:
                h = struct.unpack_from(">I", data, i)[0]
                if h == 0: i += 4; continue
                cnt, meth = (h >> 18) & 0x7FF, h & 0xFFFC
                args = [struct.unpack_from(">I", data, i + 4 + 4 * k)[0] for k in range(cnt) if i + 4 + 4 * k < size]
                m.append(f"{meth:04X}" + (f"={args[0]:X}" if cnt == 1 and args else f"x{cnt}"))
                i += 4 + 4 * cnt
            desc.append("HOLE[" + " ".join(m) + "]")
        else:
            words = collections.Counter(data[k:k+4] for k in range(0, size, 4))
            kind = "idx" if size >= ni * 2 and size < ni * 2 + 32 else f"{size // max(nv,1)}B/vtx" if size % max(nv, 1) == 0 else "?"
            desc.append(f"{kind}:{size}({len(words)} distinct words)")
    print(f"{stem[-7:]} nv={nv:5d} ni={ni:5d}: " + "  ".join(desc))
