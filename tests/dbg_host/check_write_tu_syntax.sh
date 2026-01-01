#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The write-enabled translation units (nvme_med_io.c, nvme_med_gpt.c, el2_nvme_med.c) are compiled only here and in host tests: no tool links a write image.
# This check runs clang -fsyntax-only on each of them with the firmware's own compile command, as a write build (-UNVME_NO_WRITE,
# NVME_WRITE_GATE_ID) and then also with -DNVME_GPT_VALIDATE: 3 units x 2 policies. It writes no object and no image; openboot/build/ must be unchanged.
# The firmware's build/dbg_cfg.h says NVME_NO_WRITE 1, and dbg/dbg_config.h would include it after the command line: DBG_CONFIG_H is predefined so
# that header stays out and the command line alone decides.
# Final line: `check_write_tu_syntax: PASS (6 units)`.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
snap() { find "$root/openboot/build" -type f -printf '%p %s %T@\n' 2>/dev/null | sort | sha256sum; }
before=$(snap)
units=(nvme_med_io nvme_med_gpt el2_nvme_med)
n=0
for u in "${units[@]}"; do
    line=$(env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -B -C "$root/openboot" USE_CLANG=1 NVME_MED=1 "build/$u.o" 2>/dev/null |
        grep -E "^[^ ]*clang[^ ]* .*src/$u\\.c" | head -n 1)
    [ -n "$line" ] || { echo "check_write_tu_syntax: FAIL no compile command for $u.c"; exit 1; }
    eval "a=($line)"
    args=(); skip=0
    for t in "${a[@]}"; do
        if [ "$skip" = 1 ]; then skip=0; continue; fi
        case $t in
            -MMD|-MP|-c) ;;
            -MF|-MQ|-o) skip=1 ;;
            *) args+=("$t") ;;
        esac
    done
    for pol in refuse validate; do
        extra=()
        [ "$pol" = validate ] && extra=(-DNVME_GPT_VALIDATE)
        (cd "$root/openboot" && "${args[@]}" -fsyntax-only -DDBG_CONFIG_H -DNVME_MED -UNVME_NO_WRITE '-DNVME_WRITE_GATE_ID="syntax-only"' "${extra[@]}") >"$tmp/$u.$pol.log" 2>&1 ||
            { cat "$tmp/$u.$pol.log"; echo "check_write_tu_syntax: FAIL $u.c ($pol)"; exit 1; }
        n=$((n + 1))
    done
done
[ "$(snap)" = "$before" ] || { echo "check_write_tu_syntax: FAIL openboot/build/ changed"; exit 1; }
echo "check_write_tu_syntax: PASS ($n units)"
