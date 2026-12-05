"""Lit vertices vs Edge's tables (term found through the hole)."""
import sys, struct, collections
sys.path.insert(0, "/workspace/tools/edge-re")
from capture_lib import jobs, table
for j in jobs(sys.argv[1]):
    if j["term"] is None:
        print(f"{j['stem'][-7:]} nv={j['nv']}: no term"); continue
    nv = j["nv"]
    vals = [j["term"][4*i:4*i+4] for i in range(nv)]
    lit = [i for i, v in enumerate(vals) if v != b"\xff\xff\xff\x00"]
    print(f"{j['stem'][-7:]} nv={nv} stride={j['stride']} slot={j['slot']} lit={len(lit)} (term from LS 0x{j['term_lsa']:05X})")
    for i in lit[:5]:
        t3 = table(j, 3, i); t1 = table(j, 1, i)
        print(f"   v{i:4d} {vals[i].hex()}  world({t3[0]:9.3f} {t3[1]:8.3f} {t3[2]:9.3f})  t1({t1[0]:6.3f} {t1[1]:6.3f} {t1[2]:6.3f} {t1[3]:9.3f})")
