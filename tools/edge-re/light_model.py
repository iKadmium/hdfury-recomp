"""Edge's per-vertex light, as reconstructed from the job module, checked against captures.

usage: light_model.py <prefix> lo pow [job numbers...]
Needs HDFURY_EDGE_LSDUMP captures with .pre.ls, .pre.regs, .lights (the light
list from main memory at job start), and the final .ls / .puts for the term.
Inputs are only what a native implementation has at job start: the vertex
records, the parameter block, the context's matrix and the light list. With
job numbers it prints, per job, the lights, their box distances and whether
Edge kept them.
"""

import sys, struct, math, collections
sys.path.insert(0, "/workspace/tools/edge-re")
from capture_lib import jobs, table
def lights_of(j):
    try: g2 = open(j["stem"] + ".gets2", "rb").read()
    except OSError: return []
    gets2 = [struct.unpack_from("<3I", g2, o) for o in range(0, len(g2), 12)]
    lea = struct.unpack_from(">I", j["pre"], j["blk"] + 0x38)[0]
    g = [x for x in gets2 if x[0] == lea]
    if not g: return []
    ea, size, l = g[-1]
    return [struct.unpack_from(">8f", j["ls"], l + 32 * k) for k in range(size // 32)]
def f32(x): return struct.unpack(">f", struct.pack(">f", x))[0]
def encode(c):
    m = max(c[:3])
    if m <= 1e-10: return None
    e = (struct.unpack(">I", struct.pack(">f", m))[0] >> 23) & 255
    s = 256.0 * 2.0 ** (126 - e)
    out = [min(255, int(f32(f32(x * s / 255.0) * 255.0 + 0.5))) for x in c[:3]]
    return bytes(out + [min(255, e + 2)])

# ---- the model and the comparison ----

import sys, struct, collections, glob
sys.path.insert(0, "/workspace/tools/edge-re")
from capture_lib import load, CTX
def sx(c, b): return c - (1 << b) if c & (1 << (b - 1)) else c
def pn(c, b): return (2 * sx(c, b) + 1) / ((1 << b) - 1)
VAR = sys.argv[2]; MODE = sys.argv[3]; sys.argv = sys.argv[:3] + sys.argv[4:]; DBG = len(sys.argv) > 3; ONLY = sys.argv[3:]
tot = collections.defaultdict(collections.Counter)
for post in sorted(glob.glob(sys.argv[1] + "_*.ls")):
    if post.count(".") > 1: continue
    stem = post[:-3]
    try: j = load(stem)
    except Exception: continue
    if j["term"] is None: continue
    if ONLY and stem[-3:] not in ONLY: continue
    try: raw = open(stem + ".lights", "rb").read()
    except OSError: continue
    Ls = [struct.unpack_from(">8f", raw, o) for o in range(0, len(raw), 32)]
    if not Ls: continue
    keep = [l[:7] + (1.0 / l[7],) for l in Ls if l[7] > 0]
    pre = j["pre"]; blk = j["blk"]
    regs = open(stem + ".pre.regs", "rb").read(); src = struct.unpack_from("<I", regs, 82 * 16)[0] & 0x3FFFF
    sc = struct.unpack_from(">3f", pre, blk + 0x10); of = struct.unpack_from(">3f", pre, blk + 0x20)
    flag = struct.unpack_from(">I", pre, blk + 0x30)[0]; st = j["stride"]
    M = [struct.unpack_from(">4f", pre, CTX + 0xA0 + 16 * r) for r in range(4)]
    c = collections.Counter()
    PN = []
    for i in range(j["nv"]):
        r = struct.unpack_from(">hhh", pre, src + st * i); w = struct.unpack_from(">I", pre, src + st * i + 6)[0]
        P = [a * b + o for a, b, o in zip(r, sc, of)]
        N = [pn(w >> 21, 11), pn((w >> 10) & 0x7FF, 11), pn(w & 0x3FF, 10)] if VAR == "hi" else [pn(w & 0x7FF, 11), pn((w >> 11) & 0x7FF, 11), pn(w >> 22, 10)]
        if flag & 2:
            P = [M[k][0] * P[0] + M[k][1] * P[1] + M[k][2] * P[2] + M[k][3] for k in range(3)]
            N = [M[k][0] * N[0] + M[k][1] * N[1] + M[k][2] * N[2] for k in range(3)]
            ln = math.sqrt(sum(x * x for x in N)) or 1; N = [x / ln for x in N]
        PN.append((P, N))
    lo = [min(p[0][a] for p in PN) for a in range(3)]; hi = [max(p[0][a] for p in PN) for a in range(3)]
    cen = [(a + b) / 2 for a, b in zip(lo, hi)]; half = [(b - a) / 2 for a, b in zip(lo, hi)]
    kept = []
    for l in Ls:
        R = l[7]
        q = [abs(l[a] - cen[a]) - half[a] for a in range(3)]
        d2 = sum(max(x, 0.0) ** 2 for x in q)
        if not d2 > R * R: kept.append(l[:7] + (1.0 / R,))
    if DBG:
        ls_ = lights_of(j)
        edge = [x for x in ls_[:len(ls_)] ]
        print(stem[-7:], 'box', [round(x,1) for x in lo], [round(x,1) for x in hi])
        for l in Ls:
            q = [abs(l[a] - cen[a]) - half[a] for a in range(3)]; d = math.sqrt(sum(max(x, 0.0) ** 2 for x in q))
            inl = any(abs(e[0]-l[0])<1e-3 and abs(e[1]-l[1])<1e-3 and abs(e[7]*l[7]-1)<1e-3 for e in ls_)
            print('    light at (%.1f %.1f %.1f) R %.2f p %.2f  box dist %.2f  edge kept %s' % (l[0], l[1], l[2], l[7], l[3], d, inl))
    for i, (P, N) in enumerate(PN):
        t = j["term"][4*i:4*i+4]
        acc = [0.0] * 3
        for l in kept:
            dx = [l[a] - P[a] for a in range(3)]; d = math.sqrt(sum(x * x for x in dx))
            if not d > 0: continue
            att = max(0.0, 1.0 - l[7] * d)
            nl = max(0.0, sum(N[a] * dx[a] for a in range(3)) / d)
            if MODE == "pow":
                if l[3] == 1.0: f = nl * att
                else:
                    v = dx + [l[3] - 1.0]          # lane 3: light pos.w - vertex w (1.0)
                    sq = [x * x for x in v]
                    rs = [1.0 / math.sqrt(sq[k] + sq[(k + 1) % 4] + sq[(k + 2) % 4]) for k in range(3)]
                    nlq = max(0.0, sum(N[a] * dx[a] * rs[a] for a in range(3)))
                    f = nlq * (att ** l[3] if att > 0 else 0.0)
            elif MODE == "both": f = nl * att + (nl * att ** l[3] if l[3] != 1.0 and att > 0 else 0.0)
            elif MODE == "lin": f = nl * att
            elif MODE == "abspow": f = nl * (att ** abs(l[3]) if att > 0 else 0.0)
            for a in range(3): acc[a] += l[4 + a] * f
        p = encode(acc)
        if t == b"\xff\xff\xff\x00": k = "unlit ok" if p is None else "fp"
        elif p is None: k = "fn"
        else: k = "exact" if p == t else "within 1" if max(abs(a - b) for a, b in zip(p, t)) <= 1 else "off"
        c[k] += 1
    tot[flag].update(c)
    if c["fp"] + c["fn"] + c["off"] > 20: print("  ", stem[-7:], "flag", flag, dict(c))
for f, c in tot.items(): print("flag", f, dict(c))
