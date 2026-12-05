#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# agxsys (M2) is a plain WDM driver: its source and INF must not mention dxgkrnl / the display class in any form.
set -euo pipefail
here=$(cd "$(dirname "$0")/../.." && pwd)
a=$here/win/gpu/agxkmd
rc=0
for f in "$a"/sys/agx_sys.c "$a"/sys/agxsys.inf; do
  [ -f "$f" ] || { echo "check_agxsys_no_dxgk: $f missing"; rc=1; continue; }
  if grep -nE 'Dxgk|dispmprt|displib|Class[[:space:]]*=[[:space:]]*Display' "$f"; then
    echo "check_agxsys_no_dxgk: forbidden token in $f"; rc=1
  fi
done
[ "$rc" -eq 0 ] && echo "check_agxsys_no_dxgk: ok"
exit "$rc"
