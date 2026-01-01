#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Offline: turn TESTSIGNING on (or show it) in a WinPE / Setup medium's BCD store, from this Linux host, with hivexsh.
# Why: a stock ISO tree's BCD has no testsigning element, and WinPE then refuses test-signed kernel drivers at drvload
# (BCD element 0x16000049, BcdLibraryBoolean_AllowPrereleaseSignatures).
# On the carrier carrier the maintainer did the same edit with `bcdedit /store ...\EFI\Microsoft\Boot\BCD /set {default} testsigning on`
# (OpenBoot/tools/winpe/obhid-stick.sh, OWNER-STEPS step 2); this is that edit without a Windows machine.
#
# What it writes: in every OS-loader object of the store (Description\Type = 0x10200003; the stock medium has exactly one,
# {7619dcc9-fafe-11d9-b411-000476eba25f} "Windows Setup"), the key Elements\16000049 with the value Element = REG_BINARY 01,
# the form the store's other boolean elements have (e.g. 26000022 winpe). Nothing else is touched. A backup <bcd>.before-testsigning
# is written next to the store on the first change and never overwritten.
#
# Usage:  bcd-testsigning.sh show <path-to-BCD>     list the loader objects and whether 16000049 is set (read only)
#         bcd-testsigning.sh on   <path-to-BCD>     set it; prints the before/after state; exit 0 only if every loader reads 01 after
# The path is the store file itself, e.g. <carrier volume>/efi/microsoft/boot/bcd (case as on the volume). The volume must be
# mounted read-write for `on` and not be in use by the gadget at that moment.
set -euo pipefail
cmd=${1:-}; bcd=${2:-}
[ -n "$cmd" ] && [ -f "$bcd" ] || { echo "usage: $0 show|on <path-to-BCD>" >&2; exit 2; }
command -v hivexsh >/dev/null || { echo "hivexsh not found (package libhivex-bin)" >&2; exit 2; }
hx() { hivexsh "$@" 2>&1; }

loaders() {
    local g t
    for g in $(printf 'cd \\Objects\nls\n' | hx "$bcd"); do
        t=$(printf 'cd \\Objects\\%s\\Description\nlsval Type\n' "$g" | hx "$bcd" | tr -d '\r\n ')
        [ "$t" = "0x10200003" ] || [ "$t" = "270532611" ] || [ "$t" = "dword:10200003" ] && echo "$g"
    done
    return 0
}

state() { # prints "01", "00", "absent" or the raw text for loader $1
    local out
    out=$(printf 'cd \\Objects\\%s\\Elements\\16000049\nlsval\n' "$1" | hx "$bcd" || true)
    case "$out" in
        *'"Element"=hex(3):01'*) echo 01 ;;
        *'"Element"=hex(3):00'*) echo 00 ;;
        *"Element"*) echo "other: $out" ;;
        *) echo absent ;;
    esac
}

ls_=$(loaders)
[ -n "$ls_" ] || { echo "no OS-loader object (Type 0x10200003) in $bcd: not a store this script edits" >&2; exit 1; }
for g in $ls_; do echo "loader $g testsigning(16000049): $(state "$g")"; done
[ "$cmd" = show ] && exit 0
[ "$cmd" = on ] || { echo "unknown command $cmd" >&2; exit 2; }

[ -e "$bcd.before-testsigning" ] || cp -p "$bcd" "$bcd.before-testsigning"
for g in $ls_; do
    s=$(state "$g")
    [ "$s" = 01 ] && continue
    if [ "$s" = absent ]; then
        printf 'cd \\Objects\\%s\\Elements\nadd 16000049\ncd 16000049\nsetval 1\nElement\nhex:3:01\ncommit\n' "$g" | hivexsh -w "$bcd"
    else
        printf 'cd \\Objects\\%s\\Elements\\16000049\nsetval 1\nElement\nhex:3:01\ncommit\n' "$g" | hivexsh -w "$bcd"
    fi
done
rc=0
for g in $ls_; do s=$(state "$g"); echo "loader $g testsigning(16000049) now: $s"; [ "$s" = 01 ] || rc=1; done
[ $rc = 0 ] && echo "bcd-testsigning: ON in $bcd (backup $bcd.before-testsigning)" || echo "bcd-testsigning: FAILED, restore from $bcd.before-testsigning" >&2
exit $rc
