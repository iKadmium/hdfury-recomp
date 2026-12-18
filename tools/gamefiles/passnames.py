#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# The names behind the materials' technique keys (docs/RENDERER.md, "Pass
# keys"): each key word is CRC-32 of a name, without the final inversion. The
# names join parts the executable keeps together (HalfBright, Sun, Spot0, ...)
# in a fixed order; this generates every such name, keeps those a material
# uses, and prints the families and passes with how many techniques use each.
#   passnames.py <dir of extracted .rcsmaterial files> [out.json]
import itertools, json, os, sys, zlib, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rcsmaterial

def key(name):
    return (zlib.crc32(name.encode()) ^ 0xFFFFFFFF) & 0xFFFFFFFF

FAMILIES = ['Static', 'StaticUncompressed', 'StaticQuake', 'RigidBody']
PASSES = ['ZAlphaOnly', 'AmbientShadow', 'SunOcclusionLightmap', 'SunOcclusionVertex']

def lit_names():
    A = ['', 'ShadowToAlpha', 'HalfBright']
    B = ['', 'ZoneMode', 'ZoneTrans']
    C = ['', 'Ambient', 'IBL', 'IleLightmap', 'IleVertex']
    S = ['', 'Sun']
    M = ['', 'ShadowMap']
    SP = ['', 'Spot0', 'Spot1', 'Spot2', 'Spot3']
    SV = ['', 'SVC0', 'SVC1']
    for parts in itertools.product(A, B, C, S, M, SP, SV):
        n = ''.join(parts)
        if n: yield n

if __name__ == '__main__':
    uses = collections.Counter()
    fams = collections.Counter()
    for r, _, fs in os.walk(sys.argv[1]):
        for f in fs:
            for t in rcsmaterial.parse(open(os.path.join(r, f), 'rb').read()):
                fams[t['key'][0]] += 1
                uses[t['key'][1]] += 1
    names = {key(n): n for n in list(lit_names()) + PASSES}
    fam_names = {key(n): n for n in FAMILIES}
    out = {'%08x' % k: names[k] for k in uses if k in names}
    print('families:', {fam_names.get(k, '%08x' % k): n for k, n in fams.items()})
    print('pass words named: %d of %d' % (len(out), len(uses)))
    for k, n in sorted(uses.items(), key=lambda kv: -kv[1]):
        print('%08x %6d %s' % (k, n, names.get(k, '?')))
    if len(sys.argv) > 2:
        json.dump(out, open(sys.argv[2], 'w'), indent=0)
