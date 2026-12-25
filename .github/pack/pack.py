#!/usr/bin/env python3
# pack.py <stock boot.img> <dir with boot/ and lib/modules/ from CI> <recovery module list> <out dir>
import sys, struct, gzip, hashlib, os, glob
stock, art, lst, out = sys.argv[1:]
b = open(stock,'rb').read()
ks,ka,rs,ra,ss,sa,ta,pg,hv,osv = struct.unpack_from('<10I', b, 8)
assert b[:8]==b'ANDROID!' and hv==2 and ss==0
al = lambda x: (x+pg-1)//pg*pg
ramdisk = b[pg+al(ks):pg+al(ks)+rs]
mdir = glob.glob(art+'/lib/modules/*')[0]
have = {f[:-3].replace('-','_'):f for f in os.listdir(mdir) if f.endswith('.ko')}
deps = {}
for l in open(mdir+'/modules.dep'):
    m,d = l.split(':',1)
    deps[os.path.basename(m)] = [os.path.basename(x) for x in d.split()]
# the agate modules of the list and what ares uses instead (by substring)
swap = {'panel-k11t-42-02-0a-dsc-cmd.ko':['panel-k10-42-02-0a-dsc-cmd.ko'],
        'agate_charger.ko':['ares_charger.ko'],
        'fts_touch_spi.ko':['focaltech_ares.ko']}
want, missing = [], []
for l in open(lst).read().split():
    for n in swap.get(l,[l]):
        k = n[:-3].replace('-','_')
        (want.append(have[k]) if k in have else missing.append(n))
need = set()
def add(m):
    if m not in need:
        need.add(m)
        for d in deps.get(m,[]): add(d)
for m in want: add(m)
files = {m: open(mdir+'/'+m,'rb').read() for m in sorted(need)}
files['modules.load'] = files['modules.load.recovery'] = ''.join(m+'\n' for m in want).encode()
files['modules.dep'] = ''.join('/lib/modules/%s:%s\n' % (m, ''.join(' /lib/modules/'+d for d in deps.get(m,[]))) for m in sorted(need)).encode()
for extra in ('modules.alias','modules.softdep'):
    if os.path.exists(mdir+'/'+extra): files[extra] = open(mdir+'/'+extra,'rb').read()
cpio = bytearray(); ino = [300000]
def entry(name, mode, data=b''):
    ino[0] += 1
    h = [ino[0],mode,0,0,2 if mode&0o040000 else 1,0,len(data),0,0,0,0,len(name)+1,0]
    cpio.extend(b'070701'+''.join('%08X'%v for v in h).encode()+name.encode()+b'\0')
    cpio.extend(b'\0'*(-len(cpio)%4)); cpio.extend(data); cpio.extend(b'\0'*(-len(cpio)%4))
entry('lib',0o040755); entry('lib/modules',0o040755)
for n,d in files.items(): entry('lib/modules/'+n, 0o100644, d)
entry('TRAILER!!!',0)
kernel = gzip.compress(open(art+'/boot/Image','rb').read(), 9, mtime=0)
newrd = ramdisk + gzip.compress(bytes(cpio), 9, mtime=0)
dtb = open(art+'/boot/mt6893.dtb','rb').read()
cmd = b[64:576].split(b'\0')[0] + b' android_arch_task_struct_size=512'
assert len(cmd) < 512
h = bytearray(b[:pg])
struct.pack_into('<I',h,8,len(kernel)); struct.pack_into('<I',h,16,len(newrd))
struct.pack_into('<I',h,1648,len(dtb)); h[64:576] = cmd.ljust(512,b'\0')
sha = hashlib.sha1()
for part in (kernel,newrd,b'',b'',dtb): sha.update(part); sha.update(struct.pack('<I',len(part)))
h[576:608] = sha.digest().ljust(32,b'\0')
img = bytes(h) + b''.join(p.ljust(al(len(p)),b'\0') for p in (kernel,newrd,dtb))
assert len(img) <= 134217728, len(img)
open(out+'/boot-test.img','wb').write(img)
o = open(art+'/boot/ares.dtbo','rb').read()
t = struct.pack('>8I',0xd7b7ab1e,64+len(o),32,32,1,32,pg,0) + struct.pack('>8I',len(o),64,0,0,0,0,0,0) + o
open(out+'/dtbo-test.img','wb').write(t)
print('boot',len(img),'modules',len(need),'load',len(want),'missing',missing)
