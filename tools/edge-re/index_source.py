"""Is Edge's output index list already in local store before decoding?"""
import struct, sys, glob
CTX = 0x3F680
for p in sorted(glob.glob(sys.argv[1] + "_*.puts")):
    stem = p[:-5]
    pre = open(stem + ".pre.ls", "rb").read(); ls = open(stem + ".ls", "rb").read()
    a_ls = open(stem + ".a.ls", "rb").read()
    raw = open(p, "rb").read()
    puts, o = [], 0
    while o + 16 <= len(raw):
        ea, size, lsa, _ = struct.unpack_from("<4I", raw, o)
        puts.append((ea, size, lsa, raw[o + 16:o + 16 + size])); o += 16 + size
    nv, ni = struct.unpack_from(">HH", ls, CTX + 8)
    isz = (ni * 2 + 15) & ~15
    idx = next((d for ea, s, l, d in puts[:3] if s == isz), None)
    if idx is None:
        print(f"{stem[-7:]}: no index list found among the first PUTs"); continue
    out = idx[:ni * 2]
    def where(buf, needle):
        r, at = [], 0
        while True:
            at = buf.find(needle, at)
            if at < 0: return r
            r.append(at); at += 1
    w_pre = where(pre, out[:32]); w_a = where(a_ls, out[:32])
    full_pre = [h for h in w_pre if pre[h:h + len(out)] == out]
    # little-endian or u32 variants
    le = struct.pack("<%dH" % min(16, ni), *struct.unpack(">%dH" % min(16, ni), out[:2 * min(16, ni)]))
    u32 = b"".join(struct.pack(">I", v) for v in struct.unpack(">%dH" % min(8, ni), out[:2 * min(8, ni)]))
    print(f"{stem[-7:]} nv={nv:5d} ni={ni:5d}: first 32 B of the output index list in pre at {[hex(h) for h in w_pre[:4]]} "
          f"(whole list at {[hex(h) for h in full_pre[:2]]}), at job start {[hex(h) for h in w_a[:3]]}; "
          f"LE {[hex(h) for h in where(pre, le)[:2]]}, u32 {[hex(h) for h in where(pre, u32)[:2]]}")
    print("     output starts: " + " ".join(f"{v}" for v in struct.unpack(">12H", out[:24])))
