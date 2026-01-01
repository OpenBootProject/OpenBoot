#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# kd-up.sh: bring up live kernel debugging of the internal Windows over OBLink (a *-KD dev image from build-dev-images.sh) and break in.
#   tools/kdbridge/kd-up.sh [SESSION_DIR]      default SESSION_DIR=/tmp/kdsess ; prints the dir. Command a session with: tools/kdbridge/kd-cmd.sh DIR 'command'
# Needs: oblinkd running on this host (python3 tools/oblink/oblinkd.py) or reachable through OBLINK_CTL=host:port (an ssh forward), with the M5 attached
# (the KD image is in its hold or already running the guest); build-vm reachable. oblinkd is the sole reader of the USB port: nothing else may open it.
set -u
D=${1:-/tmp/kdsess}; HERE=$(cd "$(dirname "$0")" && pwd); CTL=${OBLINK_CTL:-127.0.0.1:7766}
mkdir -p "$D"
if ss -ltn | grep -q ':5025 '; then
  echo "kd-up: something already listens on 5025 (a running kdbridge?): stop it first" >&2; exit 1
fi
st=$(PYTHONPATH="$HERE/../oblink" python3 -m oblink ctl status --listen "$CTL" 2>&1 | head -1)
case "$st" in
  *'"connected": true'*) ;;
  *) echo "kd-up: no OBLink device behind oblinkd at $CTL: $st" >&2; exit 1 ;;
esac
nohup setsid python3 -u "$HERE/kdbridge.py" --oblink "$CTL" --port 5025 > "$D/bridge.log" 2>&1 &
until grep -q "listening" "$D/bridge.log" 2>/dev/null; do
  if ! kill -0 $! 2>/dev/null; then echo "kd-up: kdbridge failed: $(tail -2 "$D/bridge.log")" >&2; exit 1; fi
  sleep 0.2
done
ssh build-vm 'taskkill /f /im kd.exe' >/dev/null 2>&1
rm -rf "$D/kd"; nohup setsid python3 -u "$HERE/kdrun.py" --dir "$D/kd" > "$D/kdrun.err" 2>&1 &
until [ -f "$D/kd/out.log" ] && grep -aq "Waiting to reconnect" "$D/kd/out.log"; do sleep 0.5; done
echo '^C' > "$D/kd/in"      # break in: kd sends the break-in byte, Windows (debug on) answers at its next clock tick
until grep -aq "kd>" "$D/kd/out.log"; do sleep 0.5; done
echo "$D/kd"
