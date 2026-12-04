"""Match Edge's decoded attribute tables to bytes of the input record."""
import struct, sys, glob, math
CTX = 0x3F680
def half(h):
    s = -1.0 if h & 0x8000 else 1.0
    e = (h >> 10) & 0x1F; m = h & 0x3FF
    if e == 0: return s * m * 2.0 ** -24
    if e == 31: return float("nan")
    return s * (1 + m / 1024) * 2.0 ** (e - 15)
def sx(c, bits):
    return c - (1 << bits) if c & (1 << (bits - 1)) else c
def ps3norm(c, bits):            # (2c + 1) / (2^n - 1)
    return (2 * sx(c, bits) + 1) / ((1 << bits) - 1)
def plainnorm(c, bits):          # c / (2^(n-1) - 1)
    return sx(c, bits) / ((1 << (bits - 1)) - 1)
def dec(name, b, o):
    if name == "half2": return [half(struct.unpack_from(">H", b, o + 2 * k)[0]) for k in range(2)]
    if name == "half3": return [half(struct.unpack_from(">H", b, o + 2 * k)[0]) for k in range(3)]
    if name == "half4": return [half(struct.unpack_from(">H", b, o + 2 * k)[0]) for k in range(4)]
    w = struct.unpack_from(">I", b, o)[0]
    if name == "x11y11z10 lo/ps3": return [ps3norm(w & 0x7FF, 11), ps3norm((w >> 11) & 0x7FF, 11), ps3norm(w >> 22, 10)]
    if name == "x11y11z10 hi/ps3": return [ps3norm(w >> 21, 11), ps3norm((w >> 10) & 0x7FF, 11), ps3norm(w & 0x3FF, 10)]
    if name == "x11y11z10 lo/plain": return [plainnorm(w & 0x7FF, 11), plainnorm((w >> 11) & 0x7FF, 11), plainnorm(w >> 22, 10)]
    if name == "x11y11z10 hi/plain": return [plainnorm(w >> 21, 11), plainnorm((w >> 10) & 0x7FF, 11), plainnorm(w & 0x3FF, 10)]
    if name == "unorm8x4": return [b[o + k] / 255 for k in range(4)]
    if name == "snorm8x4/ps3": return [ps3norm(b[o + k], 8) for k in range(4)]
    if name == "snorm16x2/ps3": return [ps3norm(struct.unpack_from(">H", b, o + 2 * k)[0], 16) for k in range(2)]
    if name == "snorm16x3/ps3": return [ps3norm(struct.unpack_from(">H", b, o + 2 * k)[0], 16) for k in range(3)]
    if name == "i16x2/128": return [struct.unpack_from(">h", b, o + 2 * k)[0] / 128 for k in range(2)]
names = ["half2", "half3", "half4", "x11y11z10 lo/ps3", "x11y11z10 hi/ps3", "x11y11z10 lo/plain",
         "x11y11z10 hi/plain", "unorm8x4", "snorm8x4/ps3", "snorm16x2/ps3", "snorm16x3/ps3", "i16x2/128"]
for post in sorted(glob.glob(sys.argv[1] + "_*.ls")):
    if post.count(".") > 1: continue
    stem = post[:-3]
    pre = open(stem + ".pre.ls", "rb").read(); ls = open(post, "rb").read()
    regs = open(stem + ".pre.regs", "rb").read()
    reg = lambda n: struct.unpack_from("<I", regs, n * 16)[0] & 0x3FFFF
    nv = struct.unpack_from(">H", ls, CTX + 8)[0]
    src, blk = reg(82), reg(84)
    stride = struct.unpack_from(">I", pre, blk + 0x34)[0]
    out = []
    for t, toff in ((1, 0x14), (2, 0x18), (3, 0x1C)):
        ta = struct.unpack_from(">I", ls, CTX + toff)[0]
        sample = struct.unpack_from(">4f", ls, ta)
        if any(math.isnan(x) for x in sample[:2]): out.append(f"t{t}: unused"); continue
        found = []
        for o in range(6, stride - 1):
            for nm in names:
                ok = 0; m = min(nv, 48)
                for i in range(m):
                    rb = src + stride * i
                    try: d = dec(nm, pre, rb + o)
                    except struct.error: break
                    q = struct.unpack_from(">4f", ls, ta + 16 * i)
                    if all(abs(a - c) < 2e-6 for a, c in zip(d, q)): ok += 1
                if ok == m: found.append(f"+{o} {nm}")
        out.append(f"t{t}: " + (", ".join(found) if found else f"no match (v0 = {tuple(round(x, 5) for x in sample)})"))
    print(f"{stem[-7:]} stride {stride}: " + " | ".join(out))
