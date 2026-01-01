#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# echo-diff.sh <label> : run test_fwboot with the monitor console echoed (AGX_TEST_ECHO=1) in the multi configurations, one file per configuration in $OUT (default /tmp/agx-echo)
# compare two labels with: diff <(norm A) <(norm B); timing lines differ from run to run (see norm below)
OUT=${OUT:-/tmp/agx-echo}; L=$1; mkdir -p "$OUT"
cd "$(dirname "$0")" || exit 1
i=0
for cfg in "AGX_MULTI=1" "AGX_MULTI=1 AGX_STOP_ALL=1" "AGX_MULTI=1 AGX_MULTI_DESTROY_INFLIGHT=1" "AGX_DIAG=1 AGX_MULTI=1 AGX_RND_REBIND=1" "AGX_MULTI=1 AGX_POOL_EXTRA_MB=64"; do
  i=$((i+1)); rm -rf build; mkdir -p build
  make build/test_fwboot $cfg >/dev/null 2>"$OUT/err_${L}_$i.txt" || { echo "build fail [$cfg]"; continue; }
  AGX_TEST_ECHO=1 ./build/test_fwboot > "$OUT/${L}_$i.txt" 2>&1; echo "[$cfg] rc=$? lines=$(wc -l < "$OUT/${L}_$i.txt")"
done
