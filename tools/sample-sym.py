# Symbolize a PS3_SAMPLE_RVAS file (runtime sampler, patch 0031) for one thread.
#
#   PS3_SAMPLE=1 PS3_SAMPLE_DRAIN=1 PS3_SAMPLE_RVAS=<win path> ...   (or PS3_SAMPLE_MAIN=1)
#   tools/dev.sh python3 /workspace/tools/sample-sym.py <rva file> [last ms, default 45000] [rows]
#
# Prints samples outside the executable by module, each with the executable
# function that called in (a wait in ntdll from frame_clock, a getenv in
# ucrtbase from vk_zp_setup), then the executable's own functions.
import subprocess, collections, sys
# usage: rvasym2.py <rva file> <last ms window>
L = open(sys.argv[1]).read().splitlines()
win = int(sys.argv[2]) if len(sys.argv) > 2 else 45000
mods = {}; blocks = []; cur = []
for l in L:
    if l.startswith('# mod '):
        _, _, i, n = l.split(None, 3); mods[int(i)] = n
    elif l.startswith('# '):
        blocks.append((int(l.split()[1]), cur)); cur = []
    elif l.strip():
        f = l.split(); cur.append((int(f[0], 16), int(f[1], 16) if len(f) > 1 else 0, int(f[2]) if len(f) > 2 else 63))
end = blocks[-1][0]
S = [x for t, b in blocks if t >= end - win for x in b]
tot = len(S)
addrs = sorted({r for r, c, m in S if r} | {c for r, c, m in S if not r and c})
exe = "/workspace/build/windows-x64-release/game/hdfury.exe"
q = "\n".join("0x%x" % a for a in addrs)
out = subprocess.run(["/usr/bin/llvm-symbolizer-19", "--obj=" + exe, "--relative-address", "--no-inlines", "--functions=short"],
                     input=q, capture_output=True, text=True).stdout.strip().split("\n\n")
name = {a: o.split("\n")[0] for a, o in zip(addrs, out)}
inexe = collections.Counter(); mod = collections.Counter(); bymod = collections.defaultdict(collections.Counter)
for r, c, mi in S:
    if r: inexe[name.get(r, '?')] += 1
    else:
        m = mods.get(mi, "?")
        mod[m] += 1
        bymod[m][name.get(c, "?") if c else "(no exe frame)"] += 1
print(tot, 'samples in the last', win, 'ms')
print('-- outside the exe, by module (with the exe function that called in):')
for m, v in mod.most_common(8):
    print('%5.1f%% %s' % (100 * v / tot, m))
    for f, w in bymod[m].most_common(6): print('        %5.1f%% %s' % (100 * w / tot, f))
print('-- inside the exe:')
for k, v in inexe.most_common(int(sys.argv[3]) if len(sys.argv) > 3 else 30): print('%5.1f%% %s' % (100 * v / tot, k))
