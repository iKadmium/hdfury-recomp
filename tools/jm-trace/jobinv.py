r"""Inventory SPURS jobs from a HDFURY_JM_TRACE log.

usage: jobinv.py <trace> <workloads.txt> [jobmods_manifest.json]
workloads.txt: "<data ea hex> <name>" per line, from the log's AddWorkloadWA lines:
  grep 'AddWorkloadWA: pm' race.log | sed 's/.*data=0x\([0-9A-F]*\).*name=\(.*\)/\1 \2/' | sort -u
A job runs from its descriptor GET (192 bytes into LS 0xC00) to the job
manager's exit to the kernel (LS 0x9C0); its queue is the workload whose
data holds the command line GET into LS 0xD00, its module the code GET into
0x4000 (matched against the lifted job module manifest).
"""
import collections, json, statistics, sys
wl = [(int(l.split()[0], 16), l.split(None, 1)[1].strip()) for l in open(sys.argv[2])]
wl.sort()
man = json.load(open(sys.argv[3] if len(sys.argv) > 3 else "build/windows-x64-release/game/jobmods/jobmods_manifest.json"))
items = man if isinstance(man, list) else man.get("modules", list(man.values()))
mods = {}
for x in items:
    ea = x["ea"] if isinstance(x["ea"], int) else int(x["ea"], 16)
    mods[ea] = x["name"].replace("jobmod_", "").split("_")[0]
def queue_of(ea):
    best = None
    for d, n in wl:
        if d <= ea < d + 0x4000: best = n if best is None or d > best[0] else best
    return best or ("?%X" % ea)
# per thread state
class T: pass
st = collections.defaultdict(T)
jobs = []   # dicts
def close(t, ns):
    j = getattr(t, "job", None)
    if j: j["end"] = ns; jobs.append(j)
    t.job = None
for line in open(sys.argv[1]):
    p = line.split()
    ns = int(p[0]); th = p[1]; k = p[2]
    t = st[th]
    if not hasattr(t, "job"): t.job = None; t.line = None; t.mod = None
    if k == "B":
        if t.job is not None:
            t.job["branches"] += 1
            to = int(p[5], 16)
            if t.job.get("entry_ns") is None and to in (0x4030, 0x16030, 0xD8C0): t.job["entry_ns"] = ns
            if to == 0x9C0 and t.job.get("exit_ns") is None: t.job["exit_ns"] = ns
        continue
    ea = int(p[5], 16); size = int(p[7]); lsa = int(p[9], 16)
    if k == "G" and lsa == 0xD00 and size == 128: t.line = ea; continue
    if k == "G" and lsa == 0xC00:
        close(t, ns)
        t.job = {"start": ns, "queue": queue_of(t.line or 0), "desc": ea, "mod": t.mod, "gets": [], "puts": [], "branches": 0, "entry_ns": None, "code_bytes": 0}
        continue
    if t.job is None: continue
    if k == "G" and 0x4000 <= lsa < 0x20000 and ea in mods or (k == "G" and lsa in (0x4000,) ):
        t.mod = mods.get(ea, "?%X" % ea); t.job["mod"] = t.mod; t.job["code_bytes"] += size; continue
    if k == "G" and t.job["mod"] and 0x8000 <= lsa < 0x20000 and t.job["code_bytes"] and (ea - 0x4000) in [m for m in ()]: pass
    if k == "G": t.job["gets"].append((ea, size, lsa))
    else: t.job["puts"].append((ea, size, lsa))
for th, t in st.items(): close(t, None)
jobs = [j for j in jobs if j["end"]]
span = (max(j["end"] for j in jobs) - min(j["start"] for j in jobs)) / 1e9
print("jobs: %d over %.2f s" % (len(jobs), span))
by = collections.defaultdict(list)
for j in jobs: by[(j["queue"], j["mod"])].append(j)
print("%-26s %-14s %8s %9s %9s %8s %8s  %s" % ("queue", "module", "jobs/s", "host us", "core%", "in B", "out B", "typical inputs (size@lsa) / outputs"))
for key, js in sorted(by.items(), key=lambda kv: -sum(j["end"] - j["start"] for j in kv[1])):
    dur = [((j.get("exit_ns") or j["end"]) - j["start"]) / 1000 for j in js]
    ib = statistics.median([sum(g[1] for g in j["gets"]) for j in js]); ob = statistics.median([sum(q[1] for q in j["puts"]) for j in js])
    j0 = js[len(js) // 2]
    ins = " ".join("%d@%X" % (g[1], g[2]) for g in j0["gets"][:6]); outs = " ".join("%d->%08X" % (q[1], q[0]) for q in j0["puts"][:4])
    print("%-26s %-14s %8.0f %9.1f %8.1f%% %8d %8d  in[%s] out[%s]" % (key[0][:26], str(key[1]), len(js) / span, statistics.median(dur), 100 * sum(dur) / 1e6 / span, ib, ob, ins, outs))
