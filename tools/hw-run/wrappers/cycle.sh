#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# One hardware cycle of the internal Windows by events, no sleep (replaces the earlier cycle.sh: `sleep 45`, VDM reboot, `until file-carrier status; do sleep 5`, run, `until ssh ...; do sleep 10`).
#   usage: cycle.sh LABEL RUNNER [ARGS...]     RUNNER is a wrapper that starts the run, e.g. run-smoke-prodnative.sh (called as: RUNNER go LABEL ARGS...)
#   1. ssh targethost shutdown /s            (skipped with SHUTDOWN=0: Windows is already down)
#   2. hw-run wait-ssh --down           sshd stopped answering: the shutdown began
#   3. reboot-to-hold.sh                the port quiet 45 s (the settle for Windows' own shutdown: a power change restarts it), then the VDM reboot
#   4. RUNNER go LABEL                  started at once: hw-run's gate watches the re-attach and the quiet, it waits for the Pi carrier by TCP accept every second, it ends on the kbd milestone
#   5. hw-run wait-ssh                  sshd accepts (a TCP connect and the SSH banner every second); the caller's work on Windows starts here
# `boot --wait-ssh` does 5 inside the run (milestone ssh-up); then RUNNER's flags carry it and this step is redundant but harmless.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
HR=${HR:-$HERE/../hw-run}
L=${1:?label}; R=${2:?runner}; shift 2
if [ "${SHUTDOWN:-1}" = 1 ]; then ssh -o ConnectTimeout=8 targethost 'shutdown /s /t 3' || exit $?; fi
"$HR" wait-ssh --down --timeout 120 || exit $?
"$HERE/reboot-to-hold.sh" || exit $?
LOG=${LOG:-/tmp/scratch/$L.log}
bash "$R" go "$L" "$@" > "$LOG" 2>&1; rc=$?
tail -1 "$LOG"
[ $rc = 0 ] || exit $rc
"$HR" wait-ssh --timeout "${SSH_TIMEOUT:-300}"
