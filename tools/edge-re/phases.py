"""Trace an Edge job through its four local-store snapshots (a, b, pre, post)."""
import struct, sys, glob
CTX = 0x3F680
pre_ = sys.argv[1]
jobs = []
for post in sorted(glob.glob(pre_ + "_*.ls")):
    if post.count(".") > 1: continue
    stem = post[:-3]
    ph = [open(stem + s, "rb").read() for s in (".a.ls", ".b.ls", ".pre.ls", ".ls")]
    nv, ni = struct.unpack_from(">HH", ph[3], CTX + 8)
    jobs.append((nv, ni, stem, ph))
jobs.sort()
print("jobs:", [(a, b) for a, b, _, _ in jobs])
nv, ni, stem, ph = jobs[int(sys.argv[2]) if len(sys.argv) > 2 else 0]
names = ["a (0x6500)", "b (0x6650)", "pre (0x67E8)", "post (0x6830)"]
print(f"\n{stem}: nv={nv} ni={ni}")
def runs(x, y):
    ch = [i for i in range(0, 0x3E000, 16) if x[i:i+16] != y[i:i+16]]
    out = []
    for a in ch:
        if out and a - out[-1][1] <= 64: out[-1][1] = a + 16
        else: out.append([a, a + 16])
    return out
for k in range(3):
    r = runs(ph[k], ph[k + 1])
    print(f"{names[k]} -> {names[k+1]}: " + ", ".join(f"0x{a:05X}+{b-a}" for a, b in r[:20]) + (" ..." if len(r) > 20 else ""))
for k in range(4):
    b = ph[k]
    print(f"\n{names[k]}: cfg {b[CTX:CTX+16].hex()}")
    for a in (0x20800,):
        for row in range(4):
            q = a + row * 32
            print(f"  {q:05X}  " + " ".join(b[q+i:q+i+4].hex() for i in range(0, 32, 4)))
