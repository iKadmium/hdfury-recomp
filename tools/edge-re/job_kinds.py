"""Job kinds: Edge configuration + layout words (edge_inv.bin.ctx)."""
import struct, sys, collections
data = open(sys.argv[1], "rb").read()
REC = 16 + 1024 + 64 * 64
n = len(data) // REC
kinds = collections.Counter()
counts = collections.defaultdict(list)
for i in range(n):
    o = i * REC
    blk = data[o + 16:o + 16 + 1024]
    cfg = blk[:16]
    nv, ni = struct.unpack_from(">HH", cfg, 8)
    w = lambda off: struct.unpack_from(">I", blk, off)[0]
    flav = struct.unpack_from("<I", data, o + 12)[0]
    # identity in the 3x4 at +0xA0 = static geometry
    static = w(0xA0) == 0x3F800000 and w(0xA4) == 0 and w(0xB4) == 0x3F800000 and w(0xC8) == 0x3F800000
    key = (cfg[0:8].hex(), f"{w(0x140):08X}", f"{w(0x15C):X}", f"{w(0x160):08X}",
           f"vp={w(0xD4):08X}", "static" if static else "moving", f"cull{flav}")
    kinds[key] += 1
    counts[key].append((nv, ni))
print(f"{len(kinds)} distinct kinds over {n} jobs\n")
print("config bytes 0-7      +140      +15C +160      viewport          geometry cull   jobs  verts(min/avg/max)  idx(avg)")
for k, c in kinds.most_common(40):
    v = [a for a, b in counts[k]]; ix = [b for a, b in counts[k]]
    print(f"{k[0]}  {k[1]}  {k[2]:>3}  {k[3]}  {k[4]:16s} {k[5]:7s} {k[6]:6s} {c:5d}  "
          f"{min(v):4d}/{sum(v)/len(v):6.0f}/{max(v):5d}  {sum(ix)/len(ix):7.0f}")
cfgs = collections.Counter(k[0] for k in kinds.elements())
print("\nby configuration bytes 0-7 alone:", cfgs.most_common(12))
