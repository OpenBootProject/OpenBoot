#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Every device fixture directory devices/<soc>/<board>/ has a descriptor devices/<soc>/<board>.toml,
# and its adt.bin analysed by the host analyser equals the committed analysis.txt; every supported
# descriptor has its fixture. Run without --devices it also proves the check can fail.
set -eu
self="$(cd "$(dirname "$0")" && pwd)/$(basename "$0")"
root="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$root"
devices=devices
selftest=1
if [ "${1:-}" = "--devices" ]; then
    devices="$2"
    selftest=0
fi
make -C tests/dbg_host -s build/devanalyze >/dev/null
tool=tests/dbg_host/build/devanalyze

fail=0
nfix=0
ndesc=0
# the analyser is run from the root with the path relative to it, as the goldens were made
case "$devices" in /*) ;; *) devices="$root/$devices" ;; esac
rel() { printf '%s\n' "${1#"$root"/}"; }
tmpout=$(mktemp)
trap 'rm -f "$tmpout"' EXIT

for d in "$devices"/*/*/; do
    [ -d "$d" ] || continue
    d="${d%/}"
    if [ ! -f "$d.toml" ]; then
        echo "FAIL: fixture directory without descriptor: $(rel "$d")"
        fail=1
        continue
    fi
    [ -f "$d/adt.bin" ] || continue
    nfix=$((nfix + 1))
    if [ ! -f "$d/analysis.txt" ]; then
        echo "FAIL: $(rel "$d")/analysis.txt is missing"
        fail=1
        continue
    fi
    case "$d" in
        "$root"/*) in="$(rel "$d")/adt.bin" ;;
        *) in="$d/adt.bin" ;;
    esac
    if ! "$tool" "$in" >"$tmpout"; then
        echo "FAIL: analyser failed on $in"
        fail=1
    elif ! diff -u "$d/analysis.txt" "$tmpout"; then
        echo "FAIL: $in analysis differs from analysis.txt"
        fail=1
    fi
done

for t in "$devices"/*/*.toml; do
    [ -f "$t" ] || continue
    ndesc=$((ndesc + 1))
    if grep -Eq '^tier[[:space:]]*=[[:space:]]*"supported"' "$t" && [ ! -f "${t%.toml}/adt.bin" ]; then
        echo "FAIL: supported descriptor $(rel "$t") has no ${t%.toml}/adt.bin"
        fail=1
    fi
done

echo "scan-count check_device_fixtures fixtures $nfix"
echo "scan-count check_device_fixtures descriptors $ndesc"
[ "$fail" = 0 ] || { echo "check_device_fixtures: FAIL"; exit 1; }

if [ "$selftest" = 1 ]; then
    tmp=$(mktemp -d)
    trap 'rm -f "$tmpout"; rm -rf "$tmp"' EXIT
    cp -r devices "$tmp/devices"
    a="$tmp/devices/t6050/j716s/analysis.txt"
    cp "$a" "$tmp/a.orig"
    printf 'x' >>"$a"
    if bash "$self" --devices "$tmp/devices" >/dev/null 2>&1; then
        echo "FAIL: self-test: a changed golden was accepted"; exit 1
    fi
    echo "self-test: changed golden rejected"
    cp "$tmp/a.orig" "$a"
    mv "$tmp/devices/t6050/j716s.toml" "$tmp/j716s.toml"
    if bash "$self" --devices "$tmp/devices" >/dev/null 2>&1; then
        echo "FAIL: self-test: a missing descriptor was accepted"; exit 1
    fi
    echo "self-test: missing descriptor rejected"
    mv "$tmp/j716s.toml" "$tmp/devices/t6050/j716s.toml"
    bash "$self" --devices "$tmp/devices" >/dev/null || { echo "FAIL: self-test: restored copy rejected"; exit 1; }
    echo "self-test: restored copy accepted"
fi
echo "check_device_fixtures: PASS"
