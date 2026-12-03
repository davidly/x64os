    gcc -m32 $1.s -o $1.elf -static -nostdlib
    # Assembly listings (.txt) are off by default; set BUILD_LISTINGS=1 to write them.
    if [ "${BUILD_LISTINGS:-0}" = 1 ]; then objdump -d $1.elf >$1.txt; fi
    cp $1.* /mnt/c/users/david/onedrive/x64os/c_tests/
    

    