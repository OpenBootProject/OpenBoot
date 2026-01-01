#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# hwwatch.sh: read-only desktop watchdog for the M5 test guest (TOOLWATCH.md).
# One sample (one at a time, flock) = one bounded ssh read of `agxlog -n` (filtered to the health / SVSA / 2B lines), `agxlog -g` and dwm's pid / CPU, under `hwlock.sh shared`.
# It never takes the exclusive lock, never marks the guest DOWN and never changes anything on the M5.
#   hwwatch.sh            one sample (what the timer runs); exit 0 OK/IDLE/SKIP, 1 DEGRADED, 2 BROKEN
#   hwwatch.sh --dry      sample and print, but write no state / log
# Env: HWW_SSH (targethost)  HWW_AGXLOG (C:\agx\agxlog.exe)  HWW_TIMEOUT (60 s: lock wait + ssh)  HWW_SSH_TIMEOUT (40 s: ssh itself)  HWW_RUNLOCK (/tmp/hwwatch.run.lock)
#      HWW_STATE (/tmp/hwwatch.state)  HWW_LOG (/tmp/hwwatch.log)  HWLOCK (path of hwlock.sh)
HERE=$(cd "$(dirname "$0")" && pwd)
SSH=${HWW_SSH:-targethost}; AGXLOG=${HWW_AGXLOG:-'C:\agx\agxlog.exe'}; TMO=${HWW_TIMEOUT:-60}
STATE=${HWW_STATE:-/tmp/hwwatch.state}; LOG=${HWW_LOG:-/tmp/hwwatch.log}; PREV=${STATE%.state}.prev.json; FAILS=${STATE%.state}.fails
HWLOCK=${HWLOCK:-$(cd "$(dirname "$0")/.." && pwd)/hwlock/hwlock.sh}
DRY=0; [ "${1:-}" = --dry ] && DRY=1
# one sample at a time: a second run (timer tick while the previous sample still waits for the lock or the guest) exits at once
RUNLOCK=${HWW_RUNLOCK:-/tmp/hwwatch.run.lock}
exec 8>>"$RUNLOCK"; flock -n 8 || { echo "$(date -u +%Y-%m-%dT%H:%M:%SZ) SKIP | previous sample still running"; exit 0; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
now=$(date -u +%Y-%m-%dT%H:%M:%SZ)

emit() { # verdict-key line  (state file always; log only when the key changed)
  local key=$1 line=$2 last=""
  [ -s "$STATE.key" ] && last=$(cat "$STATE.key")
  if [ $DRY = 1 ]; then echo "$line"; return; fi
  echo "$line" > "$STATE"
  if [ "$key" != "$last" ]; then echo "$line" >> "$LOG"; echo "$key" > "$STATE.key"; fi
  echo "$line"
}
skip() { # reason: no verdict change, no prev update; log when the skip reason starts
  emit "SKIP $1" "$now SKIP | $1"; exit 0
}

if [ "$("$HWLOCK" status | head -n1 | cut -c1-4)" = DOWN ]; then skip "lock DOWN ($("$HWLOCK" status | head -n1))"; fi

# ssh runs the PowerShell login shell of the guest; one line, read-only commands only.
# (the helper is not called R: R is the PowerShell alias of Invoke-History and beats a function of that name, which silently dropped all agxlog output.)
# Hard limits on the guest: each agxlog call is a .NET child process whose stdout/stderr are read asynchronously in memory (no temp files),
# killed after 15 s; only the lines the classifier uses are sent back (last health lines, last SVSA lines, the 2B state lines, the -g text).
REMOTE='$a="'"$AGXLOG"'"; function AgxRun($o){ $i=New-Object Diagnostics.ProcessStartInfo; $i.FileName=$a; $i.Arguments=$o; $i.UseShellExecute=$false; $i.RedirectStandardOutput=$true; $i.RedirectStandardError=$true; $i.CreateNoWindow=$true; $p=[Diagnostics.Process]::Start($i); $t=$p.StandardOutput.ReadToEndAsync(); $e=$p.StandardError.ReadToEndAsync(); if(-not $p.WaitForExit(15000)){ try{$p.Kill()}catch{}; "agxlog $o timed out"; return }; if($t.Wait(5000) -and $t.Result.Length -lt 16MB){ $t.Result -split "\r?\n" } }; '\
'"===N"; $n=@(AgxRun "-n"); ($n | ? { $_ -match "agxkmd: health:" -and $_ -match "flips/s" } | select -Last 2); ($n | ? { $_ -match "display: SVSA #" } | select -Last 2); ($n | ? { $_ -match "2B full" } | select -Last 6); '\
'"===G"; AgxRun "-g"; "===D"; Get-Process dwm -ErrorAction SilentlyContinue | % { "dwm $($_.Id) $($_.CPU)" }; "===E"'
# the whole ssh is bounded twice: ssh keepalives + `timeout -k` around ssh itself (inside the lock wrapper, so a TERM never orphans it)
SSHTMO=${HWW_SSH_TIMEOUT:-40}
timeout -k 5 "$TMO" "$HWLOCK" shared timeout -k 3 "$SSHTMO" ssh -o BatchMode=yes -o ConnectTimeout=8 -o ServerAliveInterval=5 -o ServerAliveCountMax=2 "$SSH" "$REMOTE" > "$W/raw" 2> "$W/err"
rc=$?
case $rc in
  124|137) skip "lock busy or ssh slow for more than ${TMO} s" ;;
  75)  skip "lock DOWN" ;;
esac
if [ $rc -ne 0 ] || ! grep -q '^===E' "$W/raw"; then
  [ $DRY = 1 ] || { n=$(( $(cat "$FAILS" 2>/dev/null || echo 0) + 1 )); echo $n > "$FAILS"; }
  n=$(cat "$FAILS" 2>/dev/null || echo 1)
  # one or two misses can be a busy guest or a network blip; three in a row on an UP lock is a verdict
  if [ "$n" -ge 3 ]; then emit "BROKEN unreachable" "$now BROKEN | guest unreachable: $n samples in a row failed (ssh rc $rc: $(head -c 120 "$W/err" | tr '\n' ' '))"; exit 2; fi
  skip "ssh / agxlog read failed (rc $rc), miss $n of 3"
fi
rm -f "$FAILS"
awk -v w="$W" '/^===N/{f="n";next}/^===G/{f="g";next}/^===D/{f="d";next}/^===E/{f="";next} f{print > (w "/" f)}' "$W/raw"
touch "$W/n" "$W/g" "$W/d"
SAVE=(--save "$PREV"); [ $DRY = 1 ] && SAVE=()
out=$(python3 "$HERE/hwwatch_classify.py" --n "$W/n" --g "$W/g" --dwm "$W/d" --prev "$PREV" "${SAVE[@]}")
line=$(echo "$out" | head -n1); key=$(echo "$out" | sed -n 's/^KEY //p')
emit "$key" "$line"
case $key in BROKEN*) exit 2;; DEGRADED*) exit 1;; esac
exit 0
