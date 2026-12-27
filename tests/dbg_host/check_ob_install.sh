#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OB_INSTALL=1 (openboot/Makefile): the switches of an object that is installed for good. The good set is accepted, every lab switch and every wider write setting is refused, the
# services such an object owes cannot be left out, and the monitor of it has no raw writes. A make -n of the config header only, nothing is built.
set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
rc=0
bad() { echo "check_ob_install: $1" >&2; rc=1; }
mk() { make -n -C "$root/openboot" USE_CLANG=1 "$@" build/dbg_cfg.h 2>&1; }
good=(OB_INSTALL=1 OB_PROFILE=release OB_LAB_HOLD=1 OB_HOLD=1 OB_STANDALONE=1 NVME_MED=0 ANS_NATIVE=1 SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_GTS_AUTO=1 CPUPERF_FANS=1 SMC_TELEM=1 WLAN_BOOT=1
      INPUT_SVC=tick OB_TB_DISPLAY=1 AGX_GUEST_DISK_OK=1 MTFW_NONE=1)
out=$(mk "${good[@]}")
grep -q '\*\*\*' <<<"$out" && { echo "$out" | grep '\*\*\*' >&2; bad "the good set is refused"; }
for w in OB_MON_READONLY OB_DCPX OB_DCPX_AUTOMODE TB_SVC_PWR TB_EDGE_P3 CPUPERF_GUARD WLAN_BOOT; do grep -qw "$w" <<<"$out" || bad "the good set does not define $w"; done
grep -qwE 'TB_MON|OB_DCP_FLIP_FAST|DCP_FLIP_WAIT|OB_DCPX_LAB_GOP' <<<"$out" && bad "the good set defines a lab or an excluded switch"
for f in OB_LAB_IMAGE=1 TB_MON=1 TB_USB_MON=1 OB_SIDELOAD_OWN_PIN=1 OB_DCPX_LAB_GOP=1 OB_DCPX_LAB_NOUNMAP=1 OB_DCPX_LAB_E1=1 OB_DCPX_LAB_KEEP_PA=0x1000 KD_VUART=1 AGX_PWRPROBE=1 SMC_TELEM_DUMP=1 CPUPERF_SMC_POKE=1 \
         GUEST_RESET_HOLD=1 OB_SETTINGS_WRITE=1 OB_MON_WRITES=1 NVME_GPT_POLICY=validate OB_STANDALONE=0 CPUPERF_FANS=0 CPUPERF_GTS_AUTO=0 EL2_DRAM_DENY=0; do
    out=$(mk "${good[@]}" "$f")
    grep -q '\*\*\*.*OB_INSTALL=1' <<<"$out" || bad "OB_INSTALL=1 with $f is not refused by the rule"
done
grep -qw OB_MON_READONLY <<<"$(mk)" && bad "the default image has the read-only monitor"
# the mailbox interrupts of the external displays and of the panel, and the battery's capacity rows, are ordinary options the installed object carries by itself
out=$(mk "${good[@]}")
for w in OB_DCPX_IRQ OB_DCP_FLIP_IRQ SMC_TELEM SMC_TELEM_BATT_CAP; do grep -qw "$w" <<<"$out" || bad "the good set does not define $w"; done
# the panel's brightness is for an installed object too, off unless asked for
out=$(mk "${good[@]}" OB_PANEL_BRIGHTNESS=1)
grep -q '\*\*\*' <<<"$out" && bad "OB_INSTALL=1 with OB_PANEL_BRIGHTNESS=1 is refused"
grep -qw OB_PANEL_BRIGHTNESS <<<"$out" || bad "OB_PANEL_BRIGHTNESS=1 defines nothing"
grep -qw OB_PANEL_BRIGHTNESS <<<"$(mk "${good[@]}")" && bad "the brightness is on without its switch"
[ $rc = 0 ] && echo "check_ob_install: PASS"
exit $rc
