"""First look at out/edge_inv.bin (HDFURY_EDGE_INVENTORY records)."""
import struct, sys, collections
data = open(sys.argv[1], "rb").read()
REC = 4 + 4 + 8 + 32 + 8 * 64
n = len(data) // REC
jobs = []
for i in range(n):
    o = i * REC
    magic, seq, us = struct.unpack_from("<IIQ", data, o)
    r = struct.unpack_from("<8I", data, o + 16)
    blocks = [data[o + 48 + k * 64: o + 48 + (k + 1) * 64] for k in range(8)]
    jobs.append((seq, us, r, blocks))
print(f"{n} jobs over {jobs[-1][1]/1e6:.2f} s = {n/(jobs[-1][1]/1e6):.0f} jobs/s")
for k in range(8):
    vals = collections.Counter(j[2][k] for j in jobs)
    blocks = collections.Counter(j[3][k] for j in jobs)
    lo, hi = min(vals), max(vals)
    print(f"r{3+k}: {len(vals):5d} distinct values, range 0x{lo:X}..0x{hi:X}; top {[(hex(v), c) for v, c in vals.most_common(3)]}; "
          f"{len(blocks)} distinct 64-byte blocks")
def hx(b):
    return " ".join(b[i:i+4].hex() for i in range(0, len(b), 4))
for j in jobs[:3]:
    print(f"\njob {j[0]} t={j[1]}us args " + " ".join(f"0x{x:X}" for x in j[2]))
    for k in range(8):
        print(f"  r{3+k} -> {hx(j[3][k][:32])}")
        print(f"          {hx(j[3][k][32:])}")
