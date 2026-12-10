#!/usr/bin/env python3
"""Summarize a frame timeline (game/frame_timeline.cpp, HDFURY_TIMELINE).

    timeline.py <file> [--last S]

A frame here runs from one flip the drain reaches to the next. Per frame:
  periods  vblank periods between the two flips (1 = on time)
  work     the drain passes that did work (ms of the RSX thread)
  gated    time the drain was held at the flip (GCM_FLIP_VSYNC_STALL) while
           the next frame's commands were already waiting
  wait     the game thread in its poll-wait for the reference register
Then the frames that missed a vblank, against those that did not.
"""
import argparse, collections, statistics

ap = argparse.ArgumentParser()
ap.add_argument("file"); ap.add_argument("--last", type=float, default=30)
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

flips = []          # times the drain stopped at a flip
work = []           # (start, end) of drain passes that did work
gated = []          # (time, backlog bytes) of passes turned away by the gate
waits = []          # (start, end) of game poll-waits
dstart = {}; gstart = {}
for t, k, tid, x, y in ev:
    if k == "D": dstart[tid] = t
    elif k == "d" and tid in dstart:
        s = dstart.pop(tid); why = chr(y >> 24) if y >> 24 else "?"; n = y & 0xFFFFFF
        if why == "g": gated.append((t, n))
        elif why == "f": work.append((s, t)); flips.append(t)
        elif n: work.append((s, t))
    elif k == "G": gstart[tid] = t
    elif k == "g" and tid in gstart: waits.append((gstart.pop(tid), t))

def overlap(spans, s, e):
    return sum(max(0, min(e, b) - max(s, a_)) for a_, b in spans if b > s and a_ < e) / 1000

frames = []
for s, e in zip(flips, flips[1:]):
    g = [t for t, n in gated if s <= t < e and n > 0]
    held = (max(g) - min(g)) / 1000 if len(g) > 1 else 0
    frames.append(dict(len=(e - s) / 1000, periods=max(1, round((e - s) / 16667)),
                       work=overlap(work, s, e), gated=held, wait=overlap(waits, s, e)))

print(f"{len(frames)} frames (flip to flip) in the last {a.last:.0f} s: {len(frames) / a.last:.1f} fps")
print("  vblank periods per frame:", dict(sorted(collections.Counter(f["periods"] for f in frames).items())))
def row(name, fs):
    if not fs: return
    m = lambda k: statistics.mean(f[k] for f in fs)
    q = lambda k, p: sorted(f[k] for f in fs)[min(len(fs) - 1, int(len(fs) * p))]
    print(f"  {name:8} n={len(fs):5} | RSX work {m('work'):5.2f} ms (p90 {q('work', .9):5.2f}) | "
          f"held at the gate with work queued {m('gated'):4.2f} ms | game waiting {m('wait'):5.2f} ms")
row("on time", [f for f in frames if f["periods"] == 1])
row("late", [f for f in frames if f["periods"] > 1])
w = sorted(f["work"] for f in frames)
print("  RSX work per frame: p50 %.2f  p90 %.2f  p99 %.2f  max %.2f ms; over 16.7 ms: %d" %
      (w[len(w) // 2], w[int(len(w) * .9)], w[int(len(w) * .99)], w[-1], sum(1 for x in w if x > 16.67)))
