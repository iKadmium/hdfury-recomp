#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# .rcsmaterial: a material's technique list, laid out as the game uses it in
# memory with file offsets for pointers (docs/RENDERER.md, "The game's files").
#   rcsmaterial.py <dir of extracted .rcsmaterial files>   counts and checks
# .rcsmaterial as worked out from the in-memory layout (docs/RENDERER.md, native_resolve.cpp).
import os, struct, sys, collections, hashlib
def u32(b,o): return struct.unpack_from('>I',b,o)[0]
def u16(b,o): return struct.unpack_from('>H',b,o)[0]
def parse(b):
    n, arr = u32(b,0), u32(b,4)
    techs=[]
    for i in range(n):
        T = arr + 64*i
        t = dict(key=(u32(b,T),u32(b,T+4)), nv=u32(b,T+8), nf=u32(b,T+12), E=u32(b,T+0x10), F=u32(b,T+0x14),
                 effect=(u32(b,T+0x20),u32(b,T+0x24)), binds=u32(b,T+0x28))
        E=t['E']
        assert b[E:E+3]==b'SHO', ('E magic', hex(E))
        t['ninputs']=u16(b,E+0xA); pairs=E+u16(b,E+0x10)
        t['inputs']=[(u16(b,pairs+4*k),u16(b,pairs+4*k+2)) for k in range(t['ninputs'])]
        V=E+u16(b,E+0x16)
        nins, start = u16(b,V), u16(b,V+2); code=V+u16(b,V+0x12)
        assert 0 < nins <= 512 and code+16*nins <= len(b), ('vp', nins, hex(code))
        t['vp']=b[code:code+16*nins]; t['vp_in']=u32(b,V+4); t['vp_out']=u32(b,V+8)
        F=t['F']; H=F+u16(b,F+0x16); size=u32(b,H); fcode=H+u32(b,H+0x10)
        assert 0 < size <= 0x8000 and fcode+size <= len(b), ('fp', size, hex(fcode))
        t['fp']=b[fcode:fcode+size]; t['fp_ctrl']=u32(b,H+8)
        nb=t['nv']+t['nf']; t['bindlist']=[(u16(b,t['binds']+4*k),u16(b,t['binds']+4*k+2)) for k in range(nb)]
        techs.append(t)
    return techs
if __name__=='__main__':
    root=sys.argv[1]; ok=bad=0; ntech=0; vps=set(); fps=set(); pairs=set(); errs=collections.Counter(); keys=collections.Counter()
    for r,_,fs in os.walk(root):
        for f in fs:
            b=open(os.path.join(r,f),'rb').read()
            try:
                ts=parse(b); ok+=1; ntech+=len(ts)
                for t in ts:
                    vh=hashlib.md5(t['vp']).hexdigest(); fh=hashlib.md5(t['fp']).hexdigest()
                    vps.add(vh); fps.add(fh); pairs.add((vh,fh)); keys[t['key']]+=1
            except Exception as e:
                bad+=1; errs[str(e)[:60]]+=1
    print('files parsed',ok,'failed',bad,'techniques',ntech)
    print('distinct vertex programs',len(vps),'fragment programs',len(fps),'pairs',len(pairs))
    print('distinct pass keys',len(keys)); print(keys.most_common(12))
    print(errs.most_common(5))
