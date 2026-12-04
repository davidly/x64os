#!/bin/bash
# Build Intel-hosted macOS Free Pascal cross-compilers for Linux x86-64/i386.
set -euo pipefail
root="$(cd -- "$(dirname -- "$0")/.." && pwd)"
[ "$(uname -s)" = Darwin ] || { echo 'This builder requires macOS.' >&2; exit 2; }
makecmd="${MAKE:-$(command -v gmake || command -v make)}"
build="${1:-${TMPDIR:-/tmp}/x64os-fpc-cross}"
mkdir -p "$build"
build="$(cd "$build" && pwd)"
prefix="${FPC_TOOLCHAIN:-$root/toolchains/fpc-linux}"
mkdir -p "$prefix"
prefix="$(cd "$prefix" && pwd)"
jobs="${BUILD_JOBS:-4}"
sdk="$(xcrun --show-sdk-path)"
fetch() {
    local url=$1 file=$2 expected=$3 actual
    if [ ! -f "$file" ]; then curl -fL --retry 3 "$url" -o "$file"; fi
    actual="$(shasum -a 256 "$file")"
    [ "${actual%% *}" = "$expected" ] || { echo "Checksum mismatch: $file" >&2; exit 1; }
}
# ARM64-hosted FPC cannot emit the x86 Extended constants needed by these RTLs.
# Use the official Intel macOS compiler; Apple Silicon requires Rosetta 2.
bootstrap="${BOOTSTRAP_FPC:-$root/toolchains/fpc-macos-x86_64/lib/fpc/3.2.2/ppcx64}"
if [ ! -x "$bootstrap" ]; then
    fetch https://downloads.freepascal.org/fpc/dist/3.2.2/x86_64-darwin/fpc-3.2.2.x86_64-darwin.tar \
        "$build/fpc-macos.tar" b3220cf4cda9a69ff804a61365a1d8cde255520c262ff8e1c02f5c22e6d1b09c
    mkdir -p "$build/macos" "$build/bootstrap" "$root/toolchains/fpc-macos-x86_64"
    tar -xf "$build/fpc-macos.tar" -C "$build/macos"
    tar -xf "$build/macos/fpc-3.2.2.x86_64-darwin/binary.x86_64-darwin.tar" -C "$build/bootstrap" base.x86_64-darwin.tar.gz
    tar -xf "$build/bootstrap/base.x86_64-darwin.tar.gz" -C "$root/toolchains/fpc-macos-x86_64"
fi
if ! "$bootstrap" -iSP >/dev/null 2>&1; then
    echo 'The Intel macOS bootstrap cannot run. On Apple Silicon, install Rosetta 2 first.' >&2; exit 77
fi
[ "$("$bootstrap" -iSP)" = x86_64 ] || { echo 'BOOTSTRAP_FPC must be an Intel macOS compiler for x86 Extended support.' >&2; exit 2; }
fetch https://downloads.freepascal.org/fpc/dist/3.2.2/source/fpc-3.2.2.source.tar.gz \
    "$build/fpc-source.tar.gz" d542e349de246843d4f164829953d1f5b864126c5b62fd17c9b45b33e23d2f44
if [ ! -f "$build/fpc-3.2.2/Makefile" ]; then tar -xf "$build/fpc-source.tar.gz" -C "$build"; fi
source_dir="$build/fpc-3.2.2"
for bits in 64 32; do
    if [ "$bits" = 64 ]; then
        cpu=x86_64; target=x86_64-buildroot-linux-gnu
        tc="${X64OS_TOOLCHAIN:-$root/toolchains/x86-64-gcc-14.3.0-macos}"
    else
        cpu=i386; target=i686-buildroot-linux-gnu
        tc="${X32OS_TOOLCHAIN:-$root/toolchains/x86-i686-gcc-14.3.0-macos}"
    fi
    [ -x "$tc/bin/$target-as" ] || { echo "Missing cross-binutils: $tc; see README.md." >&2; exit 77; }
    echo "Building Linux/$cpu compiler and RTL (log: $cpu.log)"
    if ! "$makecmd" -C "$source_dir" buildbase installbase CROSSINSTALL=1 NOWPOCYCLE=1 FPC="$bootstrap" \
        CPU_TARGET="$cpu" OS_TARGET=linux CROSSBINDIR="$tc/bin" BINUTILSPREFIX="$target-" INSTALL_PREFIX="$prefix" \
        "OPT=-O2 -XR$sdk" "CROSSOPT=-XR$tc/$target/sysroot" -j"$jobs" > "$build/$cpu.log" 2>&1; then
        tail -50 "$build/$cpu.log"; exit 1
    fi
done
printf '%s\n' 'FPC 3.2.2 official source and Intel macOS bootstrap' > "$prefix/source-version.txt"
echo "Installed Linux Pascal cross-compilers in $prefix"
