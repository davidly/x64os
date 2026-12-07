#!/usr/bin/env python3
"""Build Linux Free Pascal tests with native cross-compilers (Python 3.7+)."""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bits', choices=['32', '64'], default='64')
    parser.add_argument('--app', help='Build one program')
    parser.add_argument('--opt', choices=['1', '2', '3'], help='Build one optimization level')
    parser.add_argument('-j', '--jobs', type=int, default=int(os.environ.get('BUILD_JOBS', '4')))
    args = parser.parse_args()
    if args.jobs < 1: parser.error('jobs must be positive')
    name, cpu, stem = ('x64os', 'x86_64', 'ppcrossx64') if args.bits == '64' else ('x32os', 'i386', 'ppcross386')
    prefix = Path(os.environ.get('FPC_TOOLCHAIN', str(ROOT / 'toolchains/fpc-linux'))).expanduser().resolve()
    exe = '.exe' if os.name == 'nt' else ''
    candidates = sorted(prefix.glob('lib/fpc/*/' + stem + exe))
    if os.name == 'nt' and not candidates:
        filename = 'ppcrossx64.exe' if args.bits == '64' else 'ppc386.exe'
        installed = ROOT / 'toolchains/fpc-windows/bin/i386-win32' / filename
        if installed.is_file(): candidates.append(installed)
    compiler = os.environ.get('FPC' + args.bits) or (str(candidates[-1]) if candidates else shutil.which(stem + exe))
    if not compiler and os.name != 'nt' and os.uname().sysname == 'Linux': compiler = shutil.which('fpc')
    if not compiler:
        parser.exit(77, 'Missing Linux Pascal cross-compiler; run tools/install-linux-pascal-toolchain.sh (Linux) or tools/build-macos-pascal-toolchain.sh (macOS), or set FPC' + args.bits + '.\n')
    compiler = str(Path(compiler).expanduser().resolve())
    profile = json.loads((ROOT / 'test_suites.json').read_text())['profiles'][name]
    suite = next(s for s in profile['suites'] if s['id'] == 'pascal')
    apps = [app for s in suite['segments'] for app in s['apps'].split()]
    if args.app:
        if not (ROOT / 'pascal_tests' / (args.app + '.pas')).is_file(): parser.error('Missing Pascal source: ' + args.app)
        apps = [args.app]
    target = 'x86_64-buildroot-linux-gnu' if args.bits == '64' else 'i686-buildroot-linux-gnu'
    if os.name == 'nt':
        folder = target + '-windows-x64'
    elif os.uname().sysname == 'Darwin':
        folder = 'x86-64-gcc-14.3.0-macos' if args.bits == '64' else 'x86-i686-gcc-14.3.0-macos'
    else:
        folder = target + '-linux'
    tc = Path(os.environ.get(('X64OS' if args.bits == '64' else 'X32OS') + '_TOOLCHAIN', str(ROOT / 'toolchains' / folder)))
    version = subprocess.check_output([compiler, '-iV'], universal_newlines=True).strip()
    units = prefix / 'lib/fpc' / version / 'units' / (cpu + '-linux')
    flags = ['-Tlinux']
    if Path(compiler).name.lower() in ('fpc', 'fpc.exe'): flags += ['-P' + cpu]
    if units.is_dir(): flags += ['-n', '-Fu' + str(units / '*')]
    if (tc / 'bin').is_dir(): flags += ['-FD' + str(tc / 'bin'), '-XP' + target + '-', '-XR' + str(tc / target / 'sysroot')]
    def build(item):
        app, opt = item
        dest = ROOT / 'pascal_tests' / (('bin' if args.bits == '64' else 'x32bin') + opt)
        dest.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='fpc-test-') as temp:
            command = [compiler, *flags, '-g', '-O' + opt, '-k-static', '-FU' + temp, '-o' + str(dest / app), str(ROOT / 'pascal_tests' / (app + '.pas'))]
            result = subprocess.run(command, cwd=temp, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
            if result.returncode: raise RuntimeError(app + ' -O' + opt + ':\n' + result.stdout)
        print(cpu + ' ' + app + ' -O' + opt, flush=True)
    work = [(app, opt) for app in apps for opt in ([args.opt] if args.opt else ['1', '2', '3'])]
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool: list(pool.map(build, work))
    print('Built %d Pascal tests for %s' % (len(work), name))
    return 0

if __name__ == '__main__': raise SystemExit(main())
