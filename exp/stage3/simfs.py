#!/usr/bin/env python3
# iOS シミュレーターのランタイムの dmg (ゲストのイメージの中、LZFSE) を、展開した写しを作らずに apfsr.py の命令で読む。
#   python -I simfs.py IMG DMG ls|get ... (DMG は 'Macintosh HD - Data' の中のパス)
#   例: python -I exp/stage3/simfs.py target.img /System/Library/AssetsV2/com_apple_MobileAsset_iOSSimulatorRuntime/<...>.asset/AssetData/Restore/<...>.dmg ls 'iOS 27.3 Simulator' / 1
# 先に作っておくもの: gcc -O2 -maes -msha -shared -static -o build/a64/simfs-lz.dll exp/stage3/simfs-lz.c (MSYS2 の x86_64-w64-mingw32-gcc)
import sys,os,struct,runpy,plistlib,ctypes,bisect,builtins,io,functools
HERE=os.path.dirname(os.path.abspath(__file__)); DLL=os.path.join(HERE,'..','..','build','a64','simfs-lz.dll')
IMG,P=sys.argv[1:3]; args=sys.argv[3:]
sys.argv=['apfsr.py',IMG,'none']
G=runpy.run_path(HERE+'/apfsr.py',run_name='lib'); V=G['getvol']('Macintosh HD - Data'); info=V.inode_info(V.lookup(P)); ex=sorted(V.extents(info['priv'])); SZ=info['size']
raw=open(IMG,'rb')
def rd(o,n):
    out=bytearray()
    for la,ln,pb in ex:
        if la+ln<=o or la>=o+n: continue
        a=max(o,la); b=min(o+n,la+ln); assert a==o+len(out)
        if pb==0: out+=bytes(b-a)
        else: raw.seek(G['OFF']+pb*4096+a-la); out+=raw.read(b-a)
    return bytes(out)
L=ctypes.CDLL(os.path.abspath(DLL)); L.lz.argtypes=[ctypes.c_char_p,ctypes.c_size_t,ctypes.c_void_p,ctypes.c_size_t]
k=rd(SZ-512,512); xo,xl=struct.unpack_from('>QQ',k,216); dfo=struct.unpack_from('>Q',k,24)[0]; ch=[]
for b in plistlib.loads(rd(xo,xl))['resource-fork']['blkx']:
    d=b['Data']; s0,=struct.unpack_from('>Q',d,8); n,=struct.unpack_from('>I',d,200); base,=struct.unpack_from('>Q',d,24)
    for i in range(n):
        ty,_,s,c,o,l=struct.unpack_from('>IIQQQQ',d,204+40*i)
        if ty!=0xffffffff: ch.append(((s0+s)*512,c*512,ty,dfo+o,l))
ch.sort(); st=[c[0] for c in ch]; END=ch[-1][0]+ch[-1][1]
@functools.lru_cache(256)
def chunk(i):
    a,n,ty,o,l=ch[i]
    if ty in (0,2): return bytes(n)
    x=rd(o,l)
    if ty==1: return x
    assert ty==0x80000007,hex(ty); buf=ctypes.create_string_buffer(n+64); r=L.lz(x,l,buf,n)
    assert r==0,(r,n)
    return buf.raw[:n]
class F:
    p=0
    def seek(s,o,w=0): s.p=o if w==0 else (s.p+o if w==1 else END+o); return s.p
    def tell(s): return s.p
    def read(s,n=-1):
        if n<0: n=END-s.p
        out=bytearray(); i=bisect.bisect_right(st,s.p)-1
        while n>0 and i<len(ch):
            a,cn=ch[i][:2]; o=s.p-a
            if o>=cn: i+=1; continue
            d=chunk(i)[o:o+n]; out+=d; s.p+=len(d); n-=len(d); i+=1
        return bytes(out)
    def close(s): pass
    def __enter__(s): return s
    def __exit__(s,*a): pass
_o=builtins.open
builtins.open=lambda p,*a,**k: F() if p=='SIM' else _o(p,*a,**k)
sys.argv=['apfsr.py','SIM']+args
if args and args[0]=='LIB': pass
else: runpy.run_path(HERE+'/apfsr.py',run_name='__main__')
