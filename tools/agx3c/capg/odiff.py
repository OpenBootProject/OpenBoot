#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# odiff.py OURDIR SHADER... : texture / image / buffer forms of our listings (OURDIR/<id>.lst, agx3cov with AGX3COV_LIST) against the oracle program of gpudb corpus O (CAPTURE-G-COMPILER.md section 10)
import sqlite3, re, sys, collections
db=sqlite3.connect('./scratch/gpudb/gpu.sqlite')
TEX={16349:'ld',16381:'ld',16413:'ld',16445:'ld',15677:'smp',15581:'smp',15613:'smp',15645:'smp',11840:'imgw'}
CM=lambda x: '#0x%x' % (int(x[1:],16) & ~0x1e000)   # the component mask (bits 13..16) follows the number of result registers: not compared
BUF={13555,13564,13582,13519,17333,17342,17360,17297,10914,13561,13570,13588}
def norm(op,ops):
    o=[x.strip() for x in ops.split(',')]
    if TEX.get(op)=='ld' or TEX.get(op)=='smp':
        return (TEX[op], CM(o[2]), o[3], o[5], o[7], o[8], o[10])
    if op==11840: return ('imgw', o[1], o[2], o[4], o[5].split('/')[1])
    return None
def ours(d,sid):
    out=[]; bufs=set()
    for l in open(f'{d}/{sid}.lst'):
        m=re.match(r'op(\d+) (.*)$',l.strip())
        if not m: continue
        op=int(m.group(1)); n=norm(op,m.group(2))
        if n: out.append(n)
        if op in BUF: bufs|=set(re.findall(r'U(\d+)/8',m.group(2)))
    return out,bufs
def oracle(sid):
    out=[]; bufs=set()
    for op,ops in db.execute("select i.opcode_id,i.operands from insns i join shaders s on s.sha256=i.shader_sha where s.scene=? and s.blob=? order by i.offset",('o_'+sid,1 if sid.endswith('.ps') else 0)):
        n=norm(op,ops)
        if n: out.append(n)
        if op in BUF: bufs|=set(re.findall(r'U(\d+)/8',ops))
    return out,bufs
d=sys.argv[1]; bad=0
for sid in sys.argv[2:]:
    a,ab=ours(d,sid); b,bb=oracle(sid)
    ca=collections.Counter(a); cb=collections.Counter(b)
    ok = ca==cb
    print(('SAME ' if ok else 'DIFF ')+sid, 'ours bufs',sorted(ab,key=int),'oracle bufs',sorted(bb,key=int))
    if not ok:
        bad+=1
        for k in sorted(set(ca)|set(cb),key=str):
            if ca[k]!=cb[k]: print('    ',k,'ours',ca[k],'oracle',cb[k])
print('diff',bad)
