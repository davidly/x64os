#!/bin/bash
# Source from C test build scripts; no PATH changes are needed.
_test_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
if [ "${1:-64}" = 32 ]; then
    target=i686-buildroot-linux-gnu
    compiler_target="$target"
    toolchain="${X32OS_TOOLCHAIN:-$_test_root/toolchains/x86-i686-gcc-14.3.0-macos}"
    if [ "$(uname -s)" != Darwin ]; then toolchain="${X32OS_TOOLCHAIN:-$_test_root/toolchains/$target-linux}"; fi
else
    target=x86_64-buildroot-linux-gnu
    compiler_target="$target"
    toolchain="${X64OS_TOOLCHAIN:-$_test_root/toolchains/x86-64-gcc-14.3.0-macos}"
    if [ "$(uname -s)" != Darwin ]; then toolchain="${X64OS_TOOLCHAIN:-$_test_root/toolchains/$target-linux}"; fi
fi
gcc="$toolchain/bin/$target-gcc"
cxx="$toolchain/bin/$target-g++"
objdump="$toolchain/bin/$target-objdump"
clangxx="${CLANGXX:-/opt/homebrew/opt/llvm/bin/clang++}"
