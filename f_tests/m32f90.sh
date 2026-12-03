#!/bin/bash
#set -x

if [ "$1" == "" ]; then
    echo "Usage: m.sh <sourcefile> [optlevel]"
    echo "  optlevel: 0, 1, 2 (default), 3, fast"
    exit 1
fi

if [ "$2" == "" ]; then
    optlevel="2"
else
    optlevel="$2"
fi

gfortran -m32 -O$optlevel $1.f90 -o x32bin/$1.elf -static
# Assembly listings (.txt) are off by default; set BUILD_LISTINGS=1 to write them.
if [ "${BUILD_LISTINGS:-0}" = 1 ]; then objdump -d x32bin/$1.elf >x32bin/$1.txt; fi

cp $1.f90 /mnt/c/users/david/onedrive/x64os/f_tests
cp x32bin/$1.elf /mnt/c/users/david/onedrive/x64os/f_tests/x32bin
if [ "${BUILD_LISTINGS:-0}" = 1 ]; then cp x32bin/$1.txt /mnt/c/users/david/onedrive/x64os/f_tests/x32bin; fi
