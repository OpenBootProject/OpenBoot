#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The KC/arex start path (`monitor nvme start`, NVME_S1_KC_START=1 builds) is a deliberate bypass of the bringup
# BOOT_STATUS precheck, and only that. This check pins what the flag may not weaken or reach:
#  1. nvme_s1_bringup's gate: the `p.boot9 != NVME_S1_BOOT_STATUS_OK` check stays in the function, still under
#     `#ifndef NVME_PROBE_ONLY`, and no NVME_S1_KC_START condition appears anywhere in nvme_s1_bringup's body —
#     the KC flag cannot weaken the normal boot-status gate.
#  2. No launch path from the KC code: uefi_launch / uefi_prepare / boot_macos appear nowhere in nvme_s1.c;
#     `nvme start` posts DBG_CMD_NVME_S1_KC_START (a mailbox post, like every other monitor command) and
#     dbg_mon.c gains no EL2 call (check_boundary.sh enforces the debug-core boundary on every build).
#  3. The serving rule: dbg_cmd_allowed admits DBG_CMD_NVME_S1_KC_START in DBG_STAGE_PARKED only, and the parked
#     halting loop (nvme_s1_halt) is what serves it — no other stage or park can run the sequence.
#  4. The Makefile: NVME_S1_KC_START=1 is refused without NVME_S1_HALT=1 and in any build with NVME_NO_WRITE=0
#     (a KC start image is a parked, read-only halting build), and defines the flag for the units otherwise.
#  5. When KC_IMAGE names a built image, the command's stable strings are in it exactly once each and the
#     build-without-flag refusal string is not.
# Final line: `check_nvme_kc_gate: ok` or `check_nvme_kc_gate: FAIL <reason>`.
# Usage: check_nvme_kc_gate.sh   (KC_IMAGE=path names a built openboot.bin for rule 5)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
s1=$root/openboot/src/nvme_s1.c
mon=$root/openboot/src/dbg/dbg_mon.c
mb=$root/openboot/src/dbg/dbg_mbox.c
main=$root/openboot/src/dbg/dbg_main.c
mk=$root/openboot/Makefile
fail() { echo "check_nvme_kc_gate: FAIL $1" >&2; exit 1; }

# 1. the bringup gate, as a body of its own
awk '/^bool nvme_s1_bringup\(void\)/,/^}/' "$s1" > /tmp/kc_bringup.$$ || fail "awk on $s1"
grep -q 'p\.boot9 != NVME_S1_BOOT_STATUS_OK' /tmp/kc_bringup.$$ || fail "nvme_s1_bringup lost the BOOT_STATUS precheck"
grep -q '#ifndef NVME_PROBE_ONLY' /tmp/kc_bringup.$$ || fail "nvme_s1_bringup's precheck left its NVME_PROBE_ONLY guard"
! grep -q 'NVME_S1_KC_START' /tmp/kc_bringup.$$ || fail "nvme_s1_bringup is conditioned on NVME_S1_KC_START (the gate is weakened)"
grep -q 'return s1_start_tail();' /tmp/kc_bringup.$$ || fail "nvme_s1_bringup no longer runs the shared init/Identify/GPT tail"
rm -f /tmp/kc_bringup.$$

# 2. no launch path from the KC code; the debug side only posts
! grep -qE 'uefi_launch|uefi_prepare|boot_macos' "$s1" || fail "nvme_s1.c names a launch path"
awk '/^static int cmd_nvme_start\(/,/^}/' "$mon" > /tmp/kc_start.$$ || fail "awk on $mon"
grep -q 'DBG_CMD_NVME_S1_KC_START' /tmp/kc_start.$$ || fail "cmd_nvme_start does not post DBG_CMD_NVME_S1_KC_START"
! grep -qE 'uefi_launch|uefi_prepare|boot_macos' /tmp/kc_start.$$ || fail "cmd_nvme_start names a launch path"
rm -f /tmp/kc_start.$$
grep -q 'DBG_CMD_NVME_S1_KC_START' "$main" || fail "dbg_main.c does not serve DBG_CMD_NVME_S1_KC_START"

# 3. the serving rule
grep -q 'if (cmd == DBG_CMD_NVME_S1_KC_START)' "$mb" || fail "dbg_cmd_allowed has no KC exception"
grep -q 'return stage == DBG_STAGE_PARKED;' "$mb" || fail "dbg_cmd_allowed does not limit the KC start to PARKED"
grep -q 'dbg_mbox_service();' "$s1" || fail "nvme_s1_halt's parked loop does not serve the mailbox"

# 4. the Makefile gates (static text + a functional refusal)
grep -q 'NVME_S1_KC_START=1 needs NVME_S1_HALT=1' "$mk" || fail "the Makefile no longer requires NVME_S1_HALT for NVME_S1_KC_START"
grep -q 'NVME_S1_KC_START=1 is a NO_WRITE build' "$mk" || fail "the Makefile no longer refuses a write KC build"
grep -q 'DBG_CFG += NVME_S1_KC_START' "$mk" || fail "the Makefile no longer defines the flag"
if make -s -C "$root/openboot" USE_CLANG=1 NVME_S1_KC_START=1 build/dbg_cfg.h >/dev/null 2>&1; then
    fail "make accepted NVME_S1_KC_START=1 without NVME_S1_HALT=1"
fi
if make -s -C "$root/openboot" USE_CLANG=1 NVME_S1_KC_START=1 NVME_S1_HALT=1 NVME_NO_WRITE=0 NVME_WRITE_GATE=check build/dbg_cfg.h >/dev/null 2>&1; then
    fail "make accepted a write build with NVME_S1_KC_START=1"
fi

# 5. the built image, when named
if [ -n "${KC_IMAGE:-}" ]; then
    [ -f "$KC_IMAGE" ] || fail "KC_IMAGE $KC_IMAGE does not exist"
    for s in 'nvme-kc: start boot9=' 'nvme-kc: init result: up' 'nvme-kc: init result: failed' \
             'nvme-kc: stop (guarded read fault' 'nvme-kc: refused (already tried'; do
        n=$(grep -aoF "$s" "$KC_IMAGE" | wc -l)
        [ "$n" = 1 ] || fail "'$s' x$n in $KC_IMAGE, expect 1"
    done
    ! grep -aqF 'nvme-kc: refused (built without NVME_S1_KC_START)' "$KC_IMAGE" \
        || fail "the flag image carries the without-flag refusal"
fi

# 6. the daily KC's boot start (NVME_KC_BOOT_START, the one other condition the bringup gate may carry): only the pure KC-layout decision, still before
#    the shared tail, and the Makefile refuses it outside a mediator build
awk '/^bool nvme_s1_bringup\(void\)/,/^}/' "$s1" > /tmp/kc_bringup.$$ || fail "awk on $s1"
if grep -q 'NVME_KC_BOOT_START' /tmp/kc_bringup.$$; then
    grep -q 'if (nvme_s1_kc_boot_start((u64)_vectors_start != (u64)_base, p.boot9)) {' /tmp/kc_bringup.$$ \
        || fail "nvme_s1_bringup's NVME_KC_BOOT_START branch is not the pure KC-layout decision"
    [ "$(grep -c 'return s1_start_tail();' /tmp/kc_bringup.$$)" = 2 ] || fail "nvme_s1_bringup's KC boot branch runs something else than the shared tail"
fi
rm -f /tmp/kc_bringup.$$
grep -q 'NVME_KC_BOOT_START=1 needs NVME_MED=1' "$mk" || fail "the Makefile no longer requires NVME_MED for NVME_KC_BOOT_START"
if make -s -C "$root/openboot" USE_CLANG=1 NVME_KC_BOOT_START=1 build/dbg_cfg.h >/dev/null 2>&1; then
    fail "make accepted NVME_KC_BOOT_START=1 without NVME_MED=1"
fi

echo "check_nvme_kc_gate: ok"
