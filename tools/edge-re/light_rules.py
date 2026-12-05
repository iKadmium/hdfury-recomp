"""Check the lit rule (N.L > 0, d < max(w, 1/w)) and colour ratios over all lit jobs; fit A."""
import sys, struct, math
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
tp = fp = fn = tn = 0
col_ok = col_bad = 0
rows = []
for j in jobs(sys.argv[1]):
    if j["term"] is None: continue
    Ls = lights_of(j)
    if not Ls: continue
    nv = j["nv"]
    for i in range(nv):
        t = j["term"][4*i:4*i+4]
        v = table(j, 3, i); n = table(j, 1, i)
        hit = None
        for l in Ls:
            r = max(l[7], 1 / l[7]) if l[7] > 0 else 0
            dx = [l[a] - v[a] for a in range(3)]; d = math.sqrt(sum(x * x for x in dx))
            nl = sum(n[a] * dx[a] for a in range(3)) / d if d else 0
            if nl > 0 and d < r and (hit is None or d / r < hit[0]): hit = (d / r, nl, l)
        islit = t != b"\xff\xff\xff\x00"
        if hit and islit: tp += 1
        elif hit and not islit: fp += 1
        elif islit: fn += 1
        else: tn += 1
        if hit and islit:
            C = hit[2][4:7]; m = max(C)
            exp = [round(t[0] * C[k] / m) for k in range(3)]
            if all(abs(exp[k] - t[k]) <= 1 for k in range(3)): col_ok += 1
            else: col_bad += 1
            rows.append((hit[0], hit[1], t[0], t[3]))
print(f"lit rule: {tp} lit as predicted, {tn} unlit as predicted, {fp} predicted lit but unlit, {fn} lit but not predicted")
print(f"colour = R x C/max(C): {col_ok} match (within 1), {col_bad} don't")
# A ~ a + b*nl + c*(d/r)
X = [(1.0, r[1], r[0]) for r in rows]; Y = [r[3] for r in rows]
n = 3; M = [[sum(x[a] * x[b] for x in X) for b in range(n)] for a in range(n)]; vv = [sum(x[a] * y for x, y in zip(X, Y)) for a in range(n)]
for c in range(n):
    for r_ in range(n):
        if r_ != c:
            f = M[r_][c] / M[c][c]; M[r_] = [a - f * b for a, b in zip(M[r_], M[c])]; vv[r_] -= f * vv[c]
co = [vv[c] / M[c][c] for c in range(n)]
err = [abs(co[0] + co[1] * x[1] + co[2] * x[2] - y) for x, y in zip(X, Y)]
print(f"A ~ {co[0]:.2f} + {co[1]:.2f}*N.L + {co[2]:.2f}*(d/r): mean |err| {sum(err)/len(err):.2f}, max {max(err):.1f} over {len(rows)} lit vertices")
R = sorted(r[2] for r in rows)
print(f"R over lit vertices: min {R[0]}, quartiles {R[len(R)//4]} {R[len(R)//2]} {R[3*len(R)//4]}, max {R[-1]}")
