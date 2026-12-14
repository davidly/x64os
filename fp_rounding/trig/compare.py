"""Compares every results/*.txt with the correctly rounded references for inputs.txt.

Usage:
  compare.py                 print the summary tables
  compare.py --write         also regenerate RESULTS.md
  compare.py --detail NAME   list the results in results/NAME.txt that differ from the Intel-pi reference
  compare.py --errors        print each implementation's largest error from the exact Intel-pi value, in ULPs
                             (recomputes the exact values of the inexact cases with ref.py; takes about a minute)

ref-pi66.txt reduces arguments with Intel's 66-bit pi, the convention FSIN, FCOS and FPTAN follow. ref-true.txt uses
true pi: the mathematical functions. ref.py regenerates both.
"""
from fractions import Fraction
from pathlib import Path
import math
import statistics
import sys

HERE = Path(__file__).resolve().parent
NAMES = ('sine', 'cosine', 'tangent')
RANGES = ('below 1', '1 to 2^10', '2^10 to 2^32', '2^32 to 2^63')


def pairs(path):
    """Returns one tuple of (se, significand) pairs per data line, skipping # header lines."""
    out = []
    for line in open(path):
        if line.startswith('#') or not line.strip():
            continue
        v = [int(t, 16) for t in line.split()]
        out.append(tuple(zip(v[0::2], v[1::2])))
    return out


def value(se, sig):
    e = se & 0x7fff
    v = Fraction(sig) * Fraction(2) ** ((e or 1) - 16383 - 63)
    return -v if se & 0x8000 else v


def ulps(a, b):
    """Distance in units in the last place between two 80-bit values; None when the signs differ."""
    if (a[0] ^ b[0]) & 0x8000 and (a[1] or b[1]):
        return None
    lin = lambda x: ((x[0] & 0x7fff) << 63) + (x[1] & ((1 << 63) - 1))
    return abs(lin(a) - lin(b))


def correct_bits(ref, got):
    """64 - log2(error in ulps of the reference), with errors of at most 1 ulp counting as 64."""
    r = value(*ref)
    if r == 0:
        return None
    ulp = Fraction(2) ** ((ref[0] & 0x7fff) - 16383 - 63)
    err = abs(value(*got) - r) / ulp
    return 64 - (math.log2(err) if err > 1 else 0)


def range_of(x):
    a = abs(value(*x))
    return RANGES[0] if a < 1 else RANGES[1] if a < 2 ** 10 else RANGES[2] if a < 2 ** 32 else RANGES[3]


def medians(ref, got, inputs):
    """Median correct bits of sine and cosine together, per argument range."""
    by = {r: [] for r in RANGES}
    for x, rr, gg in zip(inputs, ref, got):
        for col in (0, 1):
            b = correct_bits(rr[col], gg[col])
            if b is not None:
                by[range_of(x[0])].append(b)
    return [statistics.median(by[r]) if by[r] else None for r in RANGES]


def summarize(name, got, ref, true, inputs):
    exact, worst = [], 0
    for col in range(3):
        d = [ulps(r[col], g[col]) for r, g in zip(ref, got)]
        exact.append(sum(1 for x in d if x == 0))
        worst = None if worst is None or None in d else max(worst, max(d))
    return {'name': name, 'exact': exact, 'worst': worst,
            'pi66': medians(ref, got, inputs), 'true': medians(true, got, inputs)}


def fmt_bits(v):
    return '' if v is None else '%.1f' % v


def tables(rows, n, header):
    out = ['| implementation | %s |' % ' | '.join('%s exact / %d' % (c, n) for c in NAMES) + ' largest distance |',
           '|---|---:|---:|---:|---:|']
    for r in rows:
        worst = 'wrong sign' if r['worst'] is None else '%d ULP' % r['worst']
        out.append('| %s | %s | %s |' % (r['name'], ' | '.join(str(e) for e in r['exact']), worst))
    for key, title in (('pi66', "Intel's 66-bit pi (ref-pi66.txt)"), ('true', 'true pi (ref-true.txt)')):
        out += ['', 'Median correct bits of sine and cosine, against %s, by argument magnitude:' % title, '',
                '| implementation | %s |' % ' | '.join(RANGES), '|---|' + '---:|' * len(RANGES)]
        for r in rows:
            out.append('| %s | %s |' % (r['name'], ' | '.join(fmt_bits(v) for v in r[key])))
    return '\n'.join(header + out) + '\n'


def largest_errors(files, ref, inputs):
    """Largest |result - exact| / ulp(exact) per implementation and column, under Intel's 66-bit pi."""
    import os
    from decimal import Decimal
    os.environ['PIBITS'] = '66'
    g = {}
    exec(open(HERE/'ref.py').read().split('for line in sys.stdin:')[0], g)
    results = {f.stem: pairs(f) for f in files}
    results = {k: v for k, v in results.items() if len(v) == len(inputs)}
    # Exact results are within 0.5 ULP, so only inputs some implementation got inexact can set the maximum.
    todo = sorted({i for rows in results.values() for i in range(len(inputs)) for j in range(3) if rows[i][j] != ref[i][j]})
    worst = {k: [Decimal(0)] * 3 for k in results}
    for i in todo:
        s, c = g['sincos'](g['val'](*inputs[i][0]))
        for j, e in enumerate((s, c, s / c)):
            ulp = Decimal(2) ** (g['enc'](e)[0] % 0x8000 - 16383 - 63)
            for k, rows in results.items():
                if rows[i][j] != ref[i][j]:
                    worst[k][j] = max(worst[k][j], abs(g['val'](*rows[i][j]) - e) / ulp)
    for k in sorted(worst):
        print('%-22s %s' % (k, '  '.join(('%s %.3f' if w < 1000 else '%s %.2e') % (n, w) if w > Decimal('0.5') else '%s <=0.5' % n
                                          for n, w in zip(NAMES, worst[k]))))


def main(argv):
    inputs = pairs(HERE/'inputs.txt')
    ref = pairs(HERE/'ref-pi66.txt')
    true = pairs(HERE/'ref-true.txt')
    files = sorted((HERE/'results').glob('*.txt'))
    if '--detail' in argv:
        name = argv[argv.index('--detail') + 1]
        got = pairs(HERE/'results'/(name + '.txt'))
        for i, (x, r, g) in enumerate(zip(inputs, ref, got)):
            for col in range(3):
                d = ulps(r[col], g[col])
                if d != 0:
                    print('%4d %04x %016x %-7s got %04x %016x expected %04x %016x  %s' % (
                        i, x[0][0], x[0][1], NAMES[col], g[col][0], g[col][1], r[col][0], r[col][1],
                        'wrong sign' if d is None else '%d ulp' % d))
        return
    if '--errors' in argv:
        largest_errors(files, ref, inputs)
        return
    rows = []
    # The convention itself: a perfect implementation of Intel's reduction, measured against true pi.
    conv = summarize("Intel's 66-bit pi, exactly rounded (ref-pi66.txt)", ref, ref, true, inputs)
    for f in files:
        got = pairs(f)
        if len(got) != len(inputs):
            print('skipping %s: %d results for %d inputs' % (f.name, len(got), len(inputs)))
            continue
        rows.append(summarize(f.stem, got, ref, true, inputs))
    rows.append(conv)
    header = ['# x87 trig sample results', '', '<!-- generated by compare.py --write -->', '',
              '%d arguments from inputs.txt. "exact" counts results equal to ref-pi66.txt: the exact result with '
              "Intel's 66-bit pi, rounded to 64 bits. Correct bits are 64 - log2(error in ULPs of the reference); "
              'errors of at most 1 ULP count as 64.' % len(inputs), '']
    text = tables(rows, len(inputs), header)
    sources = ['', '## Sources', '']
    for f in files:
        meta = [l[2:].strip() for l in open(f) if l.startswith('# ') and not l.startswith('# command')]
        sources.append('- **%s**: %s' % (f.stem, '; '.join(meta)))
    print(text)
    if '--write' in argv:
        with open(HERE/'RESULTS.md', 'w', newline='\n') as f:
            f.write(text + '\n'.join(sources) + '\n')
        print('wrote RESULTS.md')


if __name__ == '__main__':
    main(sys.argv[1:])
