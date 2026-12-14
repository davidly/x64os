"""Builds the x87 trig probe and records one implementation's FSIN, FCOS and FPTAN results in results/<name>.txt.

Usage:
  run.py build                       build every probe this host can build into build/
  run.py run IMPL [--name NAME]      run one implementation on inputs.txt and write results/NAME.txt
  run.py list                        show the implementations this host can run

IMPL and the default NAME work as in ../run.py: x64os, x32os, native64, native32, qemu64 and qemu32. For example
native64 writes intel64-linux on an Intel Linux machine, rosetta-macos on an Apple silicon Mac and prism64 on Windows
on Arm. Then run compare.py.
"""
from pathlib import Path
import os
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import run as base  # noqa: E402  (fp_rounding/run.py: host detection, naming and result headers)

BUILD = HERE/'build'
SRC = HERE/'trig_probe.c'
INPUTS = HERE/'inputs.txt'
EXE = base.EXE
SYSTEM = base.SYSTEM


def build():
    BUILD.mkdir(exist_ok=True)
    built = []
    # Static Linux ELFs for x64os, x32os and QEMU.
    for bits, extra in ((64, []), (32, ['-msse2'])):
        cxx = base.x86_toolchain.compiler(bits, 'g++')
        if not cxx.exists():
            print('skipping trig%d.elf: no cross compiler at %s' % (bits, cxx))
            continue
        out = BUILD/('trig%d.elf' % bits)
        if base.run([cxx, '-x', 'c++', '-O2', '-static', *extra, SRC, '-o', out]).returncode == 0:
            built.append(out)
    # The probe built for this host's own x86 execution: hardware, Rosetta 2 or Prism.
    targets = []
    if SYSTEM == 'Darwin':
        targets.append((64, ['clang++', '-arch', 'x86_64']))
    elif os.name == 'nt':
        clang = shutil.which('clang++') or r'C:\Program Files\LLVM\bin\clang++.exe'
        targets.append((64, [clang, '--target=x86_64-pc-windows-msvc', '-D_CRT_SECURE_NO_WARNINGS']))
        targets.append((32, [clang, '--target=i686-pc-windows-msvc', '-msse2', '-D_CRT_SECURE_NO_WARNINGS']))
    elif base.host_arch() == 'x64':
        targets.append((64, ['g++', '-static']))
        targets.append((32, ['g++', '-static', '-m32', '-msse2']))
    for bits, cc in targets:
        out = BUILD/('trig_native%d%s' % (bits, EXE))
        if base.run([*cc, '-x', 'c++', '-O2', SRC, '-o', out]).returncode == 0:
            built.append(out)
            # On x86 Linux the static native probe is also the ELF that x64os and x32os run.
            elf = BUILD/('trig%d.elf' % bits)
            if SYSTEM == 'Linux' and not elf.exists():
                shutil.copy(out, elf)
                built.append(elf)
        else:
            print('could not build', out.name)
    print('built:', ', '.join(p.name for p in built) or 'nothing')


def commands():
    """Returns {impl: (command, default result name)} for what is built and installed here."""
    found = {}
    for bits, emu in ((64, 'x64os'), (32, 'x32os')):
        elf = BUILD/('trig%d.elf' % bits)
        exe = base.ROOT/(emu + EXE)
        if elf.exists() and exe.exists():
            found[emu] = ([exe, elf], '%s-%s' % (emu, base.HOST))
        qemu = shutil.which('qemu-x86_64' if bits == 64 else 'qemu-i386')
        if elf.exists() and qemu:
            found['qemu%d' % bits] = ([qemu, elf], 'qemu%d' % bits)
        native = BUILD/('trig_native%d%s' % (bits, EXE))
        if native.exists():
            found['native%d' % bits] = ([native], base.native_name(bits))
    return found


def run_impl(impl, name):
    found = commands()
    if impl not in found:
        sys.exit('%s is not available on this host; run "run.py build" first, or see "run.py list"' % impl)
    cmd, default = found[impl]
    with open(INPUTS) as f:
        r = subprocess.run([str(c) for c in cmd], stdin=f, capture_output=True, text=True)
    lines = [l.strip() for l in r.stdout.splitlines() if len(l.split()) == 6]
    expected = sum(1 for l in open(INPUTS) if l.strip())
    if len(lines) != expected:
        print(r.stderr[-2000:])
        sys.exit('%s printed %d results; expected %d (exit code %d)' % (impl, len(lines), expected, r.returncode))
    out = HERE/'results'/((name or default) + '.txt')
    out.parent.mkdir(exist_ok=True)
    with open(out, 'w', newline='\n') as f:
        f.write(base.describe(impl, cmd))
        f.write('\n'.join(lines) + '\n')
    print('wrote', out.relative_to(HERE))


if __name__ == '__main__':
    args = sys.argv[1:]
    if not args or args[0] in ('-h', '--help'):
        print(__doc__)
    elif args[0] == 'build':
        build()
    elif args[0] == 'list':
        for impl, (cmd, name) in commands().items():
            print('%-9s -> results/%s.txt' % (impl, name))
    elif args[0] == 'run' and len(args) >= 2:
        run_impl(args[1], args[args.index('--name') + 1] if '--name' in args else None)
    else:
        sys.exit(__doc__)
