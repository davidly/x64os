#!/bin/bash
script_dir="$(cd -- "$(dirname -- "$0")" && pwd)"
exec "${PYTHON:-python3}" "$script_dir/../runall.py" --variant x32os --suite watcom "$@"
