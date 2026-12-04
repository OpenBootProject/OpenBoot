#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# repro.sh <output-file> -- <build command ...>
# Runs the build command twice in a fixed environment (UTC, C locale, fixed SOURCE_DATE_EPOCH), removing the output
# before each run, and requires the two outputs to be byte-identical. Prints the sha256 of each run.
set -eu
[ $# -ge 3 ] && [ "$2" = "--" ] || { echo "usage: repro.sh <output-file> -- <command...>" >&2; exit 64; }
out=$1
shift 2
export TZ=UTC LC_ALL=C SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1700000000}"
sum() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
rm -f "$out"
"$@"
[ -f "$out" ] || { echo "REPRO FAILED: the build did not produce $out" >&2; exit 2; }
a=$(sum "$out")
rm -f "$out"
"$@"
[ -f "$out" ] || { echo "REPRO FAILED: the second build did not produce $out" >&2; exit 2; }
b=$(sum "$out")
echo "run1 $a"
echo "run2 $b"
[ "$a" = "$b" ] || { echo "REPRO FAILED: outputs differ" >&2; exit 1; }
echo "reproducible"
