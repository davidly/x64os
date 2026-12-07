#!/bin/bash
set -euo pipefail
# Builds the x86-64 (64) or x86-i686 (32) cross toolchain on a Linux host whose
# CPU can't run the x86_64-hosted Bootlin SDK (e.g. arm64 Linux such as a
# Raspberry Pi). Output is static x86 Linux/glibc, matching the macOS builds:
# GCC 14.3.0 and binutils 2.43.1 built from source, with target headers and
# libraries from Bootlin's x86-64 or x86-i686 glibc stable-2025.08-1 SDK.
# Usage: build-linux-x86-toolchain.sh 64|32 [work-dir] [install-prefix]
# Requires: build-essential curl libgmp-dev libmpfr-dev libmpc-dev libisl-dev
# zlib1g-dev flex bison. With 8 GB of RAM, use JOBS=2.
if [ "$(uname -s)" != Linux ]; then
    echo "This script requires Linux; use build-macos-x86-*-toolchain.sh on macOS." >&2
    exit 1
fi
case "${1:-}" in
    64) target=x86_64-buildroot-linux-gnu; sdk=x86-64; arch=x86-64
        checksum=760acd5c3159448b618e237b61935335baada74fe0cdc0d7611826cb49b41c8c ;;
    32) target=i686-buildroot-linux-gnu; sdk=x86-i686; arch=i686
        checksum=f9b365d7fd8f8860dfb1845ff731013550f071ca4a8de0e5074abc995296b26c ;;
    *) echo "Usage: $0 64|32 [work-dir] [install-prefix]" >&2; exit 2 ;;
esac
# GCC's build makes wrapper programs such as "as" in its build directory, so a
# "." or empty PATH entry would make the host compiler run the cross tools.
PATH=$(printf '%s' "$PATH" | tr ':' '\n' | grep -v -x -e '' -e '\.' | paste -sd:)
repo="$(cd -- "$(dirname -- "$0")/.." && pwd)"
work=${2:-${TMPDIR:-/tmp}/x64os-linux-build}
mkdir -p "$work"
work="$(cd "$work" && pwd)"
prefix=${3:-$repo/toolchains/$target-linux}
mkdir -p "$prefix"
prefix="$(cd "$prefix" && pwd)"
linux=$work/$sdk--glibc--stable-2025.08-1
jobs=${JOBS:-$(nproc)}
cd "$work"
fetch() {
    local file=$1 url=$2 checksum=$3
    if [ ! -f "$file" ]; then
        curl -fL --retry 3 "$url" -o "$file.part"
        mv "$file.part" "$file"
    fi
    printf '%s  %s\n' "$checksum" "$file" | sha256sum -c -
}
fetch $sdk-toolchain.tar.xz \
    https://toolchains.bootlin.com/downloads/releases/toolchains/$sdk/tarballs/$sdk--glibc--stable-2025.08-1.tar.xz \
    $checksum
fetch gcc-14.3.0.tar.xz https://ftp.gnu.org/gnu/gcc/gcc-14.3.0/gcc-14.3.0.tar.xz \
    e0dc77297625631ac8e50fa92fffefe899a4eb702592da5c32ef04e2293aca3a
fetch binutils-2.43.1.tar.xz https://ftp.gnu.org/gnu/binutils/binutils-2.43.1.tar.xz \
    13f74202a3c4c51118b797a39ea4200d3f6cfbe224da6d1d95bb938480132dfd
[ -d "$linux" ] || tar -xf $sdk-toolchain.tar.xz
[ -d gcc-14.3.0 ] || tar -xf gcc-14.3.0.tar.xz
[ -d binutils-2.43.1 ] || tar -xf binutils-2.43.1.tar.xz
mkdir -p "$prefix/$target" binutils-build-$sdk gcc-build-$sdk
# Reuse target libraries and headers, never the SDK's x86_64 host executables.
cp -a "$linux/$target/sysroot" "$prefix/$target/"
cp -a "$linux/$target/lib" "$prefix/$target/"
cp -a "$linux/$target/include" "$prefix/$target/"
cd "$work/binutils-build-$sdk"
if [ ! -f Makefile ]; then
 "$work/binutils-2.43.1/configure" --target="$target" --prefix="$prefix" --with-sysroot="$prefix/$target/sysroot" --with-system-zlib --disable-nls --disable-werror --disable-gdb --disable-sim --disable-gprofng --disable-plugins
fi
make MAKEINFO=true -j"$jobs" all-binutils all-gas all-ld
make MAKEINFO=true install-binutils install-gas install-ld
export PATH="$prefix/bin:$PATH"
cd "$work/gcc-build-$sdk"
if [ ! -f Makefile ]; then
 "$work/gcc-14.3.0/configure" --target="$target" --prefix="$prefix" --with-sysroot="$prefix/$target/sysroot" --disable-werror --with-system-zlib --with-arch=$arch --with-tune=generic --enable-languages=c,c++,fortran --enable-__cxa_atexit --enable-threads=posix --enable-tls --with-gnu-as --with-gnu-ld --disable-multilib --disable-nls --disable-libssp --disable-libquadmath --disable-libquadmath-support --disable-decimal-float --without-zstd --disable-plugin --disable-lto
fi
# Bootlin's x86 SDKs ship no Fortran runtime, so build the static libgfortran here.
make MAKEINFO=true -j"$jobs" all-gcc all-target-libgfortran
make MAKEINFO=true install-gcc install-target-libgfortran
mkdir -p "$prefix/lib/gcc/$target/14.3.0"
cp -a "$linux/lib/gcc/$target/14.3.0/"*.o "$linux/lib/gcc/$target/14.3.0/"*.a "$prefix/lib/gcc/$target/14.3.0/"
# Debug info in the host executables only takes space (about 1 GB).
find "$prefix/bin" "$prefix/libexec" -type f -perm -u+x -exec sh -c \
    'file "$1" | grep -q "ELF.*not stripped" && strip --strip-unneeded "$1"' _ {} \;
printf 'Installed Linux %s C/C++/Fortran toolchain: %s\n' "$sdk" "$prefix"
