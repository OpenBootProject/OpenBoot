#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# A NATIVE_KIS image must not let the main core reach dart-rsm or the RSM header: a dark boot (no cable) never starts the debug core, so if every caller of the two
# programming entry points is an object of dbg/ (the debug core), a dark boot cannot touch them. NATIVE_DARK_OBJS lists the objects of the link; the Makefile runs this on
# every NATIVE_KIS=1 link of the raw ELF and deletes the bootable artifacts when it fails. Without NATIVE_DARK_OBJS there is nothing to look at (`make test` runs every
# check_*.sh), and test_check_native_dark.sh is what proves this script fails on a main-core caller.
set -euo pipefail
nm=${LLVM_NM:-llvm-nm}
symbols="dbg_rsmdart_program dbg_rsmdart_publish"
objs=${NATIVE_DARK_OBJS:-}

if [ -z "$objs" ]; then
    echo "check_native_dark: SKIP (no NATIVE_DARK_OBJS)"
    exit 0
fi
n=0
bad=0
callers=0
for o in $objs; do
    case "$o" in *.o) ;; *) continue ;; esac
    [ -f "$o" ] || { echo "check_native_dark: no object $o" >&2; exit 1; }
    undef=$("$nm" --undefined-only --just-symbol-name "$o") || { echo "check_native_dark: $nm failed on $o" >&2; exit 1; }
    n=$((n + 1))
    for s in $symbols; do
        if grep -qx "$s" <<<"$undef"; then
            callers=$((callers + 1))
            case "$o" in
            */dbg/*) ;; # the debug core
            *)
                echo "check_native_dark: $o (not a dbg/ object) calls $s" >&2
                bad=1
                ;;
            esac
        fi
    done
done
[ "$bad" = 0 ] || exit 1
echo "check_native_dark: PASS ($n objects, $callers dbg/ callers of dart-rsm)"
