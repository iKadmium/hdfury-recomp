#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# .rcsmodel: a model; its material instances are the runtime material
# objects (render state, the .rcsmaterial they use, their parameters and
# textures), at file offsets (docs/RENDERER.md, "The game's files").
#   rcsmodel.py <dir of extracted .rcsmodel files>   counts and checks
import os, struct, sys, collections
def u32(b,o): return struct.unpack_from('>I',b,o)[0]
def u16(b,o): return struct.unpack_from('>H',b,o)[0]
def cstr(b,o):
    e=b.index(b'\0',o); return b[o:e].decode('latin1')
def materials(b):
    n, lst = u32(b,0x2C), u32(b,0x30)
    out=[]
    for i in range(n):
        m=u32(b,lst+4*i)
        path=cstr(b,u32(b,m+4))
        flags=u32(b,m+0x10); sf=u16(b,m+0x14); df=u16(b,m+0x16); af=u32(b,m+0x18)
        np_, params = u32(b,m+0x30), u32(b,m+0x34)
        ps=[]
        for k in range(np_):
            p=params+32*k
            name=u32(b,p); w4=u32(b,p+4); samp=u32(b,p+0xC); data=u32(b,p+0x18); cnt=u32(b,p+0x1C)
            tex=None
            if data and data < len(b):
                try:
                    s=cstr(b,data)
                    if s.lower().endswith('.gtf'): tex=s
                except Exception: pass
            ps.append((name,w4,samp,tex))
        out.append(dict(path=path,flags=flags,sf=sf,df=df,af=af,params=ps))
    return out
if __name__=='__main__':
    ok=bad=0; nm=0; mats=collections.Counter(); texs=set(); errs=collections.Counter(); states=set()
    for r,_,fs in os.walk(sys.argv[1]):
        for f in fs:
            b=open(os.path.join(r,f),'rb').read()
            try:
                ms=materials(b); ok+=1; nm+=len(ms)
                for m in ms:
                    assert m['path'].lower().endswith('.rcsmaterial'), m['path']
                    mats[m['path'].lower()]+=1
                    states.add((m['flags'],m['sf'],m['df'],m['af']))
                    for p in m['params']:
                        if p[3]: texs.add(p[3].lower())
            except Exception as e:
                bad+=1; errs[str(e)[:70]]+=1
    print('models parsed',ok,'failed',bad,'material instances',nm)
    print('distinct material files referenced',len(mats),'distinct textures',len(texs),'distinct render states',len(states))
    print(errs.most_common(5))
