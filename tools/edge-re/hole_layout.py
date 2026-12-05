"""Per job: the term's attribute slot (from the hole) vs stride and context fields."""
import struct, sys, glob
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
    blk = struct.unpack_from("<I", regs, 84 * 16)[0] & 0x3FFFF
    hole = struct.unpack_from(">I", pre, blk + 4)[0]
    stride = struct.unpack_from(">I", pre, blk + 0x34)[0]
    hd = next((d for ea, s, d in puts if ea == hole), b"")
    slot, words = None, [struct.unpack_from(">I", hd, i)[0] for i in range(0, len(hd) - 3, 4)]
    for i, w in enumerate(words):
        m = w & 0xFFFC
        if 0x1740 <= m < 0x1780 and (w >> 18) & 0x7FF == 1: slot = (m - 0x1740) // 4
    w = lambda c, off: struct.unpack_from(">I", c, CTX + off)[0]
    print(f"{stem[-7:]} stride={stride} slot={slot}  cfg={pre[CTX:CTX+4].hex()} +140={w(pre,0x140):08X} +144={w(pre,0x144):08X} "
          f"+148={w(pre,0x148):08X} +15C={w(pre,0x15C):X} +160={w(pre,0x160):08X} blk+30={struct.unpack_from('>I', pre, blk+0x30)[0]} "
          f"blk+38={struct.unpack_from('>I', pre, blk+0x38)[0]:08X} blk+3C={struct.unpack_from('>I', pre, blk+0x3C)[0]:X}")
    print("      hole: " + " ".join(f"{x:08X}" for x in words))
