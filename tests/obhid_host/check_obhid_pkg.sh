#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds obhid.sys (release and debug) with tools/win/build-obhid.sh and checks the images: PE32+ ARM64, native
# subsystem, imports, signature, and that the test-input code is in the debug build only. build-obhid.sh exits 2
# with "no catalog route" when there is no way to make obhid.cat on Linux; that is reported, not a failure.
# Needs the WDK cache (tools/win/fetch-wdk.sh) and osslsigncode (OBHID_TOOLS, see build-obhid.sh).
set -euo pipefail

top=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

if [ -n "${OBHID_TOOLS:-}" ]; then
    PATH=$OBHID_TOOLS/usr/bin:$PATH
    LD_LIBRARY_PATH=$(echo "$OBHID_TOOLS"/usr/lib/*-linux-gnu | tr ' ' ':')${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
    export LD_LIBRARY_PATH
fi

. "$top/tools/winpe/obhid-inf-lib.sh"
fail() { echo "check_obhid_pkg: FAIL: $*" >&2; exit 1; }
catalog=

for mode in release debug; do
    dir=$tmp/$mode
    rc=0
    bash "$top/tools/win/build-obhid.sh" "$mode" "$dir" >"$tmp/$mode.log" 2>&1 || rc=$?
    if [ "$rc" = 2 ] && grep -q "no catalog route" "$tmp/$mode.log"; then
        catalog=none
    elif [ "$rc" = 0 ]; then
        [ -s "$dir/obhid.cat" ] || fail "$mode: build ok but no obhid.cat"
        catalog=present
    else
        cat "$tmp/$mode.log" >&2
        fail "$mode: build-obhid.sh exit $rc"
    fi

    probs=$(obhid_inf_problems "$dir/obhid.inf")
    [ -z "$probs" ] || fail "$mode: obhid.inf: $probs"

    sys=$dir/obhid.sys
    hdr=$(llvm-readobj --file-headers "$sys")
    grep -q "IMAGE_FILE_MACHINE_ARM64" <<<"$hdr" || fail "$mode: not an ARM64 image"
    grep -q "IMAGE_SUBSYSTEM_NATIVE" <<<"$hdr" || fail "$mode: subsystem is not native"
    [ "$(head -c 2 "$sys")" = MZ ] || fail "$mode: not a PE file"
    imports=$(llvm-readobj --coff-imports "$sys" | sed -n 's/^ *Name: //p' | sort -u | tr '\n' ' ')
    for i in $imports; do
        case ${i,,} in ntoskrnl.exe|hal.dll|wdfldr.sys) ;; *) fail "$mode: unexpected import $i" ;; esac
    done
    [ -n "$imports" ] || fail "$mode: no imports found"

    ver=$(osslsigncode verify -in "$sys" 2>&1 || true)
    grep -q "Subject: /CN=obhid-test" <<<"$ver" || fail "$mode: no obhid-test signature"
    grep -q "Current message digest *: \(.*\)" <<<"$ver" || fail "$mode: no signature digest"
    [ "$(sed -n 's/^Current message digest *: //p' <<<"$ver")" = "$(sed -n 's/^Calculated message digest *: //p' <<<"$ver")" ] ||
        fail "$mode: signature digest does not match the image"

    inj=$(grep -c -i -E 'obhid_inject|obhid_probe|obhid_core_route_inj|OBHID_TEST' "$dir/obhid.map" || true)
    if [ "$mode" = release ]; then
        [ "$inj" = 0 ] || fail "release image carries the test-input code"
        ! strings -a "$sys" | grep -q -i -E 'obhid_inj|OBHID_TEST' || fail "release image carries a test-input string"
    else
        [ "$inj" != 0 ] || fail "debug image lacks the test-input code"
    fi
done

echo "check_obhid_pkg: release and debug obhid.sys ok (PE ARM64 native, imports $imports, signed), catalog: $catalog"
