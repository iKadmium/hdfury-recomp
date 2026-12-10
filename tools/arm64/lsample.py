#!/usr/bin/env python3
"""Summarize a game/linux_sampler.cpp profile (HDFURY_LSAMPLE=<file>).

    lsample.py <samples file> <unstripped binary> [--last S] [--top N] [--hz HZ]

Per thread: CPU time (on-CPU samples / HZ) and the hottest functions with
their callers; time asleep (wait samples x 10 ms) by syscall and the code that
waited. Needs llvm-symbolizer (the dev container has it).
"""
import argparse, collections, glob, subprocess, sys

SYSCALLS = {  # aarch64 numbers (asm-generic); x86-64 differs
    98: "futex", 73: "ppoll", 22: "epoll_pwait", 101: "nanosleep", 115: "clock_nanosleep",
    63: "read", 64: "write", 29: "ioctl", 124: "sched_yield", 72: "pselect6",
}

ap = argparse.ArgumentParser()
ap.add_argument("samples"); ap.add_argument("binary")
ap.add_argument("--last", type=float, default=0, help="only the last S seconds")
ap.add_argument("--top", type=int, default=6)
ap.add_argument("--hz", type=float, default=1000)
a = ap.parse_args()

lines = open(a.samples, errors="replace").read().splitlines()
names, marks = {}, []
for i, l in enumerate(lines):
    if l.startswith("# T "):
        _, _, tid, *nm = l.split(" "); names[int(tid)] = " ".join(nm)
    elif l.startswith("# t "):
        marks.append((int(l.split()[2]), i))
start = 0
if a.last and marks:
    end_t = marks[-1][0]
    start = next((i for t, i in marks if t >= end_t - a.last * 1000), 0)
secs = (marks[-1][0] - next((t for t, i in marks if i >= start), marks[0][0])) / 1000 if marks else 0

cpu = collections.defaultdict(list); wait = collections.defaultdict(list)
rounds = 0
for l in lines[start:]:
    f = l.split()
    try:   # the last line can be cut short when the game is killed
        if l.startswith("C ") and len(f) >= 4:
            cpu[int(f[1])].append((int(f[2]), [int(x, 16) for x in f[3:]]))
        elif l.startswith("# w"):
            rounds += 1
        elif l.startswith("W ") and len(f) >= 4:
            wait[int(f[1])].append((int(f[2]), [int(x, 16) for x in f[3:]]))
    except ValueError:
        pass

addrs = set()
for v in cpu.values():
    for _, s in v: addrs.update(x for x in s[:3] if x)
for v in wait.values():
    for _, s in v: addrs.update(x for x in s[:3] if x)
addrs = sorted(addrs)
sym = {}
if addrs:
    tool = (glob.glob("/usr/bin/llvm-symbolizer*") or ["llvm-symbolizer"])[0]
    out = subprocess.run([tool, "--obj=" + a.binary, "--functions=short", "--no-inlines"],
                         input="\n".join("0x%x" % x for x in addrs), capture_output=True, text=True).stdout
    for x, blk in zip(addrs, out.strip().split("\n\n")):
        n = blk.split("\n")[0]
        sym[x] = n if len(n) < 70 else n[:67] + "..."
S = lambda x: sym.get(x, "?") if x else "(outside the exe)"

print(f"{secs:.0f} s of samples{' (last %.0f s)' % a.last if a.last else ''}; CPU at {a.hz:.0f}/s per thread, "
      f"{rounds / secs if secs else 0:.0f} wait rounds/s")
weight = lambda t: sum(w for w, _ in cpu.get(t, []))
tids = sorted(set(cpu) | set(wait), key=lambda t: -weight(t))
for t in tids:
    c, w = cpu.get(t, []), wait.get(t, [])
    cw = weight(t)
    cpu_pct = 100 * cw / a.hz / secs if secs else 0
    wait_pct = 100 * len(w) / rounds if rounds else 0
    if cpu_pct < 1: continue
    print(f"\n== {names.get(t, '?')} [{t}]: CPU {cpu_pct:.0f}%, asleep {wait_pct:.0f}%")
    leaf = collections.Counter()
    for wt, s in c:
        k = S(s[0]) if s and s[0] else "(outside the exe) <- " + (S(s[1]) if len(s) > 1 else "?")
        leaf[k] += wt
    for k, n in leaf.most_common(a.top):
        print(f"   {100 * n / cw:5.1f}%  {k}")
    if w:
        why = collections.Counter()
        for nr, s in w:
            first = next((x for x in s if x), 0)
            why[f"{SYSCALLS.get(nr, 'sys %d' % nr)} <- {S(first)}"] += 1
        print("   asleep in:")
        for k, n in why.most_common(4):
            print(f"   {100 * n / len(w):5.1f}%  {k}")
