#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The guest command files of stream C's hardware gates (task C-HWQ; hw-run guest-cmd --cmd win/input/obhid/hwrun/<name>.cmd):
# load.cmd (H2, H4), idle.cmd (H2, the 10-minute idle of Q-G1-B) and type.cmd (H3, attended). hw-run does not scan a command
# file (main's docs/hw-runs-standard.md, "Guest command files"), so this check is where their limits are pinned:
#   - each file starts with @echo off, sets P from %1 (the carrier's volume the wrapper passes) and ends with exit /b 0;
#   - it loads obhid only by drvload of %P%\obhid\obhid.inf, after a check that the package is there (exit /b 3 if not);
#   - every line is on a per-file allow list of exact shapes (no deny list: it missed bcdedit.exe, path-qualified names, del/q,
#     powershell, wmic, cmd /c); the files hold reads, the one drvload, waits and set /p only;
#   - idle.cmd waits 600 s with the ping pattern of hw-run's own bench file; type.cmd reads two lines with set /p only after the
#     drvload and a 10 s wait, and says TYPE NOW on the console (>con) when it is ready.
# Self-test: the same rules are run on broken copies, each of which must be refused.
set -u
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
dir=$top/win/input/obhid/hwrun
rc=0
bad() { echo "check_hwrun_cmd: FAIL: $*" >&2; rc=1; }

# check_file <file> <kind>: prints one problem per line, nothing when the file is good
check_file() {
    local f=$1 kind=$2 body first last
    [ -f "$f" ] || { echo "$f missing"; return; }
    body=$(tr -d '\r' < "$f" | grep -v -iE '^[[:space:]]*rem( |$)')
    first=$(printf '%s\n' "$body" | grep -m1 .)
    last=$(printf '%s\n' "$body" | grep . | tail -n1)
    [ "$first" = "@echo off" ] || echo "$f: first command is '$first', want @echo off"
    [ "$last" = "exit /b 0" ] || echo "$f: last command is '$last', want exit /b 0"
    printf '%s\n' "$body" | grep -qx 'set P=%1' || echo "$f: no 'set P=%1'"
    printf '%s\n' "$body" | grep -qF 'if not exist %P%\obhid\obhid.inf (echo NO-OBHID-PACKAGE at %P%\obhid& exit /b 3)' \
        || echo "$f: no package check before the drvload"
    [ "$(printf '%s\n' "$body" | grep -ciE '(^|[&|(][[:space:]]*)drvload[[:space:]]')" = 1 ] || echo "$f: not exactly one drvload command"
    printf '%s\n' "$body" | grep -qx 'drvload %P%\\obhid\\obhid.inf' || echo "$f: the drvload is not of %P%\\obhid\\obhid.inf"
    # Allow list: every line must have one of these exact shapes (anything else is refused: a deny list of command words misses
    # bcdedit.exe, a path before the name, del/q, powershell, wmic, cmd /c "reg.exe ..." and so on).
    local line txt
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        case $line in
        '@echo off'|'set P=%1'|'exit /b 0') continue ;;
        'if not exist %P%\obhid\obhid.inf (echo NO-OBHID-PACKAGE at %P%\obhid& exit /b 3)') continue ;;
        'echo --- drvload %P%\obhid\obhid.inf'|'drvload %P%\obhid\obhid.inf') continue ;;
        'echo --- drvload rc=%ERRORLEVEL%'|'echo --- pnputil rc=%ERRORLEVEL%') continue ;;
        'echo typed1: [%T1%]'|'echo typed2: [%T2%]') [ "$kind" = type ] && continue ;;
        'set T1='|'set T2='|'set /p T1='|'set /p T2='|'echo TYPE NOW>con'|'ping -n 11 127.0.0.1 > nul')
            [ "$kind" = type ] && continue ;;
        'pnputil /enum-devices /class HIDClass') [ "$kind" = load ] && continue ;;
        'ping -n 601 127.0.0.1 > nul') [ "$kind" = idle ] && continue ;;
        'echo --- '*)
            txt=${line#echo --- }
            case $txt in *[\&\|\<\>\^%]*) ;; *) continue ;; esac ;;
        esac
        echo "$f: line not on the allow list for $kind.cmd: '$line'"
    done <<EOF2
$body
EOF2
    case $kind in
    load)
        printf '%s\n' "$body" | grep -qiE 'set /p|ping ' && echo "$f: load.cmd waits or reads input"
        ;;
    idle)
        printf '%s\n' "$body" | grep -qx 'ping -n 601 127.0.0.1 > nul' || echo "$f: no 600 s wait 'ping -n 601 127.0.0.1 > nul'"
        printf '%s\n' "$body" | grep -qi 'set /p' && echo "$f: idle.cmd reads input"
        ;;
    type)
        local nd np nw
        nd=$(printf '%s\n' "$body" | grep -n -m1 -iE '^drvload ' | cut -d: -f1)
        nw=$(printf '%s\n' "$body" | grep -n -m1 -xF 'ping -n 11 127.0.0.1 > nul' | cut -d: -f1)
        np=$(printf '%s\n' "$body" | grep -n -m1 -i 'set /p' | cut -d: -f1)
        [ "$(printf '%s\n' "$body" | grep -ci '^set /p T[12]=$')" = 2 ] || echo "$f: not two 'set /p T1=' / 'set /p T2=' lines"
        printf '%s\n' "$body" | grep -qxF 'echo TYPE NOW>con' || echo "$f: no 'echo TYPE NOW>con'"
        [ -n "$nd" ] && [ -n "$nw" ] && [ -n "$np" ] && [ "$nd" -lt "$nw" ] && [ "$nw" -lt "$np" ] \
            || echo "$f: set /p does not come after the drvload and the 10 s wait"
        printf '%s\n' "$body" | grep -qxF 'echo typed1: [%T1%]' || echo "$f: no 'echo typed1: [%T1%]'"
        printf '%s\n' "$body" | grep -qxF 'echo typed2: [%T2%]' || echo "$f: no 'echo typed2: [%T2%]'"
        ;;
    esac
}

for k in load idle type; do
    out=$(check_file "$dir/$k.cmd" "$k")
    [ -z "$out" ] || bad "$out"
done
n=$(ls "$dir"/*.cmd 2>/dev/null | wc -l)
[ "$n" = 3 ] || bad "$dir holds $n .cmd files, want exactly load.cmd, idle.cmd, type.cmd"

# Self-test: a broken copy of a good file must be refused (only when the real files passed: a mutant of a bad file proves nothing).
if [ "$rc" = 0 ]; then
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    # mutant <kind> <name> <sed expression>: the copy of <kind>.cmd edited by the expression must give a problem
    mutant() {
        sed -e "$3" "$dir/$1.cmd" > "$tmp/$1.cmd"
        cmp -s "$dir/$1.cmd" "$tmp/$1.cmd" && { bad "self-test $2: the edit changed nothing"; return; }
        [ -n "$(check_file "$tmp/$1.cmd" "$1")" ] || bad "self-test $2 was accepted"
    }
    mutant load bcdedit 's/^exit \/b 0/bcdedit \/set testsigning on\r\nexit \/b 0/'
    mutant load diskpart 's/^exit \/b 0/echo list disk | diskpart\r\nexit \/b 0/'
    mutant load reg-add 's/^exit \/b 0/reg add HKLM\\X \/f\r\nexit \/b 0/'
    mutant load redirect 's/^exit \/b 0/echo x > %P%\\obhid\\x.txt\r\nexit \/b 0/'
    mutant load no-exit '/^exit \/b 0/d'
    mutant load exit-1 's/^exit \/b 0/exit \/b 1/'
    mutant load no-check '/NO-OBHID-PACKAGE/d'
    mutant load other-inf 's/^drvload %P%\\obhid\\obhid.inf/drvload %P%\\obans\\obans.inf/'
    mutant load two-drvload 's/^drvload \(.*\)/drvload \1\r\ndrvload \1/'
    mutant load add-driver 's/^exit \/b 0/pnputil \/add-driver %P%\\obhid\\obhid.inf \/install\r\nexit \/b 0/'
    mutant load bcdedit-exe 's/^exit \/b 0/bcdedit.exe \/set testsigning on\r\nexit \/b 0/'
    mutant load bcdedit-path 's/^exit \/b 0/X:\\windows\\system32\\bcdedit \/set testsigning on\r\nexit \/b 0/'
    mutant load del-q 's/^exit \/b 0/del\/q %P%\\obhid\\obhid.sys\r\nexit \/b 0/'
    mutant load powershell 's/^exit \/b 0/powershell -c Remove-Item x\r\nexit \/b 0/'
    mutant load wmic 's/^exit \/b 0/wmic os get caption\r\nexit \/b 0/'
    mutant load cmd-c-reg 's/^exit \/b 0/cmd \/c "reg.exe add HKLM\\X \/f"\r\nexit \/b 0/'
    mutant load echo-amp 's/^exit \/b 0/echo --- x \& reg add HKLM\\X \/f\r\nexit \/b 0/'
    mutant idle pnputil-in-idle 's/^exit \/b 0/pnputil \/enum-devices \/class HIDClass\r\nexit \/b 0/'
    mutant idle no-wait '/^ping -n 601/d'
    mutant type wait-first '/^ping -n 11 /d'
    mutant type no-type-now '/TYPE NOW/d'
    mutant type one-line '/^set \/p T2=/d'
    mutant type no-echo '/typed1:/d'
fi

[ "$rc" = 0 ] && echo "check_hwrun_cmd: 3 guest command files ok (23 mutants refused)"
exit $rc
