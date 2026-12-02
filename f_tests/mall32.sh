#!/bin/bash
if [ "$(uname -s)" = Darwin ]; then
#set -x

mkdir x32bin 2> /dev/null
mkdir /mnt/c/users/david/onedrive/x64os/f_tests/x32bin 2> /dev/null

if [ "$1" == "" ]; then
    optflags="2"
else
    optflags="$1"
fi

for arg in sieve e mm ttt;
do
    echo $arg
    m32.sh $arg $optflags
done

for arg in primes;
do
    echo $arg
    m32f90.sh $arg $optflags
done


    exit $?
fi
script_dir="$(cd -- "$(dirname -- "$0")" && pwd)" || exit 1
exec "${PYTHON:-python3}" "$script_dir/../tools/build-tests.py" fortran --bits 32 "$@"
