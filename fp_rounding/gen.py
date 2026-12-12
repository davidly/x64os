"""Generates probe.cxx (x86 rounding probe) and expected.txt (x86 reference results computed with exact arithmetic).

Reference rules (Intel SDM): round-to-nearest-even, down, up, toward zero; tininess is detected after rounding;
with UM masked, UE is set only when a tiny result is also inexact; FTZ flushes any tiny result to a signed zero and
sets UE and PE; DAZ treats denormal sources as signed zeros and doesn't set DE; invalid operations return the
indefinite values; x87 C1 is set when a result's magnitude was rounded up.
"""
from fractions import Fraction as F
import math
import struct
import sys

RN, RD, RU, RZ = range(4)
IE, DE, ZE, OE, UE, PE = 1, 2, 4, 8, 16, 32
C1 = 0x200
INF = 'inf'

DBL = dict(p=53, emin=-1022, emax=1023, bits=64)
FLT = dict(p=24, emin=-126, emax=127, bits=32)


def ext(p):
    return dict(p=p, emin=-16382, emax=16383, bits=80)


def round_frac(x, p, emin, emax, rc):
    """Rounds a nonzero exact value. Returns (value or signed INF, inexact, tiny_after_rounding, overflow, mag_up)."""
    s = -1 if x < 0 else 1
    a = abs(x)
    def rnd(a, quantum):
        q = a / quantum
        n = q.numerator // q.denominator
        rem = q - n
        if rem == 0:
            return n * quantum, False
        up = (rc == RN and (rem > F(1, 2) or (rem == F(1, 2) and n % 2 == 1))) or \
             (rc == RU and s > 0) or (rc == RD and s < 0)
        return (n + 1 if up else n) * quantum, True
    e = a.numerator.bit_length() - a.denominator.bit_length()
    while F(2) ** e > a: e -= 1
    while F(2) ** (e + 1) <= a: e += 1
    unbounded, _ = rnd(a, F(2) ** (e - p + 1))
    tiny = unbounded < F(2) ** emin
    value, inexact = rnd(a, F(2) ** (max(e, emin) - p + 1))
    maxval = (2 ** p - 1) * F(2) ** (emax - p + 1)
    if value > maxval:
        to_inf = rc == RN or (rc == RU and s > 0) or (rc == RD and s < 0)
        return (s, INF) if to_inf else s * maxval, True, False, True, to_inf
    return s * value, inexact, tiny, False, value > a


def encode(v, fmt, neg_zero=False):
    """Encodes an exact value (Fraction, (sign, INF), or 'nan:<hex>') in fmt; returns a hex string."""
    p, emin, bits = fmt['p'], fmt['emin'], fmt['bits']
    if bits == 80:
        p = 64
    if isinstance(v, str):
        return v[4:]
    sign = 0
    if isinstance(v, tuple):
        sign = 1 if v[0] < 0 else 0
        if bits == 64: return '%016x' % (sign << 63 | 0x7ff << 52)
        if bits == 32: return '%08x' % (sign << 31 | 0xff << 23)
        return '%04x%016x' % (sign << 15 | 0x7fff, 1 << 63)
    if v < 0 or (v == 0 and neg_zero):
        sign, v = 1, -v
    if v == 0:
        if bits == 64: return '%016x' % (sign << 63)
        if bits == 32: return '%08x' % (sign << 31)
        return '%04x%016x' % (sign << 15, 0)
    e = v.numerator.bit_length() - v.denominator.bit_length()
    while F(2) ** e > v: e -= 1
    while F(2) ** (e + 1) <= v: e += 1
    if bits == 80:
        be = max(e, emin)
        m = v / F(2) ** (be - 63)
        assert m.denominator == 1
        biased = be + 16383 if e >= emin else 0
        return '%04x%016x' % (sign << 15 | biased, m.numerator)
    if e < emin:
        m = v / F(2) ** (emin - p + 1)
        assert m.denominator == 1
        biased, frac = 0, m.numerator
    else:
        m = v / F(2) ** (e - p + 1)
        assert m.denominator == 1
        biased, frac = e + (127 if bits == 32 else 1023), m.numerator - 2 ** (p - 1)
    if bits == 64: return '%016x' % (sign << 63 | biased << 52 | frac)
    return '%08x' % (sign << 31 | biased << 23 | frac)


def is_denormal(x, fmt):
    return isinstance(x, F) and x != 0 and abs(x) < F(2) ** fmt['emin']


def arith(op, a, b, fmt, rc, mxenv=0, x87=False):
    """Returns (encoded result, flags) for a op b, or sqrt(a)."""
    flags = 0
    daz, ftz = mxenv & 2, mxenv & 1
    if not x87:
        for v in ([a] if op == 'sqrt' else [a, b]):
            if is_denormal(v, fmt):
                if not daz: flags |= DE
        if daz:
            a = F(0) if is_denormal(a, fmt) else a
            if b is not None: b = F(0) if is_denormal(b, fmt) else b
    default_nan = {64: 'nan:fff8000000000000', 32: 'nan:ffc00000', 80: 'nan:ffffc000000000000000'}[fmt['bits']]
    if op == 'sqrt':
        if a < 0: return encode(default_nan, fmt), flags | IE, 0
        n, d = a.numerator, a.denominator
        K = 400
        t = math.isqrt(n * 4 ** K // d)
        exact = t * t * d == n * 4 ** K
        x = F(t, 2 ** K) if exact else F(2 * t + 1, 2 ** (K + 1))
    elif op == 'div':
        if b == 0:
            if a == 0: return encode(default_nan, fmt), flags | IE, 0
            return encode((1 if a > 0 else -1, INF), fmt), flags | ZE, 0
        x = a / b
    else:
        x = {'add': a + b, 'sub': a - b, 'mul': a * b}[op]
    if x == 0:
        # products and quotients take the sign of the operands (all zero inputs here are +0);
        # a sum that cancels is +0, or -0 when rounding down
        if op in ('mul', 'div'): neg = (a < 0) != (b < 0)
        else: neg = rc == RD and not (a == 0 and b == 0)
        return encode(F(0), fmt, neg_zero=neg), flags, 0
    v, inexact, tiny, overflow, up = round_frac(x, fmt['p'], fmt['emin'], fmt['emax'], rc)
    c1 = C1 if (x87 and inexact and up) else 0
    if overflow:
        return encode(v, fmt), flags | OE | PE, c1
    if ftz and tiny:
        return encode(F(0), fmt, neg_zero=(x < 0)), flags | UE | PE, 0
    if inexact: flags |= PE
    if tiny and inexact: flags |= UE
    return encode(v, fmt), flags, c1


def to_int(x, rc, bits, trunc=False, x87=False):
    indefinite = '%0*x' % (bits // 4, 1 << (bits - 1))
    if not isinstance(x, F):
        return indefinite, IE, 0
    if trunc: rc = RZ
    n = math.floor(x)
    rem = x - n
    if rem:
        up = (rc == RN and (rem > F(1, 2) or (rem == F(1, 2) and n % 2))) or rc == RU or (rc == RZ and x < 0)
        n = n + 1 if up else n
    if not (-(1 << (bits - 1)) <= n < (1 << (bits - 1))):
        return indefinite, IE, 0
    c1 = C1 if (x87 and rem and abs(n) > abs(x)) else 0
    return '%0*x' % (bits // 4, n & ((1 << bits) - 1)), PE if rem else 0, c1


def round_int(x, rc):
    """FRNDINT / ROUNDSD on an exact value: (result Fraction, inexact)."""
    n = math.floor(x)
    rem = x - n
    if not rem: return x, False
    up = (rc == RN and (rem > F(1, 2) or (rem == F(1, 2) and n % 2))) or rc == RU or (rc == RZ and x < 0)
    return F(n + 1 if up else n), True


def bits_d(x):
    return struct.unpack('<Q', struct.pack('<d', x))[0]


def dec_d(u):
    s, e, m = u >> 63, u >> 52 & 0x7ff, u & (1 << 52) - 1
    if e == 0x7ff: return 'nan' if m else (-1 if s else 1, INF)
    v = F(m, 2 ** 52) * F(2) ** -1022 if e == 0 else F(m + 2 ** 52, 2 ** 52) * F(2) ** (e - 1023)
    return -v if s else v


def dec_f(u):
    s, e, m = u >> 31, u >> 23 & 0xff, u & (1 << 23) - 1
    if e == 0xff: return 'nan' if m else (-1 if s else 1, INF)
    v = F(m, 2 ** 23) * F(2) ** -126 if e == 0 else F(m + 2 ** 23, 2 ** 23) * F(2) ** (e - 127)
    return -v if s else v


P2 = lambda n: F(2) ** n
DMAX = (2 - P2(-52)) * P2(1023)
FMAX = (2 - P2(-23)) * P2(127)


def enc_input(v, kind):
    """Bytes for an input value: double (8), float (4) or extended (10), little-endian."""
    if kind == 'd':
        if v == 'nan': u = 0x7ff8000000000000
        elif v == 'snan': u = 0x7ff4000000000000
        elif isinstance(v, tuple): u = int(encode(v, DBL), 16)
        else: u = int(encode(v, DBL, neg_zero=False), 16)
        return list(u.to_bytes(8, 'little'))
    if kind == 'f':
        u = 0x7fc00000 if v == 'nan' else int(encode(v, FLT), 16)
        return list(u.to_bytes(4, 'little'))
    if v == 'nan':
        h = 'ffffc000000000000000'
    else:
        h = encode(v, ext(64))
    se, m = int(h[:4], 16), int(h[4:], 16)
    return list(m.to_bytes(8, 'little')) + list(se.to_bytes(2, 'little'))


cases = []   # (kind, op, rc, pc, env, a_bytes, b_bytes, label, expected or None for x64-only)
expected = []


def add(kind, op, rc, pc, env, a, b, label, exp):
    cases.append((kind, op, rc, pc, env, a, b, label))
    expected.append(exp)


OPS = ['add', 'sub', 'mul', 'div', 'sqrt']
RCN = 'NDUZ'

# SSE double arithmetic
sse_d = [
    ('add', 1, P2(-53)), ('add', 1, 3 * P2(-54)), ('add', -1, -P2(-53)), ('sub', 1, P2(-54)),
    ('add', dec_d(bits_d(0.1)), dec_d(bits_d(0.2))),
    ('mul', dec_d(bits_d(0.1)), 3), ('mul', 1 + P2(-52), 1 + P2(-52)),
    ('mul', DMAX, 2), ('mul', -DMAX, 2), ('div', 1, 3), ('div', 2, 3), ('div', -1, 3),
    ('div', 1, 0), ('div', 0, 0), ('sqrt', 2, None), ('sqrt', 3, None), ('sqrt', -1, None),
    ('mul', P2(-1022), F(1, 2)), ('mul', P2(-1074), F(1, 2)), ('mul', P2(-1074), F(3, 2)),
    ('mul', 1 - P2(-52), P2(-1022) * (1 + P2(-52))), ('mul', -(1 - P2(-52)), P2(-1022) * (1 + P2(-52))),
    ('add', P2(-1074), 0), ('mul', P2(-1074), P2(60)),
]
for env in (0, 1, 2, 3):
    for rc in range(4):
        for op, a, b in sse_d:
            a, b = F(a), (None if b is None else F(b))
            if env and not (abs(a) < P2(-1000) or (b is not None and abs(b) < P2(-1000))):
                continue
            r, fl, _ = arith(op, a, b, DBL, rc, env)
            add('sse_d', OPS.index(op), rc, 0, env, enc_input(a, 'd'), enc_input(b if b is not None else a, 'd'),
                'sse_d %s %s,%s rc=%s%s' % (op, encode(a, DBL), encode(b, DBL) if b is not None else '-', RCN[rc],
                                             ' ftz' * (env & 1) + ' daz' * (env >> 1 & 1)), '%s %02x' % (r, fl))

# SSE float arithmetic
sse_f = [
    ('add', 1, P2(-24)), ('add', 1, 3 * P2(-25)), ('add', -1, -P2(-24)), ('div', 1, 3), ('div', -2, 3),
    ('mul', FMAX, 2), ('div', 0, 0), ('sqrt', 2, None), ('sqrt', -1, None), ('mul', P2(-126), F(1, 2)),
    ('mul', 1 - P2(-23), P2(-126) * (1 + P2(-23))), ('mul', P2(-149), F(1, 2)),
]
for env in (0, 1):
    for rc in range(4):
        for op, a, b in sse_f:
            a, b = F(a), (None if b is None else F(b))
            if env and not (abs(a) < P2(-100) or (b is not None and abs(b) < P2(-100))):
                continue
            r, fl, _ = arith(op, a, b, FLT, rc, env)
            add('sse_f', OPS.index(op), rc, 0, env, enc_input(a, 'f'), enc_input(b if b is not None else a, 'f'),
                'sse_f %s %s,%s rc=%s%s' % (op, encode(a, FLT), encode(b, FLT) if b is not None else '-', RCN[rc],
                                             ' ftz' * env), '%s %02x' % (r, fl))

# x87 arithmetic, every precision control setting
x87 = [('div', 1, 3), ('div', 2, 3), ('div', -1, 3), ('add', 1, P2(-64)), ('add', 1, 3 * P2(-65)),
       ('add', 1, P2(-53)), ('add', 1, P2(-24)), ('sqrt', 2, None), ('mul', 1 + P2(-63), 1 + P2(-63)),
       ('div', 0, 0), ('sqrt', -1, None), ('div', 1, 0)]
PCS = {0: 24, 2: 53, 3: 64}
for pcbits, prec in PCS.items():
    for rc in range(4):
        for op, a, b in x87:
            a, b = F(a), (None if b is None else F(b))
            r, fl, c1 = arith(op, a, b, ext(prec), rc, x87=True)
            add('x87', OPS.index(op), rc, pcbits, 0, enc_input(a, 'x'), enc_input(b if b is not None else F(0), 'x'),
                'x87 %s %s,%s rc=%s pc=%d' % (op, encode(a, ext(64)), encode(b, ext(64)) if b is not None else '-',
                                              RCN[rc], prec), '%s %03x' % (r, fl | c1))

# x87 stores to double and float
def store(kind, fmt, vals):
    for rc in range(4):
        for x in vals:
            x = F(x)
            r, fl, c1 = arith('add', x, F(0), fmt, rc, x87=True)
            add(kind, 0, rc, 3, 0, enc_input(x, 'x'), enc_input(F(0), 'x'),
                '%s %s rc=%s' % (kind, encode(x, ext(64)), RCN[rc]), '%s %03x' % (r, fl | c1))
store('fst64', DBL, [1 + P2(-53), 1 + P2(-53) + P2(-63), -(1 + P2(-53)), P2(1024), -P2(1024), P2(-1075),
                     P2(-1075) * 3, P2(-1023) * (1 + P2(-60)), 1 + P2(-52) + P2(-53)])
store('fst32', FLT, [1 + P2(-24), 1 + P2(-24) + P2(-60), -(1 + P2(-24)), P2(128), P2(-150), P2(-127) * (1 + P2(-40))])

# x87 integer stores and FRNDINT
fist32 = [F(5, 2), F(-5, 2), F(3, 2), F(-1, 2), F(1, 2), 2 ** 31 - F(1, 2), -2 ** 31 - F(1, 2), F(2 ** 31),
          F(10 ** 10), 'nan', (1, INF)]
fist64 = [F(5, 2), F(-5, 2), 2 ** 63 - F(1, 2), F(2 ** 63), F(-2 ** 63), F(-2 ** 63 - 1), F(-2 ** 63) - F(1, 2) if False else F(-7, 2)]
for kind, vals, bits, trunc in (('fist32', fist32, 32, False), ('fist64', fist64, 64, False),
                                ('fistt32', [F(27, 10), F(-27, 10), F(2 ** 31), 2 ** 31 - F(1, 10), 'nan'], 32, True)):
    for rc in range(4):
        for x in vals:
            xv = x if isinstance(x, F) else x
            if isinstance(xv, F) and kind == 'fistt32' and xv.denominator == 10:
                xv = F(dec_d(bits_d(float(xv))))   # keep it exactly representable
            r, fl, c1 = to_int(xv if isinstance(xv, F) else None, rc, bits, trunc, x87=not trunc)
            add(kind, 0, rc, 3, 0, enc_input(xv, 'x'), enc_input(F(0), 'x'),
                '%s %s rc=%s' % (kind, xv if not isinstance(xv, F) else encode(xv, ext(64)), RCN[rc]), '%s %03x' % (r, fl | c1))
for rc in range(4):
    for x in [F(5, 2), F(-5, 2), F(1, 2), F(-1, 2), F(7, 4), F(4)]:
        v, inexact = round_int(x, rc)
        r = encode(v, ext(64), neg_zero=(v == 0 and x < 0))
        c1 = C1 if inexact and abs(v) > abs(x) else 0
        add('frndint', 0, rc, 3, 0, enc_input(x, 'x'), enc_input(F(0), 'x'), 'frndint %s rc=%s' % (x, RCN[rc]),
            '%s %03x' % (r, (PE if inexact else 0) | c1))

# SSE conversions
def dval(x):
    return F(dec_d(bits_d(float(x)))) if isinstance(x, float) else x
cvt_d = [F(5, 2), F(-5, 2), F(3, 2), F(-1, 2), F(1, 2), 2 ** 31 - F(1, 2), -2 ** 31 - F(1, 2), F(2 ** 31), 'nan', (1, INF)]
cvtt_d = [dval(2.7), dval(-2.7), dval(2147483647.9), F(2 ** 31), dval(-2147483648.9), F(-2 ** 31 - 1), 'nan']
cvt_s = [F(5, 2), F(-5, 2), F(1, 2), F(-3, 2), F(2 ** 31), 'nan']
cvt64 = [F(5, 2), F(2 ** 63), F(-2 ** 63), P2(51) + F(1, 2), -P2(51) - F(3, 2), 'nan']
for rc in range(4):
    for x in cvt_d:
        r, fl, _ = to_int(x if isinstance(x, F) else None, rc, 32)
        add('cvtsd2si', 0, rc, 0, 0, enc_input(x, 'd'), enc_input(F(0), 'd'), 'cvtsd2si %s rc=%s' % (x, RCN[rc]), '%s %02x' % (r, fl))
    for x in cvtt_d:
        r, fl, _ = to_int(x if isinstance(x, F) else None, rc, 32, trunc=True)
        add('cvttsd2si', 0, rc, 0, 0, enc_input(x, 'd'), enc_input(F(0), 'd'), 'cvttsd2si %s rc=%s' % (x, RCN[rc]), '%s %02x' % (r, fl))
    for x in cvt_s:
        r, fl, _ = to_int(x if isinstance(x, F) else None, rc, 32)
        add('cvtss2si', 0, rc, 0, 0, enc_input(x, 'f'), enc_input(F(0), 'f'), 'cvtss2si %s rc=%s' % (x, RCN[rc]), '%s %02x' % (r, fl))
    for x in cvt64:
        r, fl, _ = to_int(x if isinstance(x, F) else None, rc, 64)
        add('cvtsd2si64', 0, rc, 0, 0, enc_input(x, 'd'), enc_input(F(0), 'd'), 'cvtsd2si64 %s rc=%s' % (x, RCN[rc]), '%s %02x' % (r, fl))
    for x in [1 + P2(-24), 1 + P2(-24) + P2(-40), -(1 + P2(-24)), dval(3.5e38), -dval(3.5e38), P2(-150), P2(-150) * 3,
              dval(1 / 3), P2(-127) * (1 + P2(-30))]:
        x = F(x)
        r, fl, _ = arith('add', x, F(0), FLT, rc)
        fl = fl & ~DE | (DE if is_denormal(x, DBL) else 0)   # DE depends on the double source, not the float result
        add('cvtsd2ss', 0, rc, 0, 0, enc_input(x, 'd'), enc_input(F(0), 'd'),
            'cvtsd2ss %s rc=%s' % (encode(x, DBL), RCN[rc]), '%s %02x' % (r, fl))
# ROUNDSD: immediates 0-3 pick the mode, 4 uses MXCSR, 8 suppresses the precision exception
for mx in range(4):
    for imm in (0, 1, 2, 3, 4, 8, 12):
        for x in [F(5, 2), F(-5, 2), F(1, 2), F(-1, 2), F(7, 4), 'snan']:
            mode = mx if imm & 4 else imm & 3
            if x == 'snan':
                r, fl = '7ffc000000000000', IE
            else:
                v, inexact = round_int(x, mode)
                r = encode(v, DBL, neg_zero=(v == 0 and x < 0))
                fl = PE if inexact and not imm & 8 else 0
            add('roundsd', imm, mx, 0, 0, enc_input(x, 'd'), enc_input(F(0), 'd'),
                'roundsd imm=%d %s mxcsr rc=%s' % (imm, x, RCN[mx]), '%s %02x' % (r, fl))

KINDS = ['sse_d', 'sse_f', 'x87', 'fst64', 'fst32', 'fist32', 'fist64', 'fistt32', 'frndint',
         'cvtsd2si', 'cvttsd2si', 'cvtss2si', 'cvtsd2si64', 'cvtsd2ss', 'roundsd']

with open(sys.argv[1], 'w') as f:
    f.write('#include "probe_body.h"\nconst Case cases[] = {\n')
    for kind, op, rc, pc, env, a, b, label in cases:
        pa = (a + [0] * 16)[:16]
        pb = (b + [0] * 16)[:16]
        f.write('{%d,%d,%d,%d,%d,{%s},{%s}},\n' % (KINDS.index(kind), op, rc, pc, env, ','.join(map(str, pa)), ','.join(map(str, pb))))
    f.write('};\nconst unsigned ncases = sizeof(cases)/sizeof(cases[0]);\n#include "probe_main.h"\n')
with open(sys.argv[2], 'w') as f:
    for (kind, *_rest), exp in zip(cases, expected):
        f.write('%s\t%s\n' % (_rest[-1], exp))
print(len(cases), 'cases')
