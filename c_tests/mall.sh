#!/bin/bash
# macOS builds static Linux tests with the native-hosted cross toolchains.
if [ "$(uname -s)" = Darwin ]; then
    exec bash "$(dirname -- "$0")/build-macos.sh" 64
fi

apps=(tcmp t e printint sieve simple tmuldiv tpi ts tarray tbits trw trw2 tmmap tstr \
      tdir fileops ttime tm glob tap tsimplef tphi tf ttt td terrno t_setjmp tex \
      tprintf pis mm tao ttypes nantst sleeptm tatomic lenum tregex trename \
      nqueens ff an ba fopentst fact triangle mm_old hidave targs tgets tscas tpopcnt \
      na termiosf mandle wumpus taux)

for arg in ${apps[@]}
do
    echo $arg
    for optflag in 0 1 2 3 fast;
    do
        mkdir bin"$optflag" 2>/dev/null
        mkdir clangbin"$optflag" 2>/dev/null
        mkdir /mnt/c/users/david/onedrive/x64os/c_tests/bin"$optflag" 2>/dev/null
        mkdir /mnt/c/users/david/onedrive/x64os/c_tests/clangbin"$optflag" 2>/dev/null

        _clangbuild="clang-18 -x c++ "$arg".c -o clangbin"$optflag"/"$arg" -O"$optflag" -ffunction-sections \
                     -fdata-sections -static -mpopcnt -Wno-implicit-const-int-float-conversion -fsigned-char \
                     -Wno-format -Wno-format-security -std=c++14 -lm -lstdc++ -Wl,--gc-sections"
        _gnubuild="g++ "$arg".c -o bin"$optflag"/"$arg" -O"$optflag" -ffunction-sections -fdata-sections \
                   -static -mpopcnt -fsigned-char -Wno-format -Wno-format-security  -Wl,--gc-sections"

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

for arg in sieve_x64 e_x64 tttu_x64 xlat64 incdec64 pushpop64 string64 jmpcall64 sse2_64 \
                muldiv64 tfildstp bt_bts64 rotate64 bcd64 lzcnt64 movrs
do
    echo $arg
    ma.sh $arg
done

echo "Waiting for compilation to complete..."
wait

if false; then
    echo "Generating assembly listings..."
    for arg in ${apps[@]}
    do
        for optflag in 0 1 2 3 fast;
        do
            objdump -d bin"$optflag"/"$arg" > bin"$optflag"/"$arg".txt &
            objdump -d clangbin"$optflag"/"$arg" > clangbin"$optflag"/"$arg".txt &
        done
    done
    echo "Waiting for assembly listings to complete..."
    wait
fi
    
