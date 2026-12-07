#!/bin/bash
# Install Linux x86-64/i386 Free Pascal 3.2.2 compilers for the Pascal tests.
# ARM64-hosted FPC cannot emit the x86 Extended constants these RTLs need, so
# the official x86 Linux compilers are used. On non-x86 hosts they run under
# qemu-user. Debian/Ubuntu cross-binutils assemble and link on every host:
#   sudo apt-get install binutils-x86-64-linux-gnu binutils-i686-linux-gnu
#   sudo apt-get install --no-install-recommends qemu-user    # non-x86 hosts
set -euo pipefail
root="$(cd -- "$(dirname -- "$0")/.." && pwd)"
[ "$(uname -s)" = Linux ] || { echo 'This installer requires Linux.' >&2; exit 2; }
prefix="${FPC_TOOLCHAIN:-$root/toolchains/fpc-linux}"
lib="$prefix/lib/fpc/3.2.2"
case "$(uname -m)" in x86_64|i?86) native=1;; *) native=0;; esac
missing=()
for tool in x86_64-linux-gnu-as x86_64-linux-gnu-ld i686-linux-gnu-as i686-linux-gnu-ld; do
    command -v "$tool" >/dev/null || missing+=("$tool")
done
if [ "$native" = 0 ]; then
    for tool in qemu-x86_64 qemu-i386; do command -v "$tool" >/dev/null || missing+=("$tool"); done
fi
if [ "${#missing[@]}" -ne 0 ]; then
    echo "Missing: ${missing[*]}; see the apt-get commands at the top of $0." >&2; exit 77
fi
if [ ! -x "$lib/ppcx64" ] || [ ! -x "$lib/ppc386" ]; then
    build="$(mktemp -d "${TMPDIR:-/tmp}/x64os-fpc.XXXXXX")"
    trap 'rm -rf "$build"' EXIT
    mkdir -p "$prefix"
    for cpu in x86_64 i386; do
        if [ "$cpu" = x86_64 ]; then sum=5adac308a5534b6a76446d8311fc340747cbb7edeaacfe6b651493ff3fe31e83
        else sum=f62980ac0b2861221f79fdbff67836aa6912a4256d4192cfa4dfa0ac5b419958; fi
        tarball="$build/fpc-$cpu.tar"
        curl -fL --retry 3 "https://downloads.freepascal.org/fpc/dist/3.2.2/$cpu-linux/fpc-3.2.2.$cpu-linux.tar" -o "$tarball"
        actual="$(sha256sum "$tarball")"
        [ "${actual%% *}" = "$sum" ] || { echo "Checksum mismatch: $tarball" >&2; exit 1; }
        mkdir -p "$build/$cpu" "$build/$cpu-units"
        tar -xf "$tarball" -C "$build/$cpu"
        tar -xf "$build/$cpu"/fpc-3.2.2.$cpu-linux/binary.$cpu-linux.tar -C "$build/$cpu-units"
        for units in "$build/$cpu-units"/*.tar.gz; do tar -xzf "$units" -C "$prefix"; done
    done
fi
# tools/build-pascal-tests.py looks for these cross-compiler names.
wrapper() {
    local name=$1 compiler=$2 emulator=$3 binutils=$4 run=''
    [ "$native" = 1 ] || run="$emulator "
    cat > "$lib/$name" <<EOF
#!/bin/sh
# Official FPC 3.2.2 $compiler with Linux cross-binutils; written by $(basename "$0").
d=\$(dirname "\$(readlink -f "\$0")")
exec $run"\$d/$compiler" -FD"$(dirname "$(command -v "$binutils-ld")")" -XP$binutils- "\$@"
EOF
    chmod +x "$lib/$name"
}
wrapper ppcrossx64 ppcx64 qemu-x86_64 x86_64-linux-gnu
wrapper ppcross386 ppc386 qemu-i386 i686-linux-gnu
"$lib/ppcrossx64" -iV >/dev/null && "$lib/ppcross386" -iV >/dev/null
printf '%s\n' 'FPC 3.2.2 official x86_64-linux and i386-linux binaries' > "$prefix/source-version.txt"
echo "Installed Linux Pascal compilers in $prefix"
