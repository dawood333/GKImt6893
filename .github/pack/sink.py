#!/usr/bin/env python3
# The ares LK always applies the signed stock dtbo (4.14 labels) on top of the dtb
# in boot.img: an unsigned dtbo partition is ignored in favour of a backup copy.
# So the boot dtb carries the whole 6.12 board description already, and every
# label the stock overlay targets is pointed at a dummy node that nothing probes.
#   sink.py <merged dtb> <stock dtbo.img> <out dtb> <out stock overlay>
import sys, struct

def parse(b):
    off_dt, off_str, off_rsv = struct.unpack_from('>3I', b, 8)
    rsv = []
    while True:
        a, s = struct.unpack_from('>QQ', b, off_rsv); off_rsv += 16
        if not a and not s: break
        rsv.append((a, s))
    p, stack, root = off_dt, [], None
    while True:
        t, = struct.unpack_from('>I', b, p); p += 4
        if t == 1:
            e = b.index(b'\0', p); name = b[p:e].decode(); p = (e + 4) & ~3
            n = {'name': name, 'props': {}, 'kids': []}
            if stack: stack[-1]['kids'].append(n)
            else: root = n
            stack.append(n)
        elif t == 2: stack.pop()
        elif t == 3:
            l, no = struct.unpack_from('>II', b, p); p += 8
            e = b.index(b'\0', off_str + no)
            stack[-1]['props'][b[off_str + no:e].decode()] = bytes(b[p:p + l]); p = (p + l + 3) & ~3
        elif t == 9: return root, rsv

def build(root, rsv):
    strs, seen, st = bytearray(), {}, bytearray()
    pad = lambda d: d + b'\0' * (-len(d) % 4)
    def emit(n):
        st.extend(struct.pack('>I', 1) + pad(n['name'].encode() + b'\0'))
        for k, v in n['props'].items():
            if k not in seen:
                seen[k] = len(strs); strs.extend(k.encode() + b'\0')
            st.extend(struct.pack('>III', 3, len(v), seen[k]) + pad(v))
        for c in n['kids']: emit(c)
        st.extend(struct.pack('>I', 2))
    emit(root); st.extend(struct.pack('>I', 9))
    mem = b''.join(struct.pack('>QQ', *r) for r in rsv) + b'\0' * 16
    off_dt = 40 + len(mem); off_str = off_dt + len(st)
    hdr = struct.pack('>10I', 0xd00dfeed, off_str + len(strs), off_dt, off_str, 40,
                      17, 16, 0, len(strs), len(st))
    return hdr + mem + bytes(st) + bytes(strs)

def walk(n):
    yield n
    for c in n['kids']: yield from walk(c)

def child(n, name):
    return next(c for c in n['kids'] if c['name'] == name)

def stock_overlay(img):
    magic, _, hdr, _, count, first = struct.unpack_from('>6I', img, 0)
    assert magic == 0xd7b7ab1e and count == 1
    size, off = struct.unpack_from('>II', img, first)
    return img[off:off + size]

if __name__ == '__main__':
    merged, dtbo, out, ovout = sys.argv[1:]
    ov = stock_overlay(open(dtbo, 'rb').read())
    o = parse(ov)[0]
    assert not any('target-path' in f['props'] for f in o['kids']), 'target-path fragment'
    labels = list(child(o, '__fixups__')['props'])
    root, rsv = parse(open(merged, 'rb').read())
    syms = child(root, '__symbols__')['props']
    ph = max((struct.unpack('>I', n['props']['phandle'])[0]
              for n in walk(root) if 'phandle' in n['props']), default=0)
    sink = {'name': 'ares-lk-sink', 'props': {}, 'kids': []}
    for label in labels:
        ph += 1
        name = 'lk-' + label.replace('_', '-')
        sink['kids'].append({'name': name, 'props': {'phandle': struct.pack('>I', ph)}, 'kids': []})
        syms[label] = ('/ares-lk-sink/%s\0' % name).encode()
    root['kids'].append(sink)   # last, so lookups by compatible find real nodes first
    open(out, 'wb').write(build(root, rsv))
    open(ovout, 'wb').write(ov)
    print('sink labels', len(labels))
