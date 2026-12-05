#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The guest command file of the GPU S1 H2-INIT3 run (hw-run guest-cmd --cmd win/gpu/agxkmd/hwrun/s1-h2-init3.cmd): the
# retry of gpu-s1-h2-init2 with the rebuilt agxkmd-init package that claims the 26100 DDI version. H2-INIT2 proved PnP
# binds ACPI\OBG0001\0 to agxkmd-init.inf (oem0.inf, Display class) but DriverEntry then failed with Problem 37 /
# 0xC0000059 (STATUS_REVISION_MISMATCH) before StartDevice, because the init KMD claimed WDDM3_0 (0xF003) while the
# inbox render-only BasicRender.sys on the same 26100 boot.wim claims 0x11007 (26100 WDDM3_2); the INIT3 package is
# built against the matching 26100 headers and claims 0x11007 (win/gpu/agxkmd/build.cmd, the agxkmd-init block). This file
# is s1-h2-init2.cmd with the INIT3 markers: it keeps the nonpersistent drvload of the agxkmd-init package and the PnP
# diagnosis: pnputil /enum-devices of the GPU0 instance before/after drvload, pnputil /enum-devices /problem before/after,
# and one pnputil /scan-devices so PnP binds and starts the driver (that start runs the bounded AGX_INIT_PROBE init the
# run's --health-extra reads back). hw-run does not scan a command file (main's docs/hw-runs-standard.md, "Guest command
# files"; the launcher rule set of 2026-11-12 no longer judges guest command text), so this check is where its limits are
# pinned, the same shape as tests/obhid_host/check_hwrun_cmd.sh and this directory's check_hwrun_cmd*.sh:
#   - the file starts with @echo off, sets P from %1 (the carrier's volume the wrapper passes) and ends with exit /b 0;
#   - it loads the H2-INIT KMD only by drvload of %P%\agx\agxkmd-init.inf, after a check that the package is there
#     (exit /b 3 if not);
#   - every non-rem line is on an allow list of exact shapes (no deny list); the allow list admits ONLY the marker
#     echoes, the two pnputil /enum-devices query forms (/instanceid "ACPI\OBG0001*" and /problem), the one
#     pnputil /scan-devices and the one drvload — no other pnputil verb, no wildcard/query on other objects;
#   - the H2-INIT3 markers are literal: '--- S1-H2-INIT3 ...' around each step, drvload + scan-devices rc markers;
#   - no registry/reg command, no pnputil /add-driver //delete-driver //remove-device //disable-device (a persistent-store
#     or devnode change), no agxdod, no certutil, no sc, no waits, no input reads.
# Self-test: the same rules are run on broken copies, each of which must be refused.
set -u
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
f=$top/win/gpu/agxkmd/hwrun/s1-h2-init3.cmd
rc=0
bad() { echo "check_hwrun_cmd3: FAIL: $*" >&2; rc=1; }

check_file() {
    local body first last
    [ -f "$f" ] || { echo "$f missing"; return; }
    body=$(tr -d '\r' < "$f" | grep -v -iE '^[[:space:]]*rem( |$)')
    first=$(printf '%s\n' "$body" | grep -m1 .)
    last=$(printf '%s\n' "$body" | grep . | tail -n1)
    [ "$first" = "@echo off" ] || echo "$f: first command is '$first', want @echo off"
    [ "$last" = "exit /b 0" ] || echo "$f: last command is '$last', want exit /b 0"
    printf '%s\n' "$body" | grep -qx 'set P=%1' || echo "$f: no 'set P=%1'"
    printf '%s\n' "$body" | grep -qF 'if not exist %P%\agx\agxkmd-init.inf (echo NO-AGX-INIT-PACKAGE at %P%\agx& exit /b 3)' \
        || echo "$f: no package check before the drvload"
    [ "$(printf '%s\n' "$body" | grep -ciE '(^|[&|(][[:space:]]*)drvload[[:space:]]')" = 1 ] || echo "$f: not exactly one drvload command"
    printf '%s\n' "$body" | grep -qx 'drvload %P%\\agx\\agxkmd-init.inf' || echo "$f: the drvload is not of %P%\\agx\\agxkmd-init.inf"
    [ "$(printf '%s\n' "$body" | grep -ciE '(^|[&|(][[:space:]]*)pnputil[[:space:]]+/scan-devices')" = 1 ] \
        || echo "$f: not exactly one pnputil /scan-devices"
    # Allow list: every line must have one of these exact shapes (anything else is refused).
    local line txt
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        case $line in
        '@echo off'|'set P=%1'|'exit /b 0') continue ;;
        'if not exist %P%\agx\agxkmd-init.inf (echo NO-AGX-INIT-PACKAGE at %P%\agx& exit /b 3)') continue ;;
        'echo --- S1-H2-INIT3 drvload %P%\agx\agxkmd-init.inf'|'drvload %P%\agx\agxkmd-init.inf') continue ;;
        'echo --- S1-H2-INIT3 drvload rc=%ERRORLEVEL%') continue ;;
        'pnputil /scan-devices'|'echo --- S1-H2-INIT3 pnp scan-devices'|'echo --- S1-H2-INIT3 pnp scan-devices rc=%ERRORLEVEL%') continue ;;
        'pnputil /enum-devices /instanceid "ACPI\OBG0001*"') continue ;;
        'pnputil /enum-devices /problem') continue ;;
        'echo --- '*)
            txt=${line#echo --- }
            case $txt in *[\&\|\<\>\^%]*) ;; *) continue ;; esac ;;
        esac
        echo "$f: line not on the allow list: '$line'"
    done <<EOF2
$body
EOF2
    printf '%s\n' "$body" | grep -qiE 'reg(|edit|istry)|pnputil /(add|delete|remove|disable)|agxdod|certutil|sc |bcdedit|powershell|wmic|del|format|diskpart|set /p|ping ' \
        && echo "$f: a registry/persistent-store/devnode-change/agxdod/wait/input-read shape is present"
    printf '%s\n' "$body" | grep -qi 'wait\|sleep' && echo "$f: the file waits"
}

out=$(check_file)
[ -z "$out" ] || bad "$out"

# Self-test: a broken copy of the good file must be refused (only when the real file passed).
if [ "$rc" = 0 ]; then
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    mutant() {
        sed -e "$2" "$f" > "$tmp/s1-h2-init3.cmd"
        cmp -s "$f" "$tmp/s1-h2-init3.cmd" && { bad "self-test $1: the edit changed nothing"; return; }
        [ -n "$(check_file_for "$tmp/s1-h2-init3.cmd")" ] || bad "self-test $1 was accepted"
    }
    # the same rules, run on a copy: check_file_for <file>
    check_file_for() {
        local save=$f
        f=$1
        check_file
        f=$save
    }
    mutant reg-add 's/^exit \/b 0/reg add HKLM\\X \/f\r\nexit \/b 0/'
    mutant bcdedit 's/^exit \/b 0/bcdedit \/set testsigning on\r\nexit \/b 0/'
    mutant diskpart 's/^exit \/b 0/echo list disk | diskpart\r\nexit \/b 0/'
    mutant del-q 's/^exit \/b 0/del\/q %P%\\agx\\agxkmd-init.sys\r\nexit \/b 0/'
    mutant powershell 's/^exit \/b 0/powershell -c Remove-Item x\r\nexit \/b 0/'
    mutant no-exit '/^exit \/b 0/d'
    mutant exit-1 's/^exit \/b 0/exit \/b 1/'
    mutant no-check '/NO-AGX-INIT-PACKAGE/d'
    mutant normal-inf 's/^drvload %P%\\agx\\agxkmd-init.inf/drvload %P%\\agx\\agxkmd.inf/'
    mutant dod-inf 's/^drvload %P%\\agx\\agxkmd-init.inf/drvload %P%\\agx\\agxdod.inf/'
    mutant two-drvload 's/^\(drvload .*\)/drvload \1\r\ndrvload \1/'
    mutant add-driver 's/^exit \/b 0/pnputil \/add-driver %P%\\agx\\agxkmd-init.inf \/install\r\nexit \/b 0/'
    mutant delete-driver 's/^exit \/b 0/pnputil \/delete-driver oem0.inf\r\nexit \/b 0/'
    mutant devnode-remove 's/^exit \/b 0/pnputil \/remove-device .*AGX\r\nexit \/b 0/'
    mutant disable-device 's/^exit \/b 0/pnputil \/disable-device .*AGX\r\nexit \/b 0/'
    mutant double-scan 's/^\(pnputil \/scan-devices\)/\1\r\npnputil \/scan-devices/'
    mutant scan-delete 's/^pnputil \/scan-devices/pnputil \/scan-devices \& pnputil \/delete-driver oem0.inf/'
    mutant other-instance 's/ACPI\\OBG0001\*/ACPI\\*/'
    mutant unload 's/^exit \/b 0/drvload \/u %P%\\agx\\agxkmd-init.inf\r\nexit \/b 0/'
    mutant wait 's/^exit \/b 0/ping -n 11 127.0.0.1 > nul\r\nexit \/b 0/'
    mutant cmd-c-reg 's/^exit \/b 0/cmd \/c "reg.exe add HKLM\\X \/f"\r\nexit \/b 0/'
    mutant echo-amp 's/^exit \/b 0/echo --- x \& reg add HKLM\\X \/f\r\nexit \/b 0/'
    mutant enum-all 's/^pnputil \/enum-devices \/problem/pnputil \/enum-devices/'
fi

[ "$rc" = 0 ] && echo "check_hwrun_cmd3: s1-h2-init3.cmd ok (21 mutants refused)"
exit "$rc"
