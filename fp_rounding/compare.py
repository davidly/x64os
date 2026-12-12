"""Compares every results/*.txt with expected.txt.

Usage:
  compare.py                          summary table: per kind, wrong values / right values with wrong flags
  compare.py --markdown               the same table as markdown (written to RESULTS.md by --write)
  compare.py --write                  regenerate RESULTS.md
  compare.py --detail NAME [--kind K] [--values]   list NAME's mismatching cases (--values: wrong values only)
  compare.py --diff A B [--kind K]    list the cases where results A and B differ from each other
"""
import collections
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ORDER = ['intel', 'amd', 'native', 'rosetta', 'x64os', 'x32os', 'qemu', 'prism']   # column order by name prefix
EXP = [line.rstrip('\n').split('\t') for line in open(HERE/'expected.txt')]
KINDS = list(collections.OrderedDict.fromkeys(label.split()[0] for label, _ in EXP))


def load(path):
    lines, header = {}, []
    for line in open(path):
        if line.startswith('#'):
            header.append(line[1:].strip())
            continue
        parts = line.split(None, 1)
        if parts and parts[0].isdigit():
            lines[int(parts[0])] = parts[1].strip() if len(parts) > 1 else ''
    return lines, header


def rank(name):
    return next((i for i, p in enumerate(ORDER) if name.startswith(p)), len(ORDER)), name


RESULTS = {p.stem: load(p) for p in sorted((HERE/'results').glob('*.txt'), key=lambda p: rank(p.stem))}


def flag_names(h):
    v = int(h, 16)
    names = [n for b, n in ((1, 'IE'), (2, 'DE'), (4, 'ZE'), (8, 'OE'), (16, 'UE'), (32, 'PE'), (0x200, 'C1')) if v & b]
    return '|'.join(names) or '-'


def show(r):
    if r in ('skip', 'n/a', 'missing'):
        return r
    v, f = (r.split() + ['?'])[:2]
    return '%s %-10s' % (v, flag_names(f) if f != '?' else '?')


def summary():
    """Returns {kind: {name: (cases run, wrong values, right values with wrong flags)}}."""
    table = collections.OrderedDict((k, {}) for k in KINDS + ['total'])
    for name, (got, _) in RESULTS.items():
        for kind in KINDS:
            table[kind][name] = [0, 0, 0]
        table['total'][name] = [0, 0, 0]
        for i, (label, e) in enumerate(EXP):
            g = got.get(i, 'missing')
            if g in ('skip', 'n/a'):
                continue
            for row in (table[label.split()[0]][name], table['total'][name]):
                row[0] += 1
                if g != e:
                    row[1 if g.split()[:1] != e.split()[:1] else 2] += 1
    return table


def cell(t, v, f):
    if not t:
        return 'n/a'
    if not v and not f:
        return 'ok'
    return '%d / %d' % (v, f)


def text_table():
    names = list(RESULTS)
    width = max(14, *(len(n) + 2 for n in names))
    out = ['cells: wrong values / right values with wrong flags ("ok" = all %s match)' % 'cases',
           '%-12s%-6s' % ('kind', 'cases') + ''.join(n.ljust(width) for n in names)]
    for kind, row in summary().items():
        n = max(t for t, _, _ in row.values()) if row else 0
        out.append('%-12s%-6s' % (kind, n) + ''.join(cell(*row[nm]).ljust(width) for nm in names))
    return '\n'.join(out)


def markdown_table():
    names = list(RESULTS)
    out = ['| kind | cases | ' + ' | '.join(names) + ' |', '|---|---:|' + '---|' * len(names)]
    for kind, row in summary().items():
        n = max(t for t, _, _ in row.values()) if row else 0
        out.append('| %s | %d | ' % (kind, n) + ' | '.join(cell(*row[nm]) for nm in names) + ' |')
    out += ['', 'Cells: cases with a wrong value / cases with the right value but wrong exception flags (or x87 C1). '
            '"n/a": not run (ROUNDSD without SSE4.1 in CPUID, 64-bit conversions in 32-bit code).', '',
            '## Sources', '']
    for name, (_, header) in RESULTS.items():
        out.append('- **%s**: %s' % (name, '; '.join(h for h in header if not h.startswith('command')) or 'no header'))
    return '\n'.join(out)


def detail(name, kind, values_only):
    got = RESULTS[name][0]
    for i, (label, e) in enumerate(EXP):
        g = got.get(i, 'missing')
        if g in ('skip', 'n/a') or g == e or (kind and label.split()[0] != kind):
            continue
        if values_only and g.split()[:1] == e.split()[:1]:
            continue
        print('%-62s expected %s  got %s' % (label, show(e), show(g)))


def diff(a, b, kind):
    ga, gb = RESULTS[a][0], RESULTS[b][0]
    print('%-62s %-30s %-30s %s' % ('case', a, b, 'expected'))
    for i, (label, e) in enumerate(EXP):
        x, y = ga.get(i, 'missing'), gb.get(i, 'missing')
        if x != y and (not kind or label.split()[0] == kind):
            print('%-62s %-30s %-30s %s' % (label, show(x), show(y), show(e)))


if __name__ == '__main__':
    a = sys.argv[1:]
    kind = a[a.index('--kind') + 1] if '--kind' in a else None
    if '-h' in a or '--help' in a:
        print(__doc__)
    elif '--detail' in a:
        detail(a[a.index('--detail') + 1], kind, '--values' in a)
    elif '--diff' in a:
        i = a.index('--diff')
        diff(a[i + 1], a[i + 2], kind)
    elif '--write' in a:
        body = open(HERE/'RESULTS.md').read() if (HERE/'RESULTS.md').exists() else ''
        marker = '<!-- table: generated by compare.py --write -->'
        head = body.split(marker)[0] if marker in body else '# x86 rounding probe results\n\n'
        with open(HERE/'RESULTS.md', 'w', newline='\n') as f:
            f.write(head + marker + '\n\n' + markdown_table() + '\n')
        print('wrote RESULTS.md')
    elif '--markdown' in a:
        print(markdown_table())
    else:
        print(text_table())
