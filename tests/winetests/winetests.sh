#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# winetests.sh build | selftest | push | run [hw|warp|both] [tests,comma] | pull TAG | summarize TAG
# The M5 steps (push/run/pull) are scheduled by the scheduler; never run them while another run uses the M5.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); ROOT=${WINETESTS_ROOT:-./scratch/winetests}; M5=${M5_SSH:-targethost}; TAG=${TAG:-r1}
EXE=$ROOT/build/d3d11_test.exe; RES=$ROOT/results
case ${1:-} in
  build) "$here/build.sh" "$ROOT";;
  selftest) python3 -I "$here/summarize.py" --selftest;;
  push) ssh "$M5" 'if not exist C:\agx\winetests mkdir C:\agx\winetests' >/dev/null
        scp -q "$EXE" "$here/run_winetests.ps1" "$M5:C:/agx/winetests/";;
  run) mkdir -p "$RES"; mode=${2:-both}; only=${3:-}
       for m in $([ "$mode" = both ] && echo "hw warp" || echo "$mode"); do
         ssh "$M5" "powershell -NoProfile -ExecutionPolicy Bypass -File C:\\agx\\winetests\\run_winetests.ps1 -Tag $TAG ${only:+-Only $only} $([ "$m" = warp ] && echo -Warp)" | tee "$RES/run-$TAG-$m.txt" || true
       done;;
  pull) t=${2:-$TAG}; mkdir -p "$RES/$t"; scp -qr "$M5:C:/agx/winetests/out/$t/*" "$RES/$t/";;
  summarize) t=${2:-$TAG}; d=$RES/$t
       if [ -d "$d/warp" ] && [ -d "$d/hw" ]; then python3 -I "$here/summarize.py" "$d/hw" "$d/warp"; else python3 -I "$here/summarize.py" "$d/$([ -d "$d/hw" ] && echo hw || echo warp)"; fi;;
  *) sed -n 2,3p "$0"; exit 2;;
esac
