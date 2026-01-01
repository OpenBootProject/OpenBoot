#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# hwlock.sh - readers-writer lock for the M5 test guest (maintainer 2026-11-27).
# Several callers may run USER-MODE work on the installed driver at once (shared). Anything that changes the driver,
# reboots, talks KIS / EL2, or restarts dwm takes the exclusive lock and waits for every shared holder to finish.
#
#   hwlock.sh shared    <cmd...>   Wine tests, probes (d2dtext, presentsmoke, copysizes), log reads over ssh
#   hwlock.sh exclusive <cmd...>   swap-dm3 / pnputil installs, reboot routes, the capture trip, el2crash / fbm / hwprobe
#                                  over KIS, dwm / explorer restarts, registry changes of the driver (UmdGG)
#   hwlock.sh down <reason>        mark the guest DOWN (a freeze / no ssh): every holder stops and releases
#   hwlock.sh up                   mark the guest UP again (only the caller that recovered it, under exclusive)
#   hwlock.sh status               UP / DOWN and the last lock events
#
# A shared job checks `hwlock.sh status` between tests and stops when it prints DOWN.
# The state file holds one line, "UP" or "DOWN <time> <reason>"; nothing is ever deleted.
set -u
LOCK=/tmp/agx-dut.lock
STATE=/tmp/agx-dut.state
LOG=/tmp/agx-dut.holders
mode=${1:-status}
[ $# -gt 0 ] && shift
now() { date -u +%H:%M:%SZ; }
note() { printf '%s %s pid=%s %s\n' "$(now)" "$1" "$$" "$2" >> "$LOG"; }
is_down() { [ -s "$STATE" ] && head -c 4 "$STATE" | grep -q '^DOWN'; }
case "$mode" in
  shared|exclusive)
    [ $# -ge 1 ] || { echo "usage: hwlock.sh $mode <cmd...>" >&2; exit 2; }
    if [ "$mode" = shared ] && is_down; then echo "hwlock: guest marked $(cat "$STATE")" >&2; exit 75; fi
    flag=-s
    [ "$mode" = exclusive ] && flag=-x
    exec 9>>"$LOCK"
    flock "$flag" 9
    note "+$mode" "$*"
    "$@"
    rc=$?
    note "-$mode" "rc=$rc $*"
    exit "$rc" ;;
  down) printf 'DOWN %s %s\n' "$(now)" "${*:-no reason}" > "$STATE"; note down "$*"; echo "hwlock: guest marked DOWN" ;;
  up)   printf 'UP\n' > "$STATE"; note up ""; echo "hwlock: guest marked UP" ;;
  status)
    if is_down; then cat "$STATE"; else echo "UP"; fi
    [ -s "$LOG" ] && tail -n 12 "$LOG" ;;
  *) echo "usage: hwlock.sh shared|exclusive <cmd...> | down <reason> | up | status" >&2; exit 2 ;;
esac
