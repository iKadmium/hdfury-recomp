"""Positions from the job's parameter block (r84): int16 * scale + offset, at its stride."""
import struct, sys, glob
CTX = 0x3F680
tp = tt = 0
for post in sorted(glob.glob(sys.argv[1] + "_*.ls")):
    if post.count(".") > 1: continue
    stem = post[:-3]
    pre = open(stem + ".pre.ls", "rb").read(); ls = open(post, "rb").read()
    regs = open(stem + ".pre.regs", "rb").read()
    reg = lambda n: struct.unpack_from("<I", regs, n * 16)[0] & 0x3FFFF
    nv, ni = struct.unpack_from(">HH", ls, CTX + 8)
    src, blk = reg(82), reg(84)
    scale = struct.unpack_from(">3f", pre, blk + 0x10)
    off = struct.unpack_from(">3f", pre, blk + 0x20)
    ncomp, stride = struct.unpack_from(">II", pre, blk + 0x30)
    t0 = struct.unpack_from(">I", ls, CTX + 0x10)[0]
    ok = 0
    for i in range(nv):
        r = struct.unpack_from(">hhh", pre, src + stride * i)
        q = struct.unpack_from(">3f", ls, t0 + 16 * i)
        # float32 arithmetic, as the SPU does it
        d = [struct.unpack(">f", struct.pack(">f", a * s + o))[0] for a, s, o in zip(r, scale, off)]
        if all(abs(x - y) <= 1e-4 * max(1.0, abs(y)) for x, y in zip(d, q)): ok += 1
    tp += ok; tt += nv
    print(f"{stem[-7:]}: nv={nv:5d} stride={stride:2d} n={ncomp} scale={tuple(round(s,6) for s in scale)} "
          f"offset={tuple(round(o,3) for o in off)}  positions {ok}/{nv}")
print(f"\nall jobs: {tp}/{tt} positions match")
