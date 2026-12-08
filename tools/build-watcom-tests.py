#!/usr/bin/env python3
"""Build Linux/i386 tests with native Open Watcom tools (Python 3.7+)."""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', help='Build one program')
    parser.add_argument('-j', '--jobs', type=int, default=int(os.environ.get('BUILD_JOBS', '4')))
    args = parser.parse_args()
    if args.jobs < 1: parser.error('jobs must be positive')
    darwin = platform.system() == 'Darwin'
    arm = platform.machine().lower() in ('arm64', 'aarch64')
    default_prefix = ROOT / ('toolchains/openwatcom-macos' if darwin else 'watcom_linux')
    arm64_prefix = ROOT / 'toolchains/openwatcom-linux-arm64'
    if platform.system() == 'Linux' and arm and (arm64_prefix / 'arml64/wcl386').is_file():
        default_prefix = arm64_prefix
    prefix = Path(os.environ.get('WATCOM', str(default_prefix))).expanduser().resolve()
    host = ('armo64' if arm else 'bino64') if darwin else ('binnt64' if os.name == 'nt' else ('arml64' if arm else 'binl64'))
    suffix = '.exe' if os.name == 'nt' else ''
    compiler = prefix / host / ('wcl386' + suffix)
    if not compiler.is_file():
        parser.exit(77, 'Missing Open Watcom compiler: ' + str(compiler) + '; run tools/install-linux-watcom.sh (Linux) or tools/install-macos-watcom.sh (macOS), or set WATCOM.\n')
    env = dict(os.environ, WATCOM=str(prefix), EDPATH=str(prefix / 'eddat'), INCLUDE=os.pathsep.join(str(prefix / p) for p in ['lh', 'h']))
    env['PATH'] = os.pathsep.join([str(prefix / host), str(prefix / 'binw'), env.get('PATH', '')])
    profile = json.loads((ROOT / 'test_suites.json').read_text())['profiles']['x32os']
    suite = next(s for s in profile['suites'] if s['id'] == 'watcom')
    apps = [s['apps'] if s['kind'] == 'matrix' else s['name'].split('/')[-1] for s in suite['segments']]
    if args.app:
        if not (ROOT / 'c_tests' / (args.app + '.c')).is_file(): parser.error('Missing C test source: ' + args.app)
        apps = [args.app]
    dest = ROOT / 'ow/bin'; dest.mkdir(exist_ok=True)
    logs = ROOT / 'ow/build-logs'; logs.mkdir(exist_ok=True)
    def build(app):
        with tempfile.TemporaryDirectory(prefix='watcom-test-') as temp:
            command = [str(compiler), '-q', '-oh', '-oi', '-ol+', '-ei', '-ot', '-ombr', '-fp3', '-3r', '-cc++', '-xs', '-xr', str(ROOT / 'c_tests' / (app + '.c')), '-bcl=LINUX', '-k8192', '-fe=' + str(dest / (app + '.elf')), '-DWATCOM', '-DNDEBUG']
            result = subprocess.run(command, cwd=temp, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
            (logs / (app + '.log')).write_text(result.stdout)
            if result.returncode: raise RuntimeError(app + ':\n' + result.stdout)
        print('watcom ' + app, flush=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool: list(pool.map(build, apps))
    print('Built %d Open Watcom tests for x32os' % len(apps))
    return 0

if __name__ == '__main__': raise SystemExit(main())
