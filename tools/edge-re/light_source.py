"""For lit jobs: the light records at the term buffer, and the GETs that brought them."""
import sys, struct
sys.path.insert(0, "/workspace/tools/edge-re")
from capture_lib import jobs
n = 0
for j in jobs(sys.argv[1]):
    if j["term"] is None: continue
    nv = j["nv"]
    if all(j["term"][4*i:4*i+4] == b"\xff\xff\xff\x00" for i in range(nv)): continue
    a = j["term_lsa"]
    print(f"{j['stem'][-7:]} term @0x{a:05X}; at culling, from term-32:")
    for r in range(0, 128, 32):
        f = struct.unpack_from(">8f", j["ls"], a - 32 + r)
        print("    " + " ".join(f"{x:10.4f}" for x in f))
    g2 = open(j["stem"] + ".gets2", "rb").read()
    gets2 = [struct.unpack_from("<3I", g2, o) for o in range(0, len(g2), 12)]
    before = set(j["gets"])
    new = [g for g in gets2 if g not in before]
    print("    GETs since the job started: " + ", ".join(f"ea=0x{ea:08X} {s}B->0x{l:05X}" for ea, s, l in new[-12:]))
    # does any of them land on the light records?
    for ea, s, l in new:
        if l <= a < l + s or l <= a - 32 < l + s:
            print(f"    -> the light records came with ea=0x{ea:08X} ({s} B to LS 0x{l:05X})")
    n += 1
    if n >= 4: break
