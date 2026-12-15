#!/bin/bash
set -euo pipefail
script_dir="$(cd -- "$(dirname -- "$0")" && pwd)"
cd "$script_dir"
bits=${1:-64}
case "$bits" in 32|64) ;; *) echo "Expected 32 or 64" >&2; exit 2;; esac
shift || true
source "$script_dir/../tools/test-toolchain.sh" "$bits"
prefix=""
[ "$bits" = 64 ] || prefix=x32
for compiler in "$cxx" "$clangxx"; do
    [ -x "$compiler" ] || { echo "Missing compiler: $compiler" >&2; exit 1; }
done
if [ "$#" -gt 0 ]; then
    apps=("$1")
    shift
else
    apps=(tcmp t e printint sieve simple tmuldiv tpi ts tarray tbits trw trw2 tmmap tstr tdir fileops ttime tm glob tap tsimplef tphi tf ttt td terrno t_setjmp tex tprintf pis mm tao ttypes nantst sleeptm tatomic lenum tregex trename nqueens ff an ba fopentst fact triangle mm_old hidave targs tgets tscas tpopcnt na termiosf mandle wumpus taux tx87sqrt tfo tld tunwind tsse2 tx87ops)
fi
opts=("${1:-all}")
if [ "${opts[0]}" = all ]; then opts=(0 1 2 3 fast); fi
build_one() {
    local app=$1 opt=$2
    local -a common gnu_flags clang_flags
    case "$opt" in 0|1|2|3|fast) ;; *) echo "Invalid optimization: $opt" >&2; exit 2;; esac
    common=(-O"$opt" -static -fsigned-char -Wno-format -Wno-format-security
            -ffunction-sections -fdata-sections -Wl,--gc-sections -std=c++14)
    # This test depends on IEEE NaN, infinity, and signed-zero behavior.
    if [ "$app" = nantst ] && [ "$opt" = fast ]; then common+=(-fno-fast-math); fi
    gnu_flags=(-mpopcnt -fcf-protection=none -U_FORTIFY_SOURCE)
    clang_flags=(-mpopcnt -fcf-protection=none -U_FORTIFY_SOURCE)
    if [ "$bits" = 32 ]; then
        gnu_flags+=(-msse2 -mfpmath=sse)
        if [ "$app" = tsse2 ]; then
            clang_flags+=(-msse2)
        elif [ "$app" != tatomic ]; then
            clang_flags+=(-march=i386)
        fi
    fi
    mkdir -p "${prefix}bin$opt" "${prefix}clangbin$opt"
    echo "$app -O$opt (GCC and Clang)"
    "$cxx" -x c++ "${common[@]}" "${gnu_flags[@]}" "$app.c" -o "${prefix}bin$opt/$app" -lm -pthread
    "$clangxx" --target="$compiler_target" --sysroot="$toolchain/$target/sysroot" \
        --gcc-toolchain="$toolchain" --ld-path="$toolchain/bin/$target-ld" \
        -x c++ "${common[@]}" "${clang_flags[@]}" -Wno-implicit-const-int-float-conversion \
        "$app.c" -o "${prefix}clangbin$opt/$app" -lm -pthread
}
for app in "${apps[@]}"; do
    [ -f "$app.c" ] || { echo "Missing source: $app.c" >&2; exit 1; }
    pids=()
    for opt in "${opts[@]}"; do
        build_one "$app" "$opt" &
        pids+=("$!")
    done
    status=0
    for pid in "${pids[@]}"; do wait "$pid" || status=1; done
    [ "$status" -eq 0 ] || exit "$status"
done
# Build hand-written instruction tests on a complete suite build.
if [ "${#apps[@]}" -gt 1 ]; then
    if [ "$bits" = 64 ]; then
        asm_apps=(sieve_x64 e_x64 tttu_x64 xlat64 incdec64 pushpop64 string64 jmpcall64 sse2_64 muldiv64 tfildstp bt_bts64 rotate64 bcd64 lzcnt64 movrs zext64 xchg64)
    else
        asm_apps=(sieve_x32 e_x32 tttu_x32 aaxlat32 aaaaas pushpop32 jmpcall32 x87tst32 rotate32)
    fi
    for app in "${asm_apps[@]}"; do
        "$gcc" "$app.s" -o "$app.elf" -static -nostdlib
        # Assembly listings (.txt) are off by default; set BUILD_LISTINGS=1 to write them.
        if [ "${BUILD_LISTINGS:-0}" = 1 ]; then "$objdump" -d "$app.elf" > "$app.txt"; fi
    done
fi
