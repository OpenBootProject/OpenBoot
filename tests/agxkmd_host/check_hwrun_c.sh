#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The guest command files of the task H sheet C runs (win/gpu/agxkmd/hwrun/h-c-*.cmd). Same rules as m2-agxsys.cmd (check_hwrun_m2.sh) plus the one thing they add: `reg add` of the agxsys
# Parameters values under HKLM\SYSTEM\CurrentControlSet\Services\agxsys\Parameters and `reg query` of that key. Nothing else may touch the registry, the disk, the certificate store, the
# BCD, the driver store or the devnodes, and no file may be written. Each negative line below is a mutant of the first file that must be refused.
set -u
top=$(cd "$(dirname "$0")/../.." && pwd)
d=$top/win/gpu/agxkmd/hwrun
rc=0
bad() { echo "check_hwrun_c: FAIL: $*" >&2; rc=1; }

# the forbidden words, as a regex over the non-comment lines
forbid='certutil|bcdedit|signtool|diskpart|format |pnputil +/(add-driver|delete-driver|remove-device|disable-device|enable-device)|reg +(delete|import|load|save|copy|export|unload)|xcopy|robocopy|(^|[^a-z])(copy|del|erase|move|ren|rd|rmdir|md|mkdir) |>>? *[A-Za-z]:|timeout|ping |set +/p|choice|shutdown|wpeutil|net +(stop|start)|sc +(stop|start|delete|create)|devcon'
check() { # file mask render
  local f=$1 mask=$2 render=$3 body
  [ -f "$f" ] || { bad "$f missing"; return; }
  body=$(grep -viE '^rem( |$)' "$f" | tr -d '\r')
  echo "$body" | grep -qE '^set P=%1$' || bad "$f: set P=%1 missing"
  echo "$body" | grep -qE '^drvload %P%\\agx\\agxsys\.inf$' || bad "$f: drvload line missing / changed"
  [ "$(echo "$body" | grep -c '^drvload ')" = 1 ] || bad "$f: not exactly one drvload"
  [ "$(echo "$body" | grep -c '^pnputil /scan-devices$')" = 1 ] || bad "$f: not exactly one pnputil /scan-devices"
  echo "$body" | grep -qE "^reg add %K% /v IrqMask /t REG_DWORD /d $mask /f$" || bad "$f: IrqMask $mask line missing"
  echo "$body" | grep -qE "^reg add %K% /v RenderJob /t REG_DWORD /d $render /f$" || bad "$f: RenderJob $render line missing"
  echo "$body" | grep -qE '^set K=HKLM\\SYSTEM\\CurrentControlSet\\Services\\agxsys\\Parameters$' || bad "$f: the parameters key changed"
  # every reg line is a reg add of %K% with a known value name, or the reg query of %K%
  while IFS= read -r l; do
    case "$l" in
      "reg add %K% /v IrqMask /t REG_DWORD /d "*|"reg add %K% /v RenderJob /t REG_DWORD /d "*|"reg add %K% /v RenderMs /t REG_DWORD /d 10000 /f"|'reg add %K% /v RenderBase /t REG_SZ /d "\??\%P%\agx\render\ub_tri0" /f'|"reg query %K%") ;;
      reg*) bad "$f: unexpected reg line: $l" ;;
    esac
  done < <(echo "$body" | grep -E '^reg ')
  echo "$body" | grep -vE '^(echo|if |for |pnputil /enum-devices|reg |set |drvload|exit /b|@echo off)' | grep -vE '^pnputil /scan-devices$' | grep -q . && bad "$f: an unexpected command line"
  echo "$body" | grep -iE "$forbid" | grep -vE '^echo' | grep -q . && bad "$f: a forbidden command"
  if [ "$render" = 1 ]; then
    echo "$body" | grep -qF 'if not exist %P%\agx\render\ub_tri0.rpl' || bad "$f: the render container check is missing"
  else
    echo "$body" | grep -qE 'RenderBase' && bad "$f: a poll-mode file sets RenderBase"
  fi
}
check "$d/h-c-irq1.cmd" 1 0
check "$d/h-c-irq7.cmd" 7 0
check "$d/h-c-render.cmd" 0 1
check "$d/h-c-render-irq.cmd" 7 1

# mutants of h-c-irq1.cmd: each must be refused (the same check function on a mutated copy)
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
mutate() { # name sed-expr
  sed -E "$2" "$d/h-c-irq1.cmd" > "$t/$1.cmd"
  if ( check "$t/$1.cmd" 1 0 ) 2>/dev/null; then :; fi
  local out; out=$( { check "$t/$1.cmd" 1 0; } 2>&1 ); [ -n "$out" ] || { bad "mutant $1 was not refused"; }
}
mutate m1 's/^drvload .*/drvload %P%\\agx\\agxsys.inf\npnputil \/add-driver %P%\\agx\\agxsys.inf/'
mutate m2 's/^pnputil \/scan-devices$/pnputil \/scan-devices\ncertutil -addstore root x.cer/'
mutate m3 's/^reg query %K%$/reg delete %K% \/f/'
mutate m4 's/^reg query %K%$/reg add HKLM\\SOFTWARE\\x \/v y \/d 1 \/f/'
mutate m5 's/^exit \/b 0$/bcdedit \/set testsigning on\nexit \/b 0/'
mutate m6 's/^exit \/b 0$/copy x.txt %P%\\y.txt\nexit \/b 0/'
mutate m7 's/IrqMask \/t REG_DWORD \/d 1/IrqMask \/t REG_DWORD \/d 9/'
mutate m8 's/^set K=.*/set K=HKLM\\SYSTEM\\CurrentControlSet\\Services\\other\\Parameters/'
mutate m9 's/^exit \/b 0$/ping -n 5 127.0.0.1\nexit \/b 0/'
mutate m10 's/^drvload .*/drvload %P%\\agx\\agxsys.inf\ndrvload %P%\\agx\\agxsys.inf/'
[ "$rc" = 0 ] && echo "check_hwrun_c: the four h-c-*.cmd files ok (10 mutants refused)"
exit "$rc"
