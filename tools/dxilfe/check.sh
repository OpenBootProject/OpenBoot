#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# check.sh [dxilfe-binary]: run dxilfe on the five .cso and five .dxbc and compare with expected/ (line 1 carries the path, skipped).
# Same check on build-vm x64: run C:\build\dxilfe\x64\dxilfe.exe --stats in C:\build\dxilfe\sh and diff the same way (see DXIL-FRONTEND.md).
here=$(cd "$(dirname "$0")" && pwd)
BIN=$(realpath "${1:-$here/../../build/dxilfe}")
cd "$here/shaders" || exit 2
rc=0
for f in vs_passthrough ps_solid ps_textured vs_cbuffer cs_small; do
  for k in cso dxbc; do
    p=$f.cso; [ $k = dxbc ] && p=dxbc/$f.dxbc
    if diff -q <("$BIN" --stats "$p" 2>&1 | tail -n +2) <(tail -n +2 "../expected/$f.$k.nir") >/dev/null; then echo "PASS $f.$k"; else echo "FAIL $f.$k"; rc=1; fi
  done
done
exit $rc
