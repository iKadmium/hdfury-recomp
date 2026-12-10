#!/usr/bin/env python3
"""Summarize a frame timeline (game/frame_timeline.cpp, HDFURY_TIMELINE).

    timeline.py <file> [--last S] [--slow MS]

Per frame (present to present): its length, how much of it the drain was
busy, how long the game thread sat in its poll-wait, and vblanks. Then the
same for the slow frames (longer than --slow ms, default 17.5) against the
rest, and the first few slow frames in detail.
"""
import argparse, collections, statistics

ap = argparse.ArgumentParser()
ap.add_argument("file"); ap.add_argument("--last", type=float, default=30)
ap.add_argument("--slow", type=float, default=17.5)
ap.add_argument("--show", type=int, default=6)
a = ap.parse_args()

ev = []
for l in open(a.file, errors="replace"):
    f = l.split()
    if len(f) == 5:
        try: ev.append((int(f[0]), f[1], int(f[2]), int(f[3], 16), int(f[4], 16)))
        except ValueError: pass
ev.sort()
end = ev[-1][0]
ev = [e for e in ev if e[0] >= end - a.last * 1e6]

presents = [e[0] for e in ev if e[1] == "P"]
frames = []
open_d = {}; open_g = {}; open_p = None
busy = []   # (start, end) intervals of each kind
spans = collections.defaultdict(list)
for t, k, tid, x, y in ev:
    if k in "DGP": (open_d if k == "D" else open_g if k == "G" else spans.setdefault("_p", [])).__setitem__(tid, t) if k != "P" else None
    if k == "P": open_p = t
    elif k == "p" and open_p is not None: spans["present"].append((open_p, t)); open_p = None
    elif k == "d" and tid in open_d: spans["drain"].append((open_d.pop(tid), t))
    elif k == "g" and tid in open_g: spans["wait"].append((open_g.pop(tid), t))
vbl = [e[0] for e in ev if e[1] == "V"]

def overlap(kind, s, e):
    return sum(max(0, min(e, b) - max(s, a_)) for a_, b in spans[kind] if b > s and a_ < e) / 1000

for s, e in zip(presents, presents[1:]):
    frames.append(dict(len=(e - s) / 1000, drain=overlap("drain", s, e), wait=overlap("wait", s, e),
                       present=overlap("present", s, e), vbl=sum(1 for v in vbl if s <= v < e), t=s))

print(f"{len(frames)} frames in the last {a.last:.0f} s, {len(frames) / a.last:.1f} fps")
def row(name, fs):
    if not fs: return
    m = lambda k: statistics.mean(f[k] for f in fs)
    print(f"  {name:6} n={len(fs):5}  frame {m('len'):6.2f} ms | drain busy {m('drain'):6.2f} | game waiting {m('wait'):6.2f}"
          f" | present {m('present'):5.2f} | vblanks {m('vbl'):.2f}")
lens = sorted(f["len"] for f in frames)
print("  frame ms p50 %.2f p90 %.2f p99 %.2f max %.2f" % (lens[len(lens) // 2], lens[int(len(lens) * .9)], lens[int(len(lens) * .99)], lens[-1]))
slow = [f for f in frames if f["len"] > a.slow]
row("all", frames); row("normal", [f for f in frames if f["len"] <= a.slow]); row("slow", slow)
hist = collections.Counter(round(f["len"] / 16.667) for f in frames)
print("  vblank periods per frame:", dict(sorted(hist.items())))

# detail: the events around the first few slow frames
t0 = ev[0][0]
for f in slow[:a.show]:
    s = f["t"]; e = s + f["len"] * 1000
    print(f"\n-- slow frame at {(s - t0) / 1e6:.3f} s: {f['len']:.2f} ms")
    last = None
    for t, k, tid, x, y in ev:
        if t < s - 2000: continue
        if t > e + 500: break
        if k in "Dd":   # condense runs of drain passes
            if last and last[0] == "D-run" and t - last[2] < 300: last[2] = t; last[1] += k == "D"; continue
            if last: print(f"   {(last[3] - s) / 1000:7.2f}..{(last[2] - s) / 1000:7.2f} ms  drain x{last[1]} (flips {last[4]:x})")
            last = ["D-run", int(k == "D"), t, t, x]; continue
        if last: print(f"   {(last[3] - s) / 1000:7.2f}..{(last[2] - s) / 1000:7.2f} ms  drain x{last[1]} (flips {last[4]:x})"); last = None
        print(f"   {(t - s) / 1000:7.2f} ms  {k} tid{tid} {x:x} {y:x}")
