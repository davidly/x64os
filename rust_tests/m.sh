#!/bin/bash
set -euo pipefail
# Builds one Rust test as a static x86-64 Linux guest, like m.bat on Windows.
if [ $# -lt 1 ]; then
    echo "Usage: $0 source-basename [0|1|2|3]" >&2
    exit 2
fi
opt=${2:-2}
case "$opt" in 0|1|2|3) ;; *) echo "Invalid optimization level: $opt" >&2; exit 2;; esac
cd "$(dirname -- "$0")"
source ../tools/test-toolchain.sh 64
if [ ! -x "$gcc" ]; then
    echo "Missing guest linker: $gcc (see tools/build-linux-x86-toolchain.sh)" >&2
    exit 1
fi
mkdir -p "bin$opt"
# -A unknown_lints keeps rustc releases older than linker_messages quiet.
"${RUSTC:-rustc}" --edition 2021 -A unknown_lints -A linker_messages --target x86_64-unknown-linux-gnu \
    --emit=asm,link --out-dir "bin$opt" -C linker="$gcc" -C target-feature=+crt-static \
    -C relocation-model=static -C link-arg=-no-pie -C overflow-checks=off -C opt-level="$opt" "$1.rs"
