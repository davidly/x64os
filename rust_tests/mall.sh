#!/bin/bash
# Builds every Rust test at opt levels 0-3 as x86-64 guests; see m.sh.
script_dir="$(cd -- "$(dirname -- "$0")" && pwd)" || exit 1
apps="ato e fileops mysort real tap td tphi ttt tmm"
status=0
for arg in $apps; do
    echo "$arg"
    pids=()
    for opt in 0 1 2 3; do
        "$script_dir/m.sh" "$arg" "$opt" &
        pids+=($!)
    done
    for pid in "${pids[@]}"; do wait "$pid" || status=1; done
done
# Optional copy to the Windows share when run under WSL.
share=/mnt/c/users/david/onedrive/x64os/rust_tests
if [ "$status" = 0 ] && [ -d "$share" ]; then
    for arg in $apps; do
        cp "$script_dir/$arg.rs" "$share/"
        for opt in 0 1 2 3; do cp "$script_dir/bin$opt/$arg" "$share/bin$opt/"; done
    done
fi
exit $status
