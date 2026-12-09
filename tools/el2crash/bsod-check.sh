#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Is the Windows guest on the M5 bugchecked? Read-only, over EL2 (OBLink), a few seconds.
# Use it the moment ssh to the guest fails or stops answering during a Windows run: never wait on ssh timeouts.
# Exit 2 + "BUGCHECK code p1 p2 p3 p4" (+ the symbol of p4 and the frozen pc) = bugchecked: save the state (el2crash.py crash --out DIR),
# then reboot (ssh m1 'sudo -n ~/macvdmtool/macvdmtool reboot'; hw-run wait-hold; check `ms` shows a fresh boot). Exit 0 = no bugcheck recorded.
# Exit 1 = no answer (no guest running, the link is down, or the module walk failed): look at `ms`.
# Needs oblinkd on the M1; the ssh port forward is made here if it is missing.
set -u
here=$(cd "$(dirname "$0")" && pwd)
pgrep -f "ssh -f -N -L 17766:127.0.0.1:7766" >/dev/null || ssh -f -N -L 17766:127.0.0.1:7766 m1
export EL2CRASH_LINK=oblink OBLINK_CTL=127.0.0.1:17766
out=$(timeout 120 python3 "$here/el2crash.py" bugcheck 2>/dev/null); rc=$?
echo "$out"
if [ $rc -eq 2 ]; then
    p4=$(echo "$out" | awk '/^BUGCHECK/{print $6}')
    timeout 60 python3 "$here/el2crash.py" sym "$p4" 2>/dev/null | sed 's/^/p4: /'
    pc=$(timeout 60 python3 "$here/el2crash.py" regs 2>/dev/null | sed -n 's/.*guest: pc=\(0x[0-9a-f]*\).*/\1/p' | head -1)
    [ -n "$pc" ] && timeout 60 python3 "$here/el2crash.py" sym "$pc" 2>/dev/null | sed 's/^/frozen pc: /'
fi
exit $rc
