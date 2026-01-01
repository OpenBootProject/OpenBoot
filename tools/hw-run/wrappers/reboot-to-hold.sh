#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Reboot the target machine by VDM; the way back to the OpenBoot hold is watched by events, not slept (replaces 2026-11-17-gpu-real/vdmreboot.sh, 40 s of stable port by a 2 s poll of ioreg).
#   1. hw-run vdm-reboot                 ONE command, the same path as every VDM of hw-run (2026-11-18): the internal Windows must not answer (192.0.2.1:22: then the target machine runs an OS and nothing is sent, exit 3),
#                                        the debug host agent's port gate (Port-USB-C@1 attached, ConnectionCount unchanged for 45 s = hw-run's HOLD_QUIET: it also settles a Windows shutdown, a port change restarts it),
#                                        the record of the pre-VDM state (ioreg of the port and hpm0, the last 60 s of port events, the kernel's UVDM log, the tool's whole output with its Status line) in
#                                        <hw dir>/vdm-reboots/<UTC>-<pid>/{result.json,hw-run.log,vdm-1-1.txt}, then `macvdmtool reboot`. The gate is always applied: the old SETTLE=0 switch (no gate) is gone, a VDM within a
#                                        second of the target machine's re-attach is what broke the debug link on 2026-11-18.
#   2. HOLD_WAIT=1: hw-run wait-hold --bounce   the port re-attaches (count grows), then is quiet 45 s. Default 0: the next hw-run starts at once and its own gate watches the same port events from its
#                                        start; waiting here as well would count the quiet twice.
# A guest that is still writing its disk is NOT detected here beyond the guard: shut Windows down first (cycle.sh does, and waits for sshd to stop answering).
set -u
HR=${HR:-$(cd "$(dirname "$0")/.." && pwd)/hw-run}
"$HR" vdm-reboot || exit $?
if [ "${HOLD_WAIT:-0}" = 1 ]; then "$HR" wait-hold --bounce; fi
