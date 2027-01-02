#!/usr/bin/env python3
"""Walks a banner (.bnr/CBMD) or CGFX file and checks every offset, count, name, size and alignment in it.
   cgfx_check.py FILE [-v]      exit status 1 if an error is found
Written from the raw layout (3dbrew CBMD/CGFX/BCWAV, pycgfx's cgfx.hexpat); shares no code with pycgfx's writer."""
import struct, sys, math
V='-v' in sys.argv
errors=[]; notes=[]; images=[]; buffers=[]; names=[]
def err(s): errors.append(s)
def log(*a):
    if V: print(*a)
class R:
    def __init__(s,d): s.d=d; s.seen=[]
    def u32(s,o): 
        if o<0 or o+4>len(s.d) or o%4: err(f'read at {o:#x} out of file or unaligned'); return 0
        return struct.unpack_from('<I',s.d,o)[0]
    def i32(s,o): v=s.u32(o); return v-(1<<32) if v>>31 else v
    def f(s,o,n=1): return struct.unpack_from(f'<{n}f',s.d,o)
    def ptr(s,o):
        v=s.i32(o)
        if v==0: return None
        t=o+v
        if not 0<=t<len(s.d): err(f'pointer at {o:#x} leaves the file ({t:#x})'); return None
        return t
    def str(s,o,what):
        t=s.ptr(o)
        if t is None: return None
        e=s.d.find(b'\0',t)
        if e<0: err(f'{what}: string not terminated'); return ''
        n=s.d[t:e].decode('utf8','replace'); names.append((what,n))
        if len(n)>255: err(f'{what}: name is {len(n)} characters long ("{n[:24]}...")')
        return n
    def magic(s,o,m,what):
        if s.d[o:o+4]!=m: err(f'{what}: magic {s.d[o:o+4]} instead of {m} at {o:#x}'); return False
        return True
    def lst(s,o):  # count, self-relative pointer to array of self-relative pointers
        n=s.u32(o); p=s.ptr(o+4)
        if n and p is None: err(f'list at {o:#x}: {n} entries, null pointer'); return []
        return [s.ptr(p+4*i) for i in range(n)]
    def ints(s,o):
        n=s.u32(o); p=s.ptr(o+4)
        return [s.u32(p+4*i) for i in range(n)] if n else []
    def dict(s,o,what):
        n=s.u32(o); p=s.ptr(o+4)
        if n==0:
            if p is not None: err(f'{what}: empty dict with a pointer')
            return []
        if p is None or not s.magic(p,b'DICT',what): return []
        if s.u32(p+4)!=12+16*(n+1): err(f'{what}: DICT size {s.u32(p+4)} for {n} entries')
        if s.u32(p+8)!=n: err(f'{what}: DICT count {s.u32(p+8)} != {n}')
        nd=[]
        for i in range(n+1):
            e=p+12+16*i; rb=s.u32(e); l,r=struct.unpack_from('<HH',s.d,e+4)
            nm=s.str(e+8,f'{what}[{i-1}]') if i else ''
            nd.append((rb,l,r,nm,s.ptr(e+12) if i else None))
            if l>n or r>n: err(f'{what}: tree index out of range')
        def bit(nm,b):
            b_=nm.encode(); return b//8<len(b_) and (b_[b//8]>>(b&7))&1
        for i in range(1,n+1):  # the lookup the console does, by name, must find each entry
            nm=nd[i][3] or ''; c=nd[0]; k=c[1]; steps=0
            x=nd[k]; prev=c[0]
            while prev>x[0] and steps<n+2:
                prev=x[0]; k=x[2] if bit(nm,x[0]) else x[1]; x=nd[k]; steps+=1
            if k!=i: err(f'{what}: lookup of "{nm[:40]}" finds entry {k}, not {i}')
        return [(x[3],x[4]) for x in nd[1:]]
FMT={0:('RGBA8',32),1:('RGB8',24),2:('RGBA5551',16),3:('RGB565',16),4:('RGBA4',16),5:('LA8',16),6:('HILO8',16),7:('L8',8),8:('A8',8),9:('LA4',8),10:('L4',4),11:('A4',4),12:('ETC1',4),13:('ETC1A4',8)}
def cgfx(d):
    r=R(d)
    if not r.magic(0,b'CGFX','header'): return
    bom,hs,rev,size,nb=struct.unpack_from('<HHIII',d,4)
    log(f'CGFX bom {bom:#x} header {hs:#x} revision {rev:#x} size {size} blocks {nb}')
    if bom!=0xfeff or hs!=0x14: err('header fields')
    if size!=len(d): err(f'file size field {size}, file {len(d)}')
    if size>0x80000: err('larger than 0x80000')
    r.magic(0x14,b'DATA','DATA'); ds=r.u32(0x18); im=0x14+ds
    if nb==2:
        r.magic(im,b'IMAG','IMAG'); isz=r.u32(im+4)
        log(f'DATA 0x14..{im:#x}, IMAG {im:#x} size field {isz:#x}, content at {im+8:#x} (mod 128 = {(im+8)%128})')
        if im+isz!=len(d): notes.append(f'IMAG size field {isz:#x}; to end of file from its magic is {len(d)-im:#x}, from its content {len(d)-im-8:#x}')
    def blob(o,what,al):  # size, pointer
        n=r.u32(o); p=r.ptr(o+4)
        if n==0: return None
        if p is None: err(f'{what}: no data'); return None
        if p+n>len(d): err(f'{what}: data runs past the end')
        if nb==2 and p<im+8 and al>4: err(f'{what}: data outside IMAG')
        log(f'   {what}: {n} bytes at {p:#x}, mod 128 = {p%128}')
        if p%al: err(f'{what}: data at {p:#x} is not a multiple of {al} (remainder {p%al})')
        buffers.append((what,p,n)); return d[p:p+n]
    kinds='models textures luts materials shaders cameras lights fogs scenes skeletal_anims material_anims visibility_anims camera_anims light_anims emitters'.split()
    D={k:r.dict(0x1c+8*i,k) for i,k in enumerate(kinds)}
    log({k:[n[:40] for n,_ in v] for k,v in D.items() if v})
    if 'COMMON' not in [n for n,_ in D['models']]: err('no model called COMMON')
    def hdr(o,m,what):
        r.magic(o+4,m,what); n=r.str(o+12,what); r.dict(o+16,what+' user data'); return r.u32(o),r.u32(o+8),n
    for nm,o in D['textures']:
        t,rv,n=hdr(o,b'TXOB',f'texture')
        h,w,gf,gt,mip,loc,_,fm=[r.u32(o+24+4*i) for i in range(8)]; pi=r.ptr(o+56)
        if n!=nm: err('texture name differs from its dict key')
        ih,iw=r.u32(pi),r.u32(pi+4); F=FMT.get(fm,('?',0))
        log(f' texture "{n[:40]}" type {t:#x} rev {rv:#x} {w}x{h} {F[0]} mips {mip} image {iw}x{ih}')
        need=sum((w>>k)*(h>>k)*F[1]//8 for k in range(max(1,mip)))
        if r.u32(pi+8)!=need: err(f'texture data {r.u32(pi+8)} bytes, {need} expected')
        for q in (w,h):
            if q not in(8,16,32,64,128,256,512,1024): err(f'texture side {q}')
        if fm==0: err('RGBA8 (reported broken on the HOME Menu)')
        blob(pi+8,'texture data',128); images.append((n,w,h,fm,d[r.ptr(pi+12):r.ptr(pi+12)+need]))
    tex={n for n,_ in D['textures']}
    lut={}
    for nm,o in D['luts']:
        t,rv,n=hdr(o,b'LUTS','lut set'); lut[n]=[k for k,_ in r.dict(o+24,'lut tables')]; log(' lut set',n,lut[n],hex(rv))
        for k,q in r.dict(o+24,'lut tables'): blob(q+12,'lut commands',4)
    groups={}
    for nm,o in D['models']:
        t,rv,n=hdr(o,b'CMDL','model')
        log(f' model "{n}" type {t:#x} rev {rv:#x} flags {r.u32(o+24):#x}')
        ag=r.dict(o+40,'anim groups')
        for k,q in ag:
            mem=r.dict(q+16,f'group {k}'); groups[k]=[m for m,_ in mem]
            for mn,mo in mem: r.str(mo+4,'member path'); r.str(mo+8,'member'); r.str(mo+12,'member blend')
            log(f'   group {k}: {len(mem)} members, blend ops {r.ints(q+24)}, timing {r.u32(q+32)}')
        s=r.f(o+48,9); log('   scale/rot/trans',s)
        meshes=r.lst(o+180); mats=r.dict(o+188,'materials'); shapes=r.lst(o+196); nodes=r.dict(o+204,'mesh nodes')
        bones=[]
        if t&0x80:
            sk=r.ptr(o+224); r.magic(sk+4,b'SOBJ','skeleton'); bones=r.dict(sk+24,'bones'); root=r.ptr(sk+32)
            if root not in [b for _,b in bones]: err('skeleton root is not one of its bones')
            pos=[b for _,b in bones]
            for i,(bn,b) in enumerate(bones):
                fl,j,par=r.u32(b+4),r.i32(b+8),r.i32(b+12); P=r.ptr(b+16); C=r.ptr(b+20)
                if j!=i: err(f'bone {bn}: id {j}, index {i}')
                if (P is None)!=(par==-1) or (P is not None and pos[par]!=P): err(f'bone {bn}: parent id and pointer differ')
                for z in (16,20,24,28):
                    q=r.ptr(b+z)
                    if q is not None and q not in pos: err(f'bone {bn}: link leaves the skeleton')
                log(f'   bone {i} "{bn}" flags {fl:#x} parent {par} trs {r.f(b+32,9)} billboard {r.u32(b+0xb8-8+4) if 0 else r.u32(b+68+144)}')
            log(f'   skeleton scaling {r.u32(sk+36)} flags {r.u32(sk+40)}')
        for mn,m in mats:
            t2,rv2,n2=hdr(m,b'MTOB','material'); log(f'   material "{n2}" type {t2:#x} rev {rv2:#x} flags {r.u32(m+24):#x} kind {r.u32(m+32)}')
            col=36; ras=col+176+44+4; fop=ras+20; tcn=fop+20+44+16; tc=tcn+4; tm=tc+3*88+0
            used=r.u32(m+tcn); log(f'     texcoords used {used}; cull cmd {r.u32(m+ras+12):#x}')
            tms=[r.ptr(m+tm+4*k) for k in range(4)]; k3=sum(q is not None for q in tms)
            if k3!=used: err(f'material {n2}: {k3} texture mappers, {used} coordinates')
            for q in tms:
                if q is None: continue
                tx=r.ptr(q+8); r.magic(tx+4,b'TXOB','texture reference'); rn=r.str(tx+24,'texture reference'); log(f'     texture -> "{(rn or "")[:40]}" type {r.u32(tx):#x}')
                if rn not in tex: err('material refers to a texture that is not there')
                sp=r.ptr(q+12)
                if r.ptr(sp+4)!=q: err('sampler does not point back to its mapper')
                log('     tex cmds',[hex(r.u32(q+16+4*z)) for z in range(14)],hex(r.u32(q+72)))
            sh=r.ptr(m+tm+16); fs=r.ptr(m+tm+20); r.magic(sh+4,b'SHDR','shader'); log(f'     shader type {r.u32(sh):#x} "{r.str(sh+24,"shader ref") if r.u32(sh)==0x80000001 else ""}"')
            log(f'     light set index {r.i32(m+tm+36)} fog {r.i32(m+tm+40)}')
            lt=r.ptr(fs+40)
            for z in range(6):
                q=r.ptr(lt+4*z)
                if q is None: continue
                s_=r.ptr(q+8); a,b=r.str(s_+4,'lut ref'),r.str(s_+8,'lut ref'); log(f'     lut {z}: {a}/{b}')
                if b not in lut.get(a,[]): err(f'material refers to a missing lut {a}/{b}')
        for i,q in enumerate(shapes):
            r.magic(q+4,b'SOBJ','shape'); r.str(q+12,'shape name')
            bb=r.ptr(q+28); log(f'   shape {i}: bbox centre {r.f(bb+4,3)} size {r.f(bb+52,3)}' if bb else f'   shape {i}: no bbox')
            nv=None
            for a in r.lst(q+56):
                ty=r.u32(a)
                if ty==0x40000001:
                    use=r.u32(a+4); data=blob(a+20,f'vertex stream usage {use}',16)
                    f_,c=r.u32(a+36),r.u32(a+40); z={0x1400:1,0x1401:1,0x1402:2,0x1406:4}.get(f_)
                    if z is None: err(f'vertex format {f_:#x}'); continue
                    k=len(data)/(z*c); log(f'     usage {use} format {f_:#x} x{c}: {k} vertices, scale {r.f(a+44)[0]}')
                    if nv not in(None,k): err('vertex streams of different length')
                    nv=k
                    if z==4:
                        if not all(math.isfinite(x) for x in struct.unpack(f'<{len(data)//4}f',data)): err('non-finite vertex')
                elif ty==0x40000002:
                    st=r.u32(a+36); data=blob(a+20,'interleaved vertices',4); nv=len(data)/st
                    log(f'     interleaved stride {st}, {nv} vertices:',[(r.u32(z+4),hex(r.u32(z+36)),r.u32(z+40),r.u32(z+48)) for z in r.lst(a+40)])
                elif ty==0x80000000: log(f'     constant attribute usage {r.u32(a+4)} n {r.u32(a+16)}')
                else: err(f'vertex attribute type {ty:#x}')
            for ps in r.lst(q+44):
                rb=r.ints(ps); log(f'     primitive set bones {rb} skinning {r.u32(ps+8)}')
                if any(b>=max(1,len(bones)) for b in rb): err('primitive set refers to a missing bone')
                if len(rb)>20: err('more than 20 bones in a primitive set')
                for p in r.lst(ps+12):
                    for x in r.lst(p):
                        f_=r.u32(x); data=blob(x+8,'indices',16); idx=struct.unpack('<%d%s'%(len(data)//(2 if f_&2 else 1),'H' if f_&2 else 'B'),data)
                        log(f'     indices format {f_:#x} n {len(idx)} max {max(idx)}')
                        if f_ not in(0x1401,0x1403): err(f'index format {f_:#x}')
                        if len(idx)%3: err('indices not in threes')
                        if max(idx)>=nv: err('index past the last vertex')
        for i,q in enumerate(meshes):
            r.magic(q+4,b'SOBJ','mesh'); r.str(q+12,'mesh name'); a,b=r.u32(q+24),r.u32(q+28)
            log(f'   mesh {i}: shape {a} material {b} visible {d[q+36]} priority {d[q+37]} node index {struct.unpack_from("<H",d,q+38)[0]}')
            if a>=len(shapes) or b>=len(mats): err('mesh refers to a missing shape or material')
            if r.ptr(q+32)!=o: err('mesh owner is not its model')
    lights=[n for n,_ in D['lights']]
    for n,o in D['lights']: r.magic(o+4,b'CFLT','light')
    for n,o in D['scenes']:
        r.magic(o+4,b'CENV','scene')
        for s in r.lst(o+32):
            for l in r.lst(s+4):
                ln=r.str(l+4,'scene light'); log('   scene light',ln)
                if ln not in lights: err(f'scene refers to missing light {ln}')
    for kind in ('skeletal_anims','material_anims'):
        for n,o in D[kind]:
            r.magic(o,b'CANM',kind); g=r.str(o+12,'anim target'); L,fr=r.u32(o+16),r.f(o+20)[0]; mem=r.dict(o+24,kind+' members')
            log(f' {kind} "{n}" target {g} loop {L} frames {fr} members {[m for m,_ in mem]}')
            if n!='COMMON': err('animation not called COMMON')
            for m,b in mem:
                if m not in groups.get(g,[]): err(f'animation drives "{m}", not in group {g}')
                pt=r.u32(b+16); log('   flags',hex(r.u32(b)),'type',pt)
                if pt!=5: continue
                for c in range(9):
                    q=b+20+4*c+(4 if c>5 else 0)
                    if r.u32(b)&((0x40<<c if c<6 else 0x2000<<(c-6))|(0x10000<<c if c<6 else 0x800000<<(c-6))): continue
                    cv=r.ptr(q)
                    a_,z_=r.f(cv,2)
                    for j in range(r.u32(cv+16)):
                        sg=r.ptr(cv+20+4*j); s0,e0=r.f(sg,2); fl=r.u32(sg+8); nk=r.u32(sg+12)
                        ks=[r.f(sg+20+8*y,2) for y in range(nk)] if fl>>5==6 else None
                        log(f'   channel {c}: {a_}..{z_} seg {s0}..{e0} flags {fl:#x} keys {ks}')
                        if ks:
                            for (t0,v0),(t1,v1) in zip(ks,ks[1:]):
                                if t1<=t0: err('key times do not rise')
                                if abs(v1-v0)>math.pi/2+0.02: err(f'channel {c}: jump of {math.degrees(v1-v0):.0f} degrees between frames {t0:.0f} and {t1:.0f}')
def lz11(b):
    if b[0]!=0x11: err('not LZ11'); return b'',0
    n=int.from_bytes(b[1:4],'little'); o=bytearray(); p=4
    while len(o)<n:
        fl=b[p]; p+=1
        for k in range(8):
            if len(o)>=n: break
            if fl&(128>>k):
                h=b[p]>>4
                if h==0: L=((b[p]&15)<<4|b[p+1]>>4)+0x11; p+=1
                elif h==1: L=((b[p]&15)<<12|b[p+1]<<4|b[p+2]>>4)+0x111; p+=2
                else: L=h+1
                D_=((b[p]&15)<<8|b[p+1])+1; p+=2
                if D_>len(o): err('LZ11 distance before the start'); return bytes(o),p
                for _ in range(L): o.append(o[-D_])
            else: o.append(b[p]); p+=1
    if len(o)!=n: err('LZ11 length')
    return bytes(o),p
def cwav(d,at):
    if d[:4]!=b'CWAV': err('no CWAV'); return
    bom,hs,ver,size,nb=struct.unpack_from('<HHIIH',d,4); io,isz=struct.unpack_from('<II',d,0x18); do,dsz=struct.unpack_from('<II',d,0x24)
    enc,loop=d[io+8],d[io+9]; rate,ls,le,_,ch=struct.unpack_from('<5I',d,io+12)
    print(f'CWAV at {at:#x}: version {ver:#x} size {size} (file has {len(d)}), INFO {io:#x}+{isz:#x}, DATA {do:#x}+{dsz:#x}, encoding {enc} (1=PCM16), loop {loop}, {rate} Hz, {ch} channels, {le} frames = {le/rate:.3f} s')
    if size!=len(d) or do+dsz!=size: err('CWAV sizes')
    if d[io:io+4]!=b'INFO' or d[do:do+4]!=b'DATA': err('CWAV blocks')
    if ch!=2: notes.append('CWAV is mono; 3dbrew asks for 2 channels (a silent mono one works on a New 3DS)')
    if le/rate>3: err('CWAV longer than 3 s')
    if at%16 or do%32: err('CWAV alignment')
    for c in range(ch):
        ref=io+0x1c+struct.unpack_from('<I',d,io+0x1c+4+8*c+4)[0]; so=do+8+struct.unpack_from('<I',d,ref+4)[0]; n=le*(2 if enc==1 else 1)
        print(f'   channel {c}: samples at {so:#x} (mod 32 = {so%32}), {n} bytes')
        if so+n>len(d): err('CWAV samples past the end')
        if so%4: err('CWAV samples unaligned')
        if so%32: notes.append(f'CWAV channel {c} samples start at a remainder of {so%32} mod 32')
if __name__=='__main__':
    d=open(sys.argv[1],'rb').read()
    if d[:4]==b'CBMD':
        off=struct.unpack_from('<14I',d,8); cw=struct.unpack_from('<I',d,0x84)[0]
        print(f'CBMD {len(d)} bytes, CGFX offsets {[hex(x) for x in off if x]} (common only: {not any(off[1:])}), CWAV at {cw:#x}')
        if any(d[4:8]) or any(d[0x40:0x84]): err('CBMD padding not zero')
        c,used=lz11(d[off[0]:]); print(f'LZ11 {used} -> {len(c)} bytes'); 
        if off[0]+used>cw: err('CGFX runs into CWAV')
        cwav(d[cw:],cw)
        if '-x' in sys.argv: open(sys.argv[sys.argv.index('-x')+1],'wb').write(c)
        d=c
    cgfx(d)
    print('longest name:',max(len(n) for _,n in names),'characters')
    for n in notes: print('note:',n)
    for e in dict.fromkeys(errors): print('ERROR:',e)
    print('OK' if not errors else f'{len(dict.fromkeys(errors))} kinds of error'); sys.exit(bool(errors))
