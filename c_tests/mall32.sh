#!/bin/bash
# macOS builds static Linux tests with the native-hosted cross toolchains.
if [ "$(uname -s)" = Darwin ]; then
    exec bash "$(dirname -- "$0")/build-macos.sh" 32
fi

apps=(tcmp t e printint sieve simple tmuldiv tpi ts tarray tbits trw trw2 tmmap tstr \
      tdir fileops ttime tm glob tap tsimplef tphi tf ttt td terrno t_setjmp tex \
      tprintf pis mm tao ttypes nantst sleeptm tatomic lenum tregex trename \
      nqueens ff an ba fopentst fact triangle mm_old hidave targs tgets tscas tpopcnt
      na termiosf mandle wumpus taux)

for arg in ${apps[@]}
do
    echo $arg
    for optflag in 0 1 2 3 fast;
    do
        mkdir x32bin"$optflag" 2>/dev/null
        mkdir x32clangbin"$optflag" 2>/dev/null
        mkdir /mnt/c/users/david/onedrive/x64os/c_tests/x32bin"$optflag" 2>/dev/null
        mkdir /mnt/c/users/david/onedrive/x64os/c_tests/x32clangbin"$optflag" 2>/dev/null

        # have clang generate code that uses the i386 + x87 and g++ generate code that uses P6 + sse2 to get more test coverage. tatomic needs P6 atomic operations
        if [ "$arg" == "tatomic" ]; then
            _clangbuild="clang-18 -m32 -x c++ "$arg".c -o x32clangbin"$optflag"/"$arg" -O"$optflag" \
                         -ffunction-sections -fdata-sections -static -mpopcnt \
                         -Wno-implicit-const-int-float-conversion -fsigned-char -Wno-format \
                         -Wno-format-security -std=c++14 -lm -lstdc++  -Wl,--gc-sections"
        else
            _clangbuild="clang-18 -m32 -march=i386 -x c++ "$arg".c -o x32clangbin"$optflag"/"$arg" \
                         -O"$optflag" -ffunction-sections -fdata-sections -static -mpopcnt \
                         -Wno-implicit-const-int-float-conversion -fsigned-char -Wno-format \
                         -Wno-format-security -std=c++14 -lm -lstdc++ -Wl,--gc-sections"
        fi
        _gnubuild="g++ "$arg".c -m32 -msse2 -mfpmath=sse -o x32bin"$optflag"/"$arg" -O"$optflag" \
                   -ffunction-sections -fdata-sections -static -mpopcnt -fsigned-char -Wno-format \
                   -Wno-format-security -Wl,--gc-sections"

        # NaN, infinity, and signed-zero checks require IEEE semantics.
        if [ "$arg" = nantst ] && [ "$optflag" = fast ]; then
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
done

for arg in sieve_x32 e_x32 tttu_x32 aaxlat32 aaaaas pushpop32 jmpcall32 x87tst32 rotate32
do
    echo $arg
    ma32.sh $arg
done

echo "Waiting for compilation to complete..."
wait

if false; then
    echo "Generating assembly listings..."
    for arg in ${apps[@]}
    do
        for optflag in 0 1 2 3 fast;
        do
            objdump -d x32bin"$optflag"/"$arg" > x32bin"$optflag"/"$arg".txt &
            objdump -d x32clangbin"$optflag"/"$arg" > x32clangbin"$optflag"/"$arg".txt &
        done
    done
    echo "Waiting for assembly listings to complete..."
    wait
fi

