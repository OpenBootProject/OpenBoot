#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the deterministic installer tarball obinstall-<version>.tar.gz.
#   build.sh --version <v> --out <dir> [--python-cache <dir>] [--lock <file>]
# The pinned Python .pkg (python.lock) is looked up in the cache directory and downloaded there
# when absent; its sha256 is checked either way (exit 2 on mismatch). --lock exists for tests.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
version= out= cache= lock=$here/python.lock
while [ $# -gt 0 ]; do
    case $1 in
        --version) version=${2:?}; shift 2 ;;
        --out) out=${2:?}; shift 2 ;;
        --python-cache) cache=${2:?}; shift 2 ;;
        --lock) lock=${2:?}; shift 2 ;;
        *) echo "build.sh: unknown argument $1" >&2; exit 64 ;;
    esac
done
[ -n "$version" ] && [ -n "$out" ] || { echo "usage: build.sh --version <v> --out <dir> [--python-cache <dir>]" >&2; exit 64; }
case $version in *[!0-9A-Za-z._+-]*|'') echo "build.sh: bad version" >&2; exit 64 ;; esac

lockval() { sed -n "s/^$1 //p" "$lock" | head -n1; }
url=$(lockval url)
want=$(lockval sha256)
[ -n "$url" ] && [ -n "$want" ] || { echo "build.sh: lock lacks url or sha256" >&2; exit 64; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/obbuild.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
[ -n "$cache" ] || cache=$tmp/cache
mkdir -p "$cache" "$out"
pkg=$cache/$(basename "$url")
if [ ! -f "$pkg" ]; then
    curl -fsSL --no-progress-meter -o "$pkg.part" "$url" || { echo "build.sh: cannot download $url" >&2; rm -f "$pkg.part"; exit 1; }
    mv "$pkg.part" "$pkg"
fi
got=$(sha256sum "$pkg" | cut -d' ' -f1)
if [ "$got" != "$want" ]; then
    echo "build.sh: $(basename "$pkg") sha256 $got does not match the pin $want" >&2
    exit 2
fi

python3 -I "$here/pack.py" --repo "$repo" --lock "$lock" --pkg "$pkg" --version "$version" --out "$tmp/obinstall.tar"
gzip -n -9 < "$tmp/obinstall.tar" > "$tmp/obinstall.tar.gz"
mv "$tmp/obinstall.tar.gz" "$out/obinstall-$version.tar.gz"
echo "built $out/obinstall-$version.tar.gz"
