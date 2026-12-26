#!/usr/bin/env python3
# verify.py <boot dtb> <the same after the stock overlay>: LK's merge must not
# touch anything outside the sink, and must still fit LK's 512 KiB dtb buffer
import sys, os
from sink import parse

def flat(n, path=''):
    out = {path or '/': n['props']}
    for c in n['kids']: out.update(flat(c, path + '/' + c['name']))
    return out

a, b = (flat(parse(open(f, 'rb').read())[0]) for f in sys.argv[1:])
skip = ('/ares-lk-sink', '/__symbols__')
bad = [p for p in set(a) | set(b) if not p.startswith(skip) and a.get(p) != b.get(p)]
size = os.path.getsize(sys.argv[2])
print('after the stock overlay: %d bytes, nodes changed outside the sink: %d' % (size, len(bad)))
for p in sorted(bad)[:40]: print('  ', p)
assert not bad and size < 0x80000 - 0x4000
