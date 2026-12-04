#!/bin/bash
# The official portable snapshot includes experimental native macOS tools.
set -euo pipefail
root="$(cd -- "$(dirname -- "$0")/.." && pwd)"
[ "$(uname -s)" = Darwin ] || { echo 'This installer requires macOS.' >&2; exit 2; }
prefix="${WATCOM:-$root/toolchains/openwatcom-macos}"
case "$(uname -m)" in arm64|aarch64) host=armo64;; x86_64) host=bino64;; *) echo 'Unsupported macOS architecture.' >&2; exit 2;; esac
if [ -x "$prefix/$host/wcl386" ]; then echo "Open Watcom is installed in $prefix"; exit 0; fi
build="${1:-${TMPDIR:-/tmp}/x64os-openwatcom}"
mkdir -p "$build" "$prefix"
curl -fLsS --retry 3 https://api.github.com/repos/open-watcom/open-watcom-v2/releases/tags/Current-build -o "$build/release.json"
python3 - "$build/release.json" "$build/asset.txt" <<'PYTHON'
import json, sys
asset = next(a for a in json.load(open(sys.argv[1]))['assets'] if a['name'] == 'ow-snapshot.tar.xz')
digest = asset.get('digest', '')
if not digest.startswith('sha256:'): raise SystemExit('The release does not publish a SHA256 digest.')
open(sys.argv[2], 'w').write(asset['browser_download_url'] + '\n' + digest[7:] + '\n')
PYTHON
url="$(sed -n '1p' "$build/asset.txt")"
expected="$(sed -n '2p' "$build/asset.txt")"
curl -fL --retry 3 "$url" -o "$build/ow-snapshot.tar.xz"
actual="$(shasum -a 256 "$build/ow-snapshot.tar.xz")"
[ "${actual%% *}" = "$expected" ] || { echo 'Open Watcom checksum mismatch.' >&2; exit 1; }
tar -xf "$build/ow-snapshot.tar.xz" -C "$prefix"
cp "$build/release.json" "$prefix/macos-install-release.json"
echo "Installed native Open Watcom tools in $prefix/$host"
