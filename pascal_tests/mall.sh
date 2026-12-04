#!/bin/bash
set -e
script_dir="$(cd -- "$(dirname -- "$0")" && pwd)"
for bits in 64 32; do
    "${PYTHON:-python3}" "$script_dir/../tools/build-pascal-tests.py" --bits "$bits" "$@"
done
