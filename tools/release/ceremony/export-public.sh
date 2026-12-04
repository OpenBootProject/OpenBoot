#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# export-public.sh <ceremony-dir> <outdir>
# Copies only public halves (root.pub, release.pub, release-cert.pub, *.cer, *.crt, *.der public certificates) into <outdir>
# and refuses if anything copied contains private key material. <outdir> is the folder that is later committed
# as keys-public/ from a networked machine; it is never inside a git work tree on the offline machine.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
. "$here/guard.sh"
[ $# -eq 2 ] || { echo "usage: export-public.sh <ceremony-dir> <outdir>" >&2; exit 64; }
src=$1; out=$2
[ -d "$src" ] || ceremony_die "no ceremony directory $src"
ceremony_guard "$src" "$out"
ceremony_new_dir "$out"
n=0
for f in $(find "$src" -type f \( -name '*.pub' -o -name '*.cer' -o -name '*.crt' \) | sort); do
    base=$(basename "$f")
    # never trust the name: private material is refused by content
    if grep -aq 'PRIVATE KEY' "$f"; then rm -rf "$out"; ceremony_die "$f contains private key material"; fi
    case $f in *root-copy/*) continue ;; esac
    [ -e "$out/$base" ] && { rm -rf "$out"; ceremony_die "two files named $base"; }
    cp "$f" "$out/$base"
    n=$((n + 1))
done
[ "$n" -gt 0 ] || { rm -rf "$out"; ceremony_die "no public files found in $src"; }
if grep -arl 'PRIVATE KEY' "$out" >/dev/null 2>&1; then rm -rf "$out"; ceremony_die "private key material in the export"; fi
( cd "$out" && for f in *; do ssh-keygen -l -f "$f" 2>/dev/null || true; done )
echo "exported $n public files to $out"
