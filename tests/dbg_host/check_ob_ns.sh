#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The guest cannot reach OpenBoot's own NVRAM namespace (GUID FD403708-..., ob-*): the settings writer (ob_settings_commit -> nvram_commit -> the NOR
# write module) is reachable from the menu, from the debug monitor and from the EL2 failure panel only, and the guest's UEFI variables are volatile.
#  1. Call graph (source level, comments ignored). The callers of the three writer entries are exactly these functions:
#       nvram_commit       <- bootmac.c:altboot, ob_settings_write.c:ob_settings_commit
#       ob_settings_commit <- uefi_launch.c:ui_settings_write (the menu's writer), dbg/dbg_main.c:cmd_obset (the debug monitor, host side of the link)
#       ui_settings_write  <- ui_model.c:menu_commit (the menu), el2_fail_panel.c:commit_lastfail (the failure panel)
#     A new caller anywhere else, an HVC handler for one, fails.
#  2. No guest-trap file names a writer: el2_*.c except el2_fail_panel.c never mention nvram_commit, ob_settings_commit, ui_settings_write, nor_write_span or the
#     headers ob_settings_write.h, bootmac.h, nvram_build.h.
#  3. The one guest-reachable path (HVC BOOT_FAIL -> the failure panel) writes ob-lastfail and nothing else: el2_fail_panel.c names no OBV_ variable but OBV_LASTFAIL.
#     (A later ob-apple-accept variable must be added to the allow-list of rule 1 as a menu-only function, never to the failure panel.)
#  4. The guest's UEFI variables are volatile: the firmware volume of OpenBootPkg.fdf has no OpenBootNvStoreDxe or FaultTolerantWriteDxe INF and the
#     DSC sets PcdEmuVariableNvModeEnable|TRUE (uefi/notes/volatile-variables.md; uefi/tests/test_firmware.py checks the built volume).
#  5. Self-test: a planted HVC handler calling ob_settings_commit, a guest-trap file that includes the writer header, a failure panel naming another variable,
#     and a firmware volume with the NV store each fail.
# Final line: `check_ob_ns: PASS (...)` or `check_ob_ns: FAIL <reason>`.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"

# callers DIR SYMBOL: file:function of every call (or definition) of SYMBOL in DIR (*.c, dbg/*.c), comments ignored
callers() {
    local d=$1 sym=$2 f
    while IFS= read -r f; do
        sed -E 's@//.*$@@; s@/\*.*\*/@@; /^[ \t]*\*/d; /^[ \t]*\/\*/d' "$f" | awk -v F="${f#"$d"/}" -v S="$sym" '
            /^[A-Za-z_].*\(/ && !/;[ \t]*$/ { fn = $0; sub(/\(.*/, "", fn); sub(/.*[ \t*]/, "", fn) }
            /^}/ { fn = "" }
            $0 ~ ("(^|[^A-Za-z0-9_])" S "[ \t]*\\(") && !($0 ~ "^[A-Za-z_].*[ \t*]" S "[ \t]*\\(") { print F ":" (fn == "" ? "(file scope)" : fn) }'
    done < <(ob_files "$d" '*.c'; ob_files "$d/dbg" '*.c') | sort -u
}

rule1() {
    local d=$1 bad=0 got want sym
    for sym in nvram_commit ob_settings_commit ui_settings_write; do
        case $sym in
            nvram_commit) want='bootmac.c:altboot
ob_settings_write.c:ob_settings_commit' ;;
            ob_settings_commit) want='dbg/dbg_main.c:cmd_obset
uefi_launch.c:ui_settings_write' ;;
            ui_settings_write) want='el2_fail_panel.c:commit_lastfail
ui_model.c:menu_commit' ;;
        esac
        got=$(callers "$d" "$sym")
        if [ "$got" != "$(sort <<<"$want")" ]; then
            echo "$sym is called from:" >&2; echo "$got" | sed 's/^/    /' >&2
            echo "check_ob_ns: rule 1: the callers of $sym are not the allow-list" >&2
            bad=1
        fi
    done
    return $bad
}

rule2() {
    local d=$1 f bad=0
    while IFS= read -r f; do
        [ "$(basename "$f")" = el2_fail_panel.c ] && continue
        if sed -E 's@//.*$@@; s@/\*.*\*/@@; /^[ \t]*\*/d; /^[ \t]*\/\*/d' "$f" | grep -nE 'nvram_commit|ob_settings_commit|ui_settings_write|nor_write_span|ob_settings_write\.h|bootmac\.h|nvram_build\.h' >&2; then
            echo "check_ob_ns: rule 2: $(basename "$f") is guest-facing EL2 code and names a settings writer" >&2
            bad=1
        fi
    done < <(ob_files "$d" 'el2_*.c' 'el2_*.h')
    return $bad
}

rule3() {
    local f=$1 vars
    [ -f "$f" ] || { echo "check_ob_ns: rule 3: no $f" >&2; return 1; }
    vars=$(sed -E 's@//.*$@@; s@/\*.*\*/@@; /^[ \t]*\*/d; /^[ \t]*\/\*/d' "$f" | grep -oE 'OBV_[A-Z_]+' | sort -u | tr '\n' ' ')
    case $vars in
        "OBV_LASTFAIL ") return 0 ;;
        *) echo "check_ob_ns: rule 3: the failure panel names '$vars', only OBV_LASTFAIL is allowed" >&2; return 1 ;;
    esac
}

rule4() {
    local fdf=$1 dsc=$2
    [ -f "$fdf" ] && [ -f "$dsc" ] || { echo "check_ob_ns: rule 4: no fdf or dsc" >&2; return 1; }
    if grep -vE '^[[:space:]]*#' "$fdf" | grep -qE 'OpenBootNvStoreDxe|FaultTolerantWriteDxe'; then
        echo "check_ob_ns: rule 4: the firmware volume carries an NV store driver (the guest could persist variables)" >&2; return 1
    fi
    grep -vE '^[[:space:]]*#' "$dsc" | grep -qE 'PcdEmuVariableNvModeEnable\|TRUE' ||
        { echo "check_ob_ns: rule 4: PcdEmuVariableNvModeEnable|TRUE is not set" >&2; return 1; }
}

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
src=$root/openboot/src
fdf=$root/uefi/OpenBootPkg/OpenBootPkg.fdf
dsc=$root/uefi/OpenBootPkg/OpenBootPkg.dsc
fail=0
reason=""
failed() { fail=1; reason+="${reason:+, }$1"; }

selftest() {
    local ok=0 n=0
    # the real tree passes (counted by the main run below); plants must fail
    mkdir -p "$tmp/p1" "$tmp/p2" "$tmp/p3"
    cp -r "$src"/. "$tmp/p1/" 2>/dev/null
    printf '\nstatic void guest_hvc_nv(struct el2_frame *f)\n{\n    struct nvb_var v = {0};\n    ob_settings_commit(&v, 1, 0, true, 0, 0);\n}\n' >>"$tmp/p1/el2_guest.c"
    rule1 "$tmp/p1" 2>/dev/null && echo "self-test: a planted HVC handler calling ob_settings_commit was not rejected by rule 1" >&2 || ok=$((ok + 1))
    rule2 "$tmp/p1" 2>/dev/null && echo "self-test: a planted HVC handler calling ob_settings_commit was not rejected by rule 2" >&2 || ok=$((ok + 1))
    cp -r "$src"/. "$tmp/p2/" 2>/dev/null
    sed -i '0,/#include/s//#include "ob_settings_write.h"\n#include/' "$tmp/p2/el2_vcpu.c"
    rule2 "$tmp/p2" 2>/dev/null && echo "self-test: a guest-trap file including ob_settings_write.h was not rejected" >&2 || ok=$((ok + 1))
    cp "$src/el2_fail_panel.c" "$tmp/p3/el2_fail_panel.c"; printf '\nstatic const int planted = OBV_HOLD;\n' >>"$tmp/p3/el2_fail_panel.c"
    rule3 "$tmp/p3/el2_fail_panel.c" 2>/dev/null && echo "self-test: a failure panel naming OBV_HOLD was not rejected" >&2 || ok=$((ok + 1))
    sed 's@^\( *\)#\? *INF MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf@\1INF OpenBootPkg/Drivers/OpenBootNvStoreDxe/OpenBootNvStoreDxe.inf\n&@' "$fdf" >"$tmp/nv.fdf"
    cmp -s "$tmp/nv.fdf" "$fdf" && echo "self-test: the planted fdf equals the real one" >&2 || { rule4 "$tmp/nv.fdf" "$dsc" 2>/dev/null && echo "self-test: an FV with the NV store was not rejected" >&2 || ok=$((ok + 1)); }
    sed 's/PcdEmuVariableNvModeEnable|TRUE/PcdEmuVariableNvModeEnable|FALSE/' "$dsc" >"$tmp/nv.dsc"
    rule4 "$fdf" "$tmp/nv.dsc" 2>/dev/null && echo "self-test: PcdEmuVariableNvModeEnable FALSE was not rejected" >&2 || ok=$((ok + 1))
    echo "self-test: $ok/6 fail as expected"
    [ "$ok" = 6 ]
}

selftest || failed "self-test"
ob_scan_count check_ob_ns src-c "$(ob_files "$src" '*.c' | wc -l)"
ob_scan_count check_ob_ns dbg-c "$(ob_files "$src/dbg" '*.c' | wc -l)"
ob_scan_count check_ob_ns el2-guest "$(ob_files "$src" 'el2_*.c' 'el2_*.h' | wc -l)"
rule1 "$src" || failed "rule 1"
rule2 "$src" || failed "rule 2"
rule3 "$src/el2_fail_panel.c" || failed "rule 3"
rule4 "$fdf" "$dsc" || failed "rule 4"

if [ "$fail" = 1 ]; then echo "check_ob_ns: FAIL $reason"; exit 1; fi
echo "check_ob_ns: PASS (callers, guest-trap files, failure panel, volatile guest variables)"
