# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import struct,glob,sys,os
G='./scratch/agxcap-m5-2026-11-29-g8/scenes/'   # ZVAL: the user block of EVERY armed record, read from each dump dir (d000..d003); the last armed commit of a 4-dump case is d002
def recs(case):
    out=[]
    for d in sorted(glob.glob(G+case+'/d00?')):
        for f in glob.glob(d+'/iokit-*.bin'):
            b=open(f,'rb').read(); base=int(os.path.basename(f).split('-')[1],16)
            i=b.find(struct.pack('<I',0x10000))
            while i>=0:
                if i%4==0 and i+0xb0<=len(b):
                    S=struct.unpack_from('<I',b,i+4)[0]; usz=struct.unpack_from('<I',b,i+0xa4)[0]
                    if usz==0x9d0 and 0x200<=S<=0x4000 and i+8+0xc0+usz<=len(b):
                        out.append((os.path.basename(d),base+i,b[i+8+0xc0:i+8+0xc0+usz]))
                i=b.find(struct.pack('<I',0x10000),i+1)
    return out
if __name__=='__main__':
    for c in sys.argv[1:]:
        for d,a,r in recs(c):
            q=lambda o:struct.unpack_from('<Q',r,o)[0]
            print(c[3:],d,hex(a),'zls',hex(q(0x3c8)),'7d8',hex(q(0x7d8)),'838',hex(q(0x838)),'378',hex(q(0x378)),'3e0',hex(q(0x3e0)),'840',hex(q(0x840)))
