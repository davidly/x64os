"""Locates the x86 Linux cross-compilers and the emulators for the tests on Linux, macOS, and Windows hosts."""
import os
from pathlib import Path
import platform

ROOT = Path(__file__).resolve().parents[1]
EXE = '.exe' if os.name == 'nt' else ''


def target(mode):
    return ('i686' if mode == 32 else 'x86_64') + '-buildroot-linux-gnu'


def emulator_name(mode):
    return 'x32os' if mode == 32 else 'x64os'


def compiler(mode, tool):
    """Returns the path of the cross tool ('gcc' or 'g++'). X32OS_TOOLCHAIN or X64OS_TOOLCHAIN overrides the prefix."""
    if platform.system() == 'Darwin':
        folder = ('x86-i686' if mode == 32 else 'x86-64') + '-gcc-14.3.0-macos'
    elif os.name == 'nt':
        folder = target(mode) + '-windows-x64'
    else:
        folder = target(mode) + '-linux'
    prefix = Path(os.environ.get(emulator_name(mode).upper() + '_TOOLCHAIN', str(ROOT/'toolchains'/folder)))
    return prefix/'bin'/(target(mode) + '-' + tool + EXE)


def emulator(mode):
    """Returns the path of the x32os or x64os binary in the checkout."""
    return ROOT/(emulator_name(mode) + EXE)
