"""Word-by-word survey of Edge's context at the culling call (edge_inv.bin.ctx)."""
import struct, sys, collections
data = open(sys.argv[1], "rb").read()
REC = 16 + 1024 + 64 * 64
n = len(data) // REC
recs = []
for i in range(n):
    o = i * REC
    magic, seq, base, flav = struct.unpack_from("<4I", data, o)
    blk = data[o + 16:o + 16 + 1024]
    recs.append((seq, base, flav, blk))
print(f"{n} contexts; context base: {collections.Counter(r[1] for r in recs).most_common(3)}; "
      f"flavors: {collections.Counter(r[2] for r in recs).most_common(4)}")
# per word (big-endian, as the SPU sees it)
print("\nword  distinct  top values (count)")
for w in range(0, 256):
    vals = collections.Counter(struct.unpack_from(">I", r[3], w * 4)[0] for r in recs)
    if len(vals) == 1 and next(iter(vals)) == 0:
        continue
    top = ", ".join(f"{v:08X}({c})" for v, c in vals.most_common(4))
    lsptr = all(v < 0x40000 and v % 16 == 0 for v in vals) and any(v for v in vals)
    print(f"+{w*4:03X}  {len(vals):7d}  {top}{'   <- LS ptr?' if lsptr else ''}")
