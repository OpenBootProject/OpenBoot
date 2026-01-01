#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# On Linux, after copying the tarball from the Mac:   sh extract.sh <gapkit-results-*.tar.gz> [scenes-dir]
# scenes-dir default: ./scratch/agxcap-m5-$(date +%F)/scenesG -> scenesG/<case>/{scene.txt,stdout.txt,calls.log,d000..,regions-d000.txt,rt-*.bin,pipelines.metallib,
# render-summary.txt,render-objects/}: one directory per scene directly under the scenes dir, like scenes2/ and scenes3/ of the earlier corpora.
set -e
TB=$1; [ -f "$TB" ] || { echo "usage: extract.sh <tarball> [scenes-dir]"; exit 1; }
HERE=$(cd "$(dirname "$0")" && pwd); AGX=$(dirname "$HERE")
DEST=${2:-./scratch/agxcap-m5-$(date +%F)/scenesG}
mkdir -p "$DEST"; TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
tar xzf "$TB" -C "$TMP"
for d in "$TMP"/out/g_*; do
  [ -d "$d" ] || continue; n=$(basename "$d"); rm -rf "$DEST/$n"; cp -r "$d" "$DEST/$n"
  case "$n" in
    g_k_*) python3 -I "$AGX/extract.py" "$DEST/$n" > "$DEST/$n/extract.log" 2>&1 || echo "extract.py FAILED for $n (see $DEST/$n/extract.log)" ;;   # compute: launch words, state block, shader bytes
    *)     python3 -I "$AGX/extract_render.py" "$DEST/$n" > "$DEST/$n/extract.log" 2>&1 || echo "extract_render FAILED for $n (see $DEST/$n/extract.log)" ;;
  esac
  # the program binaries: pipelines.metallib (fat Mach-O, slice 1 = USC code) is written by every case; gpudb's blob reader pulls the instruction words from it
  [ -s "$DEST/$n/pipelines.metallib" ] || echo "NO pipelines.metallib for $n (no program binary captured)"
done
cp "$TMP"/out/_times.txt "$TMP"/out/_machine.txt "$DEST"/ 2>/dev/null || true
cp "$TMP"/gapcase.m "$TMP"/cases.list "$DEST"/ 2>/dev/null || true
echo "== per case: rc | submit records found | pixel checks =="
for d in "$DEST"/g_*; do
  n=$(basename "$d")
  printf '%-20s %s | recs=%s | metallib=%sB | %s\n' "$n" "$(grep -h RESULT "$d/scene.txt" | tail -1 | sed 's/.*rc=/rc=/')" "$(grep -c '^== record' "$d/render-summary.txt" 2>/dev/null)" "$(stat -c %s "$d/pipelines.metallib" 2>/dev/null)" "$(grep -h '^CHECKS' "$d/scene.txt" | tail -1)"
done
python3 -I "$AGX/agxfb.py" verify "$DEST"/g_* 2>&1 | tail -20 || true
echo "scenes dir: $DEST"
