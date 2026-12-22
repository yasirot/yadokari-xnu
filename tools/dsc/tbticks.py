#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 24 MHz の刻みで決め打ちした時間の長さ (50 µs = 1,200、100 ms = 2,400,000 など) に見える整数の定数を、オーディオの image の __text から探す
# (tbscan.py、tbscan2.py の続き)。出すのは mov (movz + movk) と cmp の即値。標本化の速さや構造体の幅もまざるので、前後の命令を見て選ぶ
#   python -I tools/dsc/tbticks.py <cache>
import struct,sys,glob,bisect
c=sys.argv[1]; NAMES=('CoreAudio','AudioToolbox','AudioToolboxCore','caulk','AVFAudio','AudioSession','MediaExperience','CoreMedia','AudioServerDriver','AudioServerApplication','AudioDSPGraph','AudioDSPManager','CoreMIDI','libEmbeddedSystemAUs.dylib','IOTimeSync','AudioResourceArbitration','AVFAudio','VoiceProcessor','PHASE','CoreHaptics')
maps=[]
for p in [c]+sorted(glob.glob(c+'.[0-9][0-9]*')):
    f=open(p,'rb');h=f.read(0x200);mo,mc=struct.unpack_from('<II',h,0x10);f.seek(mo)
    for i in range(mc):
        a,sz,fo,mx,ini=struct.unpack_from('<QQQII',f.read(32));maps.append((a,sz,fo,p))
def rd(a,n):
    for b,sz,fo,p in maps:
        if b<=a<b+sz:
            f=open(p,'rb');f.seek(fo+a-b);return f.read(n)
f=open(c,'rb');h=f.read(0x200);off,cnt=struct.unpack_from('<II',h,0x1c0)
if cnt==0: off,cnt=struct.unpack_from('<II',h,0x18)
f.seek(off);d=f.read(cnt*32)
US=(50,100,200,250,500,1000,2000,3000,5000,10000,15000,20000,25000,30000,50000,100000,150000,200000,250000,300000,500000,1500000,2000000,3000000,5000000,10000000,15000000,20000000,30000000,60000000,120000000,300000000,600000000)
S={24*u:u for u in US}
for i in range(cnt):
    a,_,_,po,_=struct.unpack_from('<QQQII',d,i*32); f.seek(po); path=f.read(300).split(b'\0')[0].decode(); n=path.split('/')[-1]
    if n not in NAMES or 'iOSSupport' in path: continue
    hd=rd(a,0x8000); nc=struct.unpack_from('<I',hd,16)[0]; p=32; tx=None
    for _ in range(nc):
        cm,sz=struct.unpack_from('<II',hd,p)
        if cm==0x19 and hd[p+8:p+24].rstrip(b'\0')==b'__TEXT':
            ns=struct.unpack_from('<I',hd,p+64)[0]
            for k in range(ns):
                q=p+72+80*k
                if hd[q:q+16].rstrip(b'\0')==b'__text': tx=struct.unpack_from('<QQ',hd,q+32)
        p+=sz
    if not tx: continue
    va,sz=tx; w=memoryview(rd(va,sz)).cast('I')
    for j in range(len(w)):
        x=w[j]; v=None
        if x&0x7f800000==0x52800000:           # movz
            v=((x>>5)&0xffff)<<(16*((x>>21)&3)); r=x&31
            for m in (1,2):
                if j+m<len(w) and w[j+m]&0x7f800000==0x72800000 and w[j+m]&31==r: v|=((w[j+m]>>5)&0xffff)<<(16*((w[j+m]>>21)&3))
                else: break
        elif x&0x1f000000==0x11000000:         # add/sub/cmp 即値
            v=((x>>10)&0xfff)<<(12 if x>>22&1 else 0)
        if v in S and (x&0x7f800000==0x52800000 or x&0x7f00001f==0x7100001f): print('%#x %s %d %dus %s'%(va+4*j,n,v,S[v],'mov' if x&0x7f800000==0x52800000 else 'cmp'))
