#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# I2 of the final review: one NVRAM writer at a time across cores; the re-review's M-b: the readers (monitor nvram, bootvol) use the same gate, so
# they cannot run across a commit and a commit cannot start under them (every nor_open() caller holds it). bootmac.c's nvram_commit (the only path to the flash) must take
# nvram_gate_enter() before commit_run and leave it on the way out, and the SYSTEM_RESET path (psci_plat.c) must take the guest fatal latch
# (el2_guest_stop_others) before it writes, as SYSTEM_OFF does, so a fatal on another vCPU parks there instead of writing the same bank.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src}
fail=0

body() { # file, function name: the lines of the function's definition (from "name(" at column 0 to the closing "}" at column 0)
    awk -v n="$2" '$0 ~ "^[a-z].* \\**" n "\\(" {on=1} on {print} on && /^}/ {exit}' "$1"
}

nc=$(body "$src/bootmac.c" nvram_commit)
[ -n "$nc" ] || { echo "check_commit_gate: nvram_commit not found in bootmac.c" >&2; exit 1; }
enter=$(echo "$nc" | grep -n 'nvram_gate_enter(' | head -1 | cut -d: -f1)
run=$(echo "$nc" | grep -n 'commit_run(' | head -1 | cut -d: -f1)
leave=$(echo "$nc" | grep -c 'nvram_gate_leave(')
if [ -z "$enter" ] || [ -z "$run" ] || [ "$enter" -ge "$run" ]; then
    echo "check_commit_gate: nvram_commit must take nvram_gate_enter() before commit_run()" >&2
    fail=1
fi
if [ "$leave" -lt 1 ]; then
    echo "check_commit_gate: nvram_commit never calls nvram_gate_leave()" >&2
    fail=1
fi
if [ "$(grep -c 'commit_run(' "$src/bootmac.c")" -ne 2 ]; then # the definition and the one call
    echo "check_commit_gate: commit_run must be called from nvram_commit alone" >&2
    fail=1
fi

# M-b: nor_open() is called from three places only (commit_run, the nvram report, bootvol), and the two readers take the gate around it and leave it
nsites=$(grep -c 'nor_open()' "$src/bootmac.c")
if [ "$nsites" -ne 3 ]; then # the definition is nor_open(void)
    echo "check_commit_gate: nor_open() has $nsites call sites in bootmac.c, expected 3 (commit_run, the nvram report, bootvol): a new NOR user must take the gate and be added here" >&2
    fail=1
fi
for fn in bootmac_cmd_nvram bootvol_scan; do
    b=$(body "$src/bootmac.c" $fn)
    e=$(echo "$b" | grep -n 'nvram_gate_enter(' | head -1 | cut -d: -f1)
    o=$(echo "$b" | grep -n 'nor_open()\|nvram_report_locked(' | head -1 | cut -d: -f1)
    l=$(echo "$b" | grep -c 'nvram_gate_leave(')
    if [ -z "$e" ] || [ -z "$o" ] || [ "$e" -ge "$o" ] || [ "$l" -lt 1 ]; then
        echo "check_commit_gate: $fn must take nvram_gate_enter() before it touches the NOR and leave it" >&2
        fail=1
    fi
done
b=$(body "$src/bootmac.c" nvram_report_locked)
if echo "$b" | grep -q 'nvram_gate_'; then
    echo "check_commit_gate: nvram_report_locked runs under the caller's gate and must not take it again" >&2
    fail=1
fi
if ! echo "$b" | grep -q 'nor_open()'; then
    echo "check_commit_gate: nvram_report_locked is where the nvram report opens the NOR" >&2
    fail=1
fi

sr=$(body "$src/psci_plat.c" psci_plat_system_reset)
stop=$(echo "$sr" | grep -n 'el2_guest_stop_others(' | head -1 | cut -d: -f1)
clr=$(echo "$sr" | grep -n 'boot_fail_clear_lastfail(' | head -1 | cut -d: -f1)
if [ -z "$stop" ] || [ -z "$clr" ] || [ "$stop" -ge "$clr" ]; then
    echo "check_commit_gate: psci_plat_system_reset must call el2_guest_stop_others() before boot_fail_clear_lastfail()" >&2
    fail=1
fi
[ $fail -eq 0 ] && echo "check_commit_gate: PASS"
exit $fail
