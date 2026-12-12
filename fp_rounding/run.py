"""Builds the x86 rounding probe and records one implementation's results in results/<name>.txt.

Usage:
  run.py build                       build every probe this host can build into build/
  run.py run IMPL [--name NAME]      run one implementation and write results/NAME.txt
  run.py list                        show the implementations this host can run

IMPL is one of:
  x64os, x32os   the emulators in the checkout's root (build them first with mr.bat / tools/build-host.sh)
  native64       the probe built for this host as x86-64: Intel or AMD hardware, Rosetta 2 on Apple silicon,
                 Prism on Windows on Arm
  native32       the probe built as 32-bit x86 (Windows and Linux only; macOS has no 32-bit x86)
  qemu64, qemu32 qemu-x86_64 / qemu-i386 user mode, if installed

The default NAME says which implementation and host produced the results, e.g. x64os-macos-arm64,
rosetta-macos, intel-macos, prism64. Pass --name to say more (a CPU model or an emulator version).
"""
import datetime
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
BUILD = HERE/'build'
sys.path.insert(0, str(ROOT/'tests'))
import x86_toolchain  # noqa: E402

SYSTEM = platform.system()
EXE = '.exe' if os.name == 'nt' else ''


def host_arch():
    """Returns arm64 or x64 for the physical CPU, even when Python itself runs under Rosetta or Prism."""
    if SYSTEM == 'Darwin':
        r = subprocess.run(['sysctl', '-n', 'hw.optional.arm64'], capture_output=True, text=True)
        return 'arm64' if r.stdout.strip() == '1' else 'x64'
    if os.name == 'nt':
        arch = os.environ.get('PROCESSOR_ARCHITEW6432') or os.environ.get('PROCESSOR_ARCHITECTURE', '')
        return 'arm64' if arch.upper() == 'ARM64' else 'x64'
    return 'arm64' if platform.machine().lower() in ('arm64', 'aarch64') else 'x64'


HOST = {'Darwin': 'macos', 'Windows': 'windows', 'Linux': 'linux'}.get(SYSTEM, SYSTEM.lower()) + '-' + host_arch()


def cpu_vendor():
    """Returns intel, amd or x86 for the CPU that runs x86 code natively."""
    text = os.environ.get('PROCESSOR_IDENTIFIER', '')
    if SYSTEM == 'Linux':
        try:
            text = open('/proc/cpuinfo').read(4000)
        except OSError:
            pass
    return 'intel' if 'GenuineIntel' in text else 'amd' if 'AuthenticAMD' in text else 'x86'


def native_name(bits):
    """Names the result of running the probe directly: hardware, Rosetta 2 or Prism."""
    arch = host_arch()
    if SYSTEM == 'Darwin':
        return 'rosetta-macos' if arch == 'arm64' else 'intel-macos'
    if arch == 'arm64':
        return 'prism%d' % (64 if bits == 64 else 86) if os.name == 'nt' else 'native%d-%s' % (bits, HOST)
    return '%s%d-%s' % (cpu_vendor(), bits, 'windows' if os.name == 'nt' else SYSTEM.lower())


def run(cmd, **kw):
    print('+', ' '.join(map(str, cmd)))
    return subprocess.run([str(c) for c in cmd], **kw)


def build():
    BUILD.mkdir(exist_ok=True)
    src = HERE/'probe.cxx'
    built = []
    # Static Linux ELFs for x64os, x32os and QEMU.
    for bits, extra in ((64, []), (32, ['-msse2'])):
        cxx = x86_toolchain.compiler(bits, 'g++')
        if not cxx.exists():
            print('skipping probe%d.elf: no cross compiler at %s' % (bits, cxx))
            continue
        out = BUILD/('probe%d.elf' % bits)
        if run([cxx, '-O1', '-static', *extra, '-I', HERE, src, '-o', out]).returncode == 0:
            built.append(out)
    # The probe built for this host's own x86 execution: hardware, Rosetta 2 or Prism.
    targets = []
    if SYSTEM == 'Darwin':
        targets.append((64, ['clang++', '-arch', 'x86_64']))
    elif os.name == 'nt':
        clang = shutil.which('clang++') or r'C:\Program Files\LLVM\bin\clang++.exe'
        targets.append((64, [clang, '--target=x86_64-pc-windows-msvc']))
        targets.append((32, [clang, '--target=i686-pc-windows-msvc', '-msse2']))
    elif host_arch() == 'x64':
        targets.append((64, ['g++', '-static']))
        targets.append((32, ['g++', '-static', '-m32', '-msse2']))
    for bits, cc in targets:
        out = BUILD/('probe_native%d%s' % (bits, EXE))
        if run([*cc, '-O1', '-I', HERE, src, '-o', out]).returncode == 0:
            built.append(out)
            # On x86 Linux the static native probe is also the ELF that x64os and x32os run.
            elf = BUILD/('probe%d.elf' % bits)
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
        elf = BUILD/('probe%d.elf' % bits)
        exe = ROOT/(emu + EXE)
        if elf.exists() and exe.exists():
            found[emu] = ([exe, elf], '%s-%s' % (emu, HOST))
        qemu = shutil.which('qemu-x86_64' if bits == 64 else 'qemu-i386')
        if elf.exists() and qemu:
            found['qemu%d' % bits] = ([qemu, elf], 'qemu%d' % bits)
        native = BUILD/('probe_native%d%s' % (bits, EXE))
        if native.exists():
            found['native%d' % bits] = ([native], native_name(bits))
    return found


def describe(impl, cmd):
    lines = ['# host: %s (%s %s)' % (HOST, platform.platform(), platform.processor() or platform.machine()),
             '# date: %s' % datetime.date.today().isoformat(), '# command: %s' % ' '.join(map(str, cmd))]
    if impl.startswith('qemu'):
        r = subprocess.run([str(cmd[0]), '--version'], capture_output=True, text=True)
        lines.append('# version: %s' % r.stdout.splitlines()[0] if r.stdout else '')
    if impl in ('x64os', 'x32os'):
        r = subprocess.run(['git', '-C', str(ROOT), 'log', '-1', '--format=%h %s'], capture_output=True, text=True)
        dirty = subprocess.run(['git', '-C', str(ROOT), 'status', '--porcelain', '--', '*.cxx', '*.hxx', '*.h'],
                               capture_output=True, text=True).stdout.strip()
        lines.append('# x64os commit: %s%s' % (r.stdout.strip(), ' (with local changes)' if dirty else ''))
    if SYSTEM == 'Darwin':
        r = subprocess.run(['sysctl', '-n', 'machdep.cpu.brand_string'], capture_output=True, text=True)
        lines.append('# cpu: %s' % r.stdout.strip())
    return '\n'.join(lines) + '\n'


def run_impl(impl, name):
    found = commands()
    if impl not in found:
        sys.exit('%s is not available on this host; run "run.py build" first, or see "run.py list"' % impl)
    cmd, default = found[impl]
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True)
    lines = [l for l in r.stdout.splitlines() if l.split(None, 1)[:1] and l.split(None, 1)[0].isdigit()]
    expected = sum(1 for _ in open(HERE/'expected.txt'))
    if len(lines) != expected:
        print(r.stderr[-2000:])
        sys.exit('%s printed %d results; expected %d (exit code %d)' % (impl, len(lines), expected, r.returncode))
    out = HERE/'results'/((name or default) + '.txt')
    out.parent.mkdir(exist_ok=True)
    with open(out, 'w', newline='\n') as f:
        f.write(describe(impl, cmd))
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
