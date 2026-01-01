#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The ANS coprocessor's RTKit mailbox has no servicer between an early vANS bring-up (the unattended and the menu internal start prepare the
# window before the launch) and the guest's first EL2 tick. The boot core serves it meanwhile: in the settle wait, once more right before the
# jump (both the unattended and the menu start end in uefi_launch), and from the main loop where the image can sit after a refused start.
# The host tests drive the settle loop and the range verdict with fakes; this checks that uefi_launch.c and the main loop are wired to them.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../openboot/src
fail=0
bad() { echo "check_ans_service: $1" >&2; fail=1; }
ul=$src/uefi_launch.c
line() { grep -n -m1 -F -- "$2" "$1" | cut -d: -f1; }
# 1. the settle wait is given the service
grep -qF 'input_settle(INPUT_SETTLE_MS, uefi_ans_service)' "$ul" || bad "uefi_launch does not pass uefi_ans_service to input_settle"
grep -qF 'ops->service(ops->ctx)' "$src/input_ring.c" || bad "input_settle_loop does not call its service hook"
# 2. right before the jump: after the log sync (which takes time), before g_launched and the launch
sync=$(line "$ul" 'lifeline_disk_sync(0);')
last=$(line "$ul" 'g_launched = true;')
if [ -z "$sync" ] || [ -z "$last" ]; then
    bad "cannot find the log sync and g_launched in uefi_launch"
else
    n=$(awk -v a="$sync" -v b="$last" 'NR > a && NR < b && /^    uefi_ans_service\(\);/' "$ul" | wc -l)
    [ "$n" -eq 1 ] || bad "no uefi_ans_service(); between lifeline_disk_sync(0) and g_launched = true in uefi_launch"
fi
# 3. both starts end in uefi_launch, and nothing else launches the guest
grep -qF 'rc = uefi_launch(OB_FD_BASE' "$ul" || bad "menu_launch no longer ends in uefi_launch"
grep -qF 'return uefi_launch(OB_FD_BASE' "$ul" || bad "auto_launch no longer ends in uefi_launch"
n=$(grep -rn 'el2_guest_launch_uefi(' "$src" --include=*.c | grep -v 'el2_guest.c' | wc -l)
[ "$n" -eq 1 ] || bad "el2_guest_launch_uefi is called from $n places outside el2_guest.c, not just uefi_launch"
# 4. the main loop (where a refused start leaves the boot core) serves it
grep -qF 'uefi_ans_service();' "$src/dbg/dbg_main.c" || bad "dbg_main_loop does not call uefi_ans_service()"
# 5. the range comparison runs at both prepares: before the hand-over and after it (the third prepare), through one function
n=$(grep -cF 'int rc = win_ranges_refuse();' "$ul")
[ "$n" -eq 2 ] || bad "win_ranges_refuse() is not called at both prepares in uefi_launch ($n calls)"
h=$(line "$ul" 'hand_over_usb_ports(fd_base, fd_size, entry, fv_base, fv_size, mode_word);')
c2=$(awk '/int rc = win_ranges_refuse\(\);/ { print NR }' "$ul" | tail -1)
[ -n "$h" ] && [ -n "$c2" ] && [ "$c2" -gt "$h" ] || bad "no range comparison after the USB hand-over"
[ "$fail" -eq 0 ] && echo "check_ans_service: PASS"
exit "$fail"
