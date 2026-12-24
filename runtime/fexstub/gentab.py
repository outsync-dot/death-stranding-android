# Tables for stubs.c, computed to 50 digits (python -I gentab.py > tables.h)
import struct
from decimal import Decimal as D, getcontext
getcontext().prec = 50
LN2 = D(2).ln()
def d(x): return float(x).hex()
OFF = 0x3f330000
def f32(b): return struct.unpack('<f', struct.pack('<I', b))[0]
rows = []
for i in range(16):
    lo, hi = OFF + (i << 19), OFF + ((i + 1) << 19)
    a, b = f32(lo), f32(hi)          # z in [a, b); f32 handles the step at 1.0
    invc = 1.0 if a <= 1.0 < b else float(2 / (D(a) + D(b)))
    rows.append((invc, -D(invc).ln()))
print('/* made by gentab.py */')
print('static const double T_log[16][3] = { /* 1/c, log2(c), ln(c) */')
for invc, l in rows: print('  { %s, %s, %s },' % (invc.hex(), d(l / LN2 + 0), d(l + 0)))
print('};')
print('static const unsigned long long T_exp[32] = { /* bits(2^(i/32)) - (i << 47) */')
for i in range(32):
    v = float((LN2 * i / 32).exp()); print('  0x%xull,' % (struct.unpack('<Q', struct.pack('<d', v))[0] - (i << 47)))
print('};')
print('#define LN2_D %s' % d(LN2))
