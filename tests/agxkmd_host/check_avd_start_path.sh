#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# AVD B1 start path (2026-11-26): the node-1 start of wddm/agx_wavd.c must (1) test AvdNode before it evaluates or maps anything, (2) never copy the firmware out of the
# uncached (Device) mapping with RtlCopyMemory (alignment fault on ARM64: suspected cause of the agx-int-125 0x7E), (3) announce each step with a crumb flush.
set -u
here=$(cd "$(dirname "$0")" && pwd)
f="${CHECK_AVD_START_FILE:-$here/../../win/gpu/agxkmd/wddm/agx_wavd.c}"
[ -f "$f" ] || { echo "check_avd_start_path: FAIL (no $f)"; exit 1; }
fail=0
start=$(grep -n '^void agx_wavd_start' "$f" | head -1 | cut -d: -f1)
[ -n "$start" ] || { echo "check_avd_start_path: FAIL (no agx_wavd_start)"; exit 1; }
a=$(awk -v s="$start" 'NR>=s && /avd_node == 0/ {print NR; exit}' "$f")
m=$(awk -v s="$start" 'NR>=s && /wavd_map\(|agx_avd_probe\(|MmMapIoSpace/ {print NR; exit}' "$f")
if [ -z "$a" ] || [ -z "$m" ] || [ "$a" -ge "$m" ]; then echo "check_avd_start_path: FAIL (AvdNode test is not before the first probe / mapping)"; fail=1; fi
if awk '/wavd_probe_fw_fetch/ {inb=1} inb && /RtlCopyMemory|memcpy/ {bad=1} inb && /^}/ {inb=0} END {exit !bad}' "$f"; then echo "check_avd_start_path: FAIL (firmware copied with RtlCopyMemory)"; fail=1; fi
grep -q 'READ_REGISTER_BUFFER_ULONG' "$f" || { echo "check_avd_start_path: FAIL (no register-width firmware copy)"; fail=1; }
grep -q 'agx_crumb_pcr_flush' "$f" || { echo "check_avd_start_path: FAIL (no crumb flush before the steps)"; fail=1; }
[ $fail -eq 0 ] && echo "check_avd_start_path: ok"
exit $fail
