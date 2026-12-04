# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# fixll.py IN.ll OUT.ll : the dxilconv module of agxumd's shader dump made validator-clean with the code untouched:
# target triple / datalayout added, unused dx.op declarations dropped, generic signature names made D3D12-linkable
import re,sys
s=open(sys.argv[1]).read()
s=re.sub(r'^;.*\n','',s,flags=re.M)          # dumpbin comments
hdr='target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"\ntarget triple = "dxil-ms-dx"\n\n'
body=s
for fn in re.findall(r'^declare [^@]*@([\w.]+)\(',body,re.M):
    uses=len(re.findall(r'@'+re.escape(fn)+r'\(',body))
    if uses==1:
        body=re.sub(r'^; Function Attrs:.*\n(?=declare [^@]*@'+re.escape(fn)+r'\()','',body,flags=re.M)
        body=re.sub(r'^declare [^@]*@'+re.escape(fn)+r'\(.*\n','',body,flags=re.M)
        print('dropped unused',fn)
# signature renames: element name strings only
mp=dict(a.split('=') for a in sys.argv[3:])
for a,b in mp.items():
    n=body.count('!"%s"'%a); body=body.replace('!"%s"'%a,'!"%s"'%b); print('renamed',a,'->',b,n)
open(sys.argv[2],'w').write(hdr+body)
