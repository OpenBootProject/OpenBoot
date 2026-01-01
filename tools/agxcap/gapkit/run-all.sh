#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# On the M5 in macOS, after build.sh:   sh run-all.sh [case ...]        (default: every case of cases.list)
# Writes ./out/<case>/ in the corpus layout, ./out/_times.txt, and ~/gapkit-results-<date>.tar.gz. Writes nothing outside this directory and $HOME/gapkit-results-*.tar.gz.
# No sudo, no system setting is changed. Keep the Mac otherwise idle (no screen recording / other GPU work).
# env: TMO=120 (seconds per case)  OUT=out
cd "$(dirname "$0")" || exit 1
OUT=${OUT:-out}; TMO=${TMO:-120}
{ [ -x ./gapcase ] && [ -f obcap_interpose.dylib ]; } || sh ./build.sh || exit 1
mkdir -p "$OUT"
[ -f "$OUT/_machine.txt" ] || { sw_vers; uname -a; sysctl -n machdep.cpu.brand_string hw.model hw.memsize; pmset -g batt | head -2; df -h "$HOME" | tail -1; } > "$OUT/_machine.txt" 2>&1
if [ $# -gt 0 ]; then LIST="$*"; else LIST=$(grep -v '^#' cases.list | grep .); fi
: > "$OUT/_times.txt"
for m in $LIST; do
  D=$PWD/$OUT/$m; rm -rf "$D"; mkdir -p "$D"; T0=$(date +%s)
  # HOLDARM: stay armed from commit to completion (the submit trap can run on a worker thread). MAXDUMP 8: g_a_load_2cb has two armed commits = 4 dumps, margin.
  OBCAP_DIR=$D OBCAP_HOLDARM=1 OBCAP_MAXDUMP=8 OBCAP_REGION_MB=16 DYLD_INSERT_LIBRARIES=$PWD/obcap_interpose.dylib ./gapcase "$m" > "$D/stdout.txt" 2>&1 &
  pid=$!
  ( sleep "$TMO"; kill -0 $pid 2>/dev/null && { echo timeout > "$D/_timeout"; kill -9 $pid 2>/dev/null; } ) &
  wd=$!
  wait $pid; prc=$?
  pkill -P $wd 2>/dev/null; kill $wd 2>/dev/null; wait $wd 2>/dev/null
  res=$(grep -h 'RESULT' "$D/stdout.txt" | tail -1 | sed 's/.*RESULT [^ ]* //')
  [ -f "$D/_timeout" ] && res="rc=124"
  [ -n "$res" ] || res="rc=$prc"
  nd=$(ls -d "$D"/d0* 2>/dev/null | wc -l | tr -d ' ')
  chk=$(grep -h '^CHECKS' "$D/scene.txt" 2>/dev/null | tail -1)
  echo "$m $(( $(date +%s) - T0 ))s $res dumps=$nd $(du -sk "$D" | cut -f1)K ${chk:-no-CHECKS}" | tee -a "$OUT/_times.txt"
done
echo "rc: 0 ok, 3 shader, 4 pipeline, 5 GPU error, 6 alloc, 9 hang, 10 pixel CHECK failed (capture still valid, see scene.txt), 124 timeout"
TB=$HOME/gapkit-results-$(date +%Y%m%d-%H%M).tar.gz
tar czf "$TB" "$OUT" gapcase.m obcap_interpose.c cases.list build.log 2>/dev/null
ls -l "$TB"; shasum -a 256 "$TB"
