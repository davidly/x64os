#!/bin/bash
script_dir="$(cd -- "$(dirname -- "$0")" && pwd)"
status=0
for variant in x64os x32os; do
    "${PYTHON:-python3}" "$script_dir/../runall.py" --variant "$variant" --suite pascal "$@" || status=1
done
exit "$status"
