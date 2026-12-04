#!/bin/bash
set -e
script_dir="$(cd -- "$(dirname -- "$0")" && pwd)"
[ "$#" -gt 0 ] || { echo "Usage: $0 program" >&2; exit 2; }
app=$1
shift
exec "${PYTHON:-python3}" "$script_dir/../tools/build-pascal-tests.py" --bits 32 --app "$app" "$@"
