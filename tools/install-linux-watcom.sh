#!/bin/bash
# Install the official Open Watcom v2 snapshot, which includes native Linux
# x86-64 (binl64) and ARM64 (arml64) tools, for the Watcom tests.
set -euo pipefail
root="$(cd -- "$(dirname -- "$0")/.." && pwd)"
[ "$(uname -s)" = Linux ] || { echo 'This installer requires Linux.' >&2; exit 2; }
prefix="${WATCOM:-$root/watcom_linux}"
case "$(uname -m)" in aarch64|arm64) host=arml64;; x86_64) host=binl64;; *) echo 'Unsupported Linux architecture.' >&2; exit 2;; esac
if [ -x "$prefix/$host/wcl386" ]; then echo "Open Watcom is installed in $prefix"; exit 0; fi
build="$(mktemp -d "${TMPDIR:-/tmp}/x64os-openwatcom.XXXXXX")"
trap 'rm -rf "$build"' EXIT
mkdir -p "$prefix"
curl -fLsS --retry 3 https://api.github.com/repos/open-watcom/open-watcom-v2/releases/tags/Current-build -o "$build/release.json"
python3 -I - "$build/release.json" "$build/asset.txt" <<'PYTHON'
import json, sys
asset = next(a for a in json.load(open(sys.argv[1]))['assets'] if a['name'] == 'ow-snapshot.tar.xz')
digest = asset.get('digest', '')
if not digest.startswith('sha256:'): raise SystemExit('The release does not publish a SHA256 digest.')
open(sys.argv[2], 'w').write(asset['browser_download_url'] + '\n' + digest[7:] + '\n')
PYTHON
url="$(sed -n '1p' "$build/asset.txt")"
expected="$(sed -n '2p' "$build/asset.txt")"
curl -fL --retry 3 "$url" -o "$build/ow-snapshot.tar.xz"
actual="$(sha256sum "$build/ow-snapshot.tar.xz")"
[ "${actual%% *}" = "$expected" ] || { echo 'Open Watcom checksum mismatch.' >&2; exit 1; }
tar -xJf "$build/ow-snapshot.tar.xz" -C "$prefix"
cp "$build/release.json" "$prefix/linux-install-release.json"
echo "Installed native Open Watcom tools in $prefix/$host"
