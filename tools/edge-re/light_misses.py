"""Misclassified vertices under the lit rule: which light, its w, the distances."""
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
fps = collections.Counter(); fns = collections.Counter(); ex = []
for j in jobs(sys.argv[1]):
    if j["term"] is None: continue
    Ls = lights_of(j)
    if not Ls: continue
    for i in range(j["nv"]):
        t = j["term"][4*i:4*i+4]; islit = t != b"\xff\xff\xff\x00"
        v = table(j, 3, i); n = table(j, 1, i)
        info = []
        for k, l in enumerate(Ls):
            dx = [l[a] - v[a] for a in range(3)]; d = math.sqrt(sum(x * x for x in dx))
            nl = sum(n[a] * dx[a] for a in range(3)) / d if d else 0
            info.append((k, d, nl, l[7], tuple(l[4:7])))
        pred = any(nl > 0 and d < max(w, 1 / w) for k, d, nl, w, c in info if w > 0)
        if pred != islit:
            # nearest facing light
            f = [x for x in info if x[2] > 0]
            near = min(f, key=lambda x: x[1]) if f else min(info, key=lambda x: x[1])
            key = (round(near[3], 4), near[4])
            (fps if pred else fns)[key] += 1
            if len(ex) < 16: ex.append((j["stem"][-3:], "FP" if pred else "FN", t.hex(), near))
print("predicted lit but unlit, by nearest facing light (w, colour):", fps.most_common(6))
print("lit but not predicted, by nearest facing light (w, colour):", fns.most_common(6))
for e in ex:
    k, d, nl, w, c = e[3]
    print(f"   job {e[0]} {e[1]} term {e[2]}  L{k} d={d:.4f} nl={nl:+.3f} w={w:.4f} (1/w={1/w:.4f}) C={c}")
