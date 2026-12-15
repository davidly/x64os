#!/bin/bash
# macOS builds static Linux tests with the native-hosted cross toolchains.
if [ "$(uname -s)" = Darwin ]; then
    exec bash "$(dirname -- "$0")/build-macos.sh" 32 "$@"
fi
#set -x

if [ "$1" == "" ]; then
    echo "Usage: m.sh <sourcefile>"
    exit 1
fi

if ! test -f "$1.c"; then
    echo "File $1.c not found!"
    exit 1
fi

if [ "$2" == "" ]; then
    optlevel="3"
else
    optlevel="$2"
fi

for optflag in 0 1 2 3 fast;
do
    mkdir x32bin"$optflag" 2>/dev/null
    mkdir x32clangbin"$optflag" 2>/dev/null

    # have clang generate code that uses the i386 + x87 and g++ generate code that uses P6 + sse2 to get more test coverage
        if [ "$1" == "tatomic" ] || [ "$1" == "tsse2" ]; then
            _clangbuild="clang-18 -m32 -x c++ "$1".c -o x32clangbin"$optflag"/"$1" -O"$optflag"  -ffunction-sections -fdata-sections -static -mpopcnt -Wno-implicit-const-int-float-conversion -fsigned-char -Wno-format -Wno-format-security -std=c++14 -lm -lstdc++ -Wl,--gc-sections"
        else
            _clangbuild="clang-18 -m32 -march=i386 -x c++ "$1".c -o x32clangbin"$optflag"/"$1" -O"$optflag" -ffunction-sections -fdata-sections -static -mpopcnt -Wno-implicit-const-int-float-conversion -fsigned-char -Wno-format -Wno-format-security -std=c++14 -lm -lstdc++ -Wl,--gc-sections"
        fi
    if [ "$1" = tsse2 ]; then _clangbuild="$_clangbuild -msse2"; fi
    _gnubuild="g++ "$1".c -m32 -mpopcnt -msse2 -mfpmath=sse -U_FORTIFY_SOURCE -o x32bin"$optflag"/"$1" -O"$optflag" -ffunction-sections -fdata-sections -static -fsigned-char -Wno-format -Wno-format-security -Wl,--gc-sections"

    # NaN, infinity, and signed-zero checks require IEEE semantics.
    if [ "$1" = nantst ] && [ "$optflag" = fast ]; then
        _clangbuild="$_clangbuild -fno-fast-math"
        _gnubuild="$_gnubuild -fno-fast-math"
    fi

    if [ "$optflag" != "fast" ]; then
        $_clangbuild &
        $_gnubuild &
    else    
        $_clangbuild
        $_gnubuild
    fi
done

echo "Waiting for compilation to complete..."
wait

# Assembly listings (.txt) are off by default; set BUILD_LISTINGS=1 to write them.
if [ "${BUILD_LISTINGS:-0}" = 1 ]; then
    for optflag in 0 1 2 3 fast;
    do
        objdump -d x32bin"$optflag"/"$1" > x32bin"$optflag"/"$1".txt &
        objdump -d x32clangbin"$optflag"/"$1" > x32clangbin"$optflag"/"$1".txt &
    done

    echo "Waiting for assembly listings to complete..."
    wait
fi
