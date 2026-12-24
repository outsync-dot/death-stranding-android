#!/usr/bin/env python3
"""Take the launcher icon from your own copy of the game (the 256x256 picture inside ds.exe).
The picture is game art: keep it, and APKs built with it, on your own devices. Without it the app has its own icon.
usage: make_icon.py <ds.exe> [res dir]"""
import os, struct, sys

def main():
    b = open(sys.argv[1], 'rb').read()
    res = sys.argv[2] if len(sys.argv) > 2 else 'android/app/src/gameicon/res'
    pe = struct.unpack_from('<I', b, 60)[0]
    n = struct.unpack_from('<H', b, pe + 6)[0]
    opt = pe + 24
    st = opt + struct.unpack_from('<H', b, pe + 20)[0]
    secs = [struct.unpack_from('<8sIIII', b, st + i * 40) for i in range(n)]
    off = lambda r: next(s[4] + r - s[2] for s in secs if s[2] <= r < s[2] + max(s[1], s[3]))
    base = off(struct.unpack_from('<I', b, opt + 112 + 16)[0])
    def ents(p):
        a, c = struct.unpack_from('<HH', b, p + 12)
        return [struct.unpack_from('<II', b, p + 16 + 8 * i) for i in range(a + c)]
    best = b''
    for t, e in ents(base):
        if t != 3: continue                      # RT_ICON
        for _, e2 in ents(base + (e & 0x7fffffff)):
            _, e3 = ents(base + (e2 & 0x7fffffff))[0]
            r, size = struct.unpack_from('<II', b, base + e3)
            d = b[off(r):off(r) + size]
            if d[:4] == b'\x89PNG' and len(d) > len(best): best = d
    if not best: sys.exit('no PNG icon in ' + sys.argv[1])
    out = os.path.join(res, 'drawable-nodpi', 'ic_game.png')
    os.makedirs(os.path.dirname(out), exist_ok=True)
    open(out, 'wb').write(best)
    print(out, len(best))

main()
