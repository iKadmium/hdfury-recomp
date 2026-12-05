"""Where a job's index list and vertex records come from (main-memory EAs)."""
import struct, sys, glob
CTX = 0x3F680
for g in sorted(glob.glob(sys.argv[1] + "_*.gets")):
    stem = g[:-5]
    ls = open(stem + ".ls", "rb").read(); pre = open(stem + ".pre.ls", "rb").read()
    regs = open(stem + ".pre.regs", "rb").read()
    raw = open(g, "rb").read()
    gets = [struct.unpack_from("<3I", raw, o) for o in range(0, len(raw), 12)]
    nv, ni = struct.unpack_from(">HH", ls, CTX + 8)
    reg = lambda n: struct.unpack_from("<I", regs, n * 16)[0] & 0x3FFFF
    src, blk = reg(82), reg(84)
    stride = struct.unpack_from(">I", pre, blk + 0x34)[0]
    def covering(lsa, n):
        return [(ea, size, l) for ea, size, l in gets if l <= lsa < l + size]
    ig = covering(0x14800, ni * 2)
    vg = covering(src, nv * stride)
    pg = covering(blk, 0x40)
    fmt = lambda xs: ", ".join(f"ea=0x{ea:08X} {size}B->LS 0x{l:05X}" for ea, size, l in xs[-2:]) or "none"
    print(f"{stem[-7:]} nv={nv:5d} ni={ni:5d} stride={stride}: indices <- {fmt(ig)} | vertices <- {fmt(vg)} | params <- {fmt(pg)}")
print("\nall GETs of the last job:")
for ea, size, l in gets:
    print(f"   ea=0x{ea:08X} size={size:6d} -> LS 0x{l:05X}")
