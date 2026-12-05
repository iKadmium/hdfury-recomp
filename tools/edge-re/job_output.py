"""A job's outgoing DMA (edge LS dumps + .puts): what goes where."""
import struct, sys, glob
CTX = 0x3F680
def load(stem):
    pre = open(stem + ".pre.ls", "rb").read(); ls = open(stem + ".ls", "rb").read()
    regs = open(stem + ".pre.regs", "rb").read()
    raw = open(stem + ".puts", "rb").read()
    puts, o = [], 0
    while o + 16 <= len(raw):
        ea, size, lsa, _ = struct.unpack_from("<4I", raw, o)
        puts.append((ea, size, lsa, raw[o + 16:o + 16 + size])); o += 16 + size
    return pre, ls, regs, puts
stems = sorted(p[:-5] for p in glob.glob(sys.argv[1] + "_*.puts"))
rows = []
for stem in stems:
    pre, ls, regs, puts = load(stem)
    nv, ni = struct.unpack_from(">HH", ls, CTX + 8)
    rows.append((nv, stem))
rows.sort()
stem = rows[int(sys.argv[2]) if len(sys.argv) > 2 else 0][1]
pre, ls, regs, puts = load(stem)
reg = lambda n: struct.unpack_from("<I", regs, n * 16)[0]
nv, ni = struct.unpack_from(">HH", ls, CTX + 8)
blk = reg(84) & 0x3FFFF
hole = struct.unpack_from(">I", pre, blk + 4)[0]
stride = struct.unpack_from(">I", pre, blk + 0x34)[0]
src = reg(82) & 0x3FFFF
print(f"{stem}: nv={nv} ni={ni} stride={stride} hole EA=0x{hole:08X} hole size={ls[CTX+1]*16}")
for ea, size, lsa, data in puts:
    tag = "HOLE" if ea == hole else ""
    print(f"  PUT ea=0x{ea:08X} size={size:6d} from LS 0x{lsa:05X} {tag}")
    print("      " + " ".join(data[i:i+4].hex() for i in range(0, min(size, 48), 4)))
# the input records, for comparison
print("\ninput records (first 3):")
for i in range(3):
    print("      " + pre[src + stride * i: src + stride * (i + 1)].hex(" ", 2))
