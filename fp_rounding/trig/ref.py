#!/usr/bin/env python3
# Correctly rounded 80-bit references for sine, cosine and tangent, using 500-digit decimal arithmetic.
#   python3 ref.py < inputs.txt > ref-true.txt               # true pi
#   PIBITS=66 python3 ref.py < inputs.txt > ref-pi66.txt     # Intel's 66-bit pi for argument reduction
# Input lines are "se significand" in hex; output lines are "se significand" for sine, cosine and tangent.
# Each run takes about 45 seconds for the 3,600 inputs.
import sys
from decimal import Decimal as D, getcontext
getcontext().prec = 520
def pi():
    getcontext().prec += 10
    def arctan_inv(n):
        x = D(1) / n; x2 = x * x; s = x; t = x; k = 1
        while True:
            t *= -x2; k += 2; term = t / k
            if abs(term) < D(10) ** -530: break
            s += term
        return s
    p = 4 * (4 * arctan_inv(5) - arctan_inv(239))
    getcontext().prec -= 10
    return +p
PI = pi()
import os
if os.environ.get('PIBITS'):
    b = int(os.environ['PIBITS'])
    mode = os.environ.get('PIROUND', 'ROUND_HALF_EVEN')
    PI = (PI * D(2) ** (b - 2)).to_integral_value(rounding=mode) / D(2) ** (b - 2)
def val(se, sig):
    s = -1 if se & 0x8000 else 1
    e = se & 0x7fff
    if e == 0: e = 1
    return s * D(sig) * D(2) ** (e - 16383 - 63)
def enc(v):
    if v == 0: return (0, 0)
    sign = 0x8000 if v < 0 else 0
    a = abs(v)
    e = int(a.ln() / D(2).ln()) - 2
    while D(2) ** (e + 1) <= a: e += 1
    while D(2) ** e > a: e -= 1
    q = int((a / D(2) ** (e - 63)).to_integral_value(rounding='ROUND_HALF_EVEN'))
    if q == 1 << 64: q >>= 1; e += 1
    return (sign | (e + 16383), q)
def sincos(x):
    k = (x / (PI / 2)).to_integral_value(rounding='ROUND_HALF_EVEN')
    r = x - k * PI / 2
    r2 = r * r
    s = D(0); t = r; n = 1
    while abs(t) > D(10) ** -510:
        s += t; t = -t * r2 / ((n + 1) * (n + 2)); n += 2
    c = D(0); t = D(1); n = 0
    while abs(t) > D(10) ** -510:
        c += t; t = -t * r2 / ((n + 1) * (n + 2)); n += 2
    q = int(k) % 4
    return [(s, c), (c, -s), (-s, -c), (-c, s)][q]
for line in sys.stdin:
    se, sig = (int(v, 16) for v in line.split())
    x = val(se, sig)
    s, c = sincos(x)
    out = [enc(s), enc(c), enc(s / c)]
    print(' '.join('%04x %016x' % o for o in out))
