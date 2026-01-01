#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# test_hwwatch.sh: runs the classifier against the saved logs of the 2026-11-27 breaks (fixtures/) and checks the verdicts.
H=$(cd "$(dirname "$0")" && pwd); F=$H/fixtures; C="python3 $H/hwwatch_classify.py"; fail=0; T=$(mktemp -d)
chk() { # name expected args...
  local name=$1 exp=$2; shift 2
  local got; got=$($C "$@" | sed -n 's/^KEY \([A-Z]*\).*/\1/p')
  if [ "$got" = "$exp" ]; then echo "PASS $name: $got"; else echo "FAIL $name: expected $exp got $got"; fail=1; fi
}
chk freeze-latched-fault      BROKEN   --n $F/freeze-n.txt --g $F/freeze-g.txt
chk black2-latched-fault      BROKEN   --n $F/black2-n.txt --g $F/black2-g.txt
chk lost-gpu-lost             BROKEN   --n $F/lost-n.txt   --g $F/lost-g.txt
chk w188-recovered-tdrs       IDLE     --n $F/idle-n.txt   --g $F/w188-g.txt
chk 2bdead-2a-fallback        DEGRADED --n $F/2bdead-n.txt --g $F/2bdead-g.txt
chk idle-healthy              IDLE     --n $F/idle-n.txt   --g $F/2bdead-g.txt
chk live-189-ok               OK       --n $F/live-n.txt   --g $F/live-g.txt --dwm $F/live-d.txt
: > $T/nodwm
chk live-dwm-gone             BROKEN   --n $F/live-n.txt   --g $F/live-g.txt --dwm $T/nodwm
echo '{"t":1000,"svsa":24845,"refused":117,"tdr_resets":0,"hang_reports":0,"dwm_pid":5820,"dwm_cpu":100.0}' > $T/prev-stall.json
chk live-dwm-busy-no-flips    DEGRADED --n $F/live-n.txt --g $F/live-g.txt --dwm $F/live-d.txt --prev $T/prev-stall.json --now 1120
echo '{"t":1000,"svsa":100,"refused":117,"tdr_resets":0,"hang_reports":0,"dwm_pid":5820,"dwm_cpu":190.0}' > $T/prev-ok.json
chk live-flips-advance        OK       --n $F/live-n.txt --g $F/live-g.txt --dwm $F/live-d.txt --prev $T/prev-ok.json --now 1120
echo '{"t":1000,"svsa":100,"refused":117,"tdr_resets":0,"hang_reports":0}' > $T/prev-hang.json
sed 's/hang reports taken by this driver instance: 0/hang reports taken by this driver instance: 1/' $F/live-g.txt > $T/g-hang.txt
chk live-new-hang-report      DEGRADED --n $F/live-n.txt --g $T/g-hang.txt --prev $T/prev-hang.json --now 1120
echo '{"t":1000,"svsa":14859,"refused":20,"tdr_resets":2,"hang_reports":4}' > $T/prev-lat.json
chk freeze-latched-quiet      DEGRADED --n $F/freeze-n.txt --g $F/freeze-g.txt --prev $T/prev-lat.json --now 1120
echo '{"t":1000,"svsa":14859,"refused":12,"tdr_resets":2,"hang_reports":4}' > $T/prev-lat2.json
chk freeze-latched-refusing   BROKEN   --n $F/freeze-n.txt --g $F/freeze-g.txt --prev $T/prev-lat2.json --now 1120
# host-side behaviour with a stub ssh / hwlock (no machine is touched)
S=$(mktemp -d); mkdir $S/bin
cat > $S/hwlock.sh <<'EOS'
#!/bin/bash
[ "$1" = status ] && { echo UP; exit 0; }
shift; exec "$@"
EOS
chmod +x $S/hwlock.sh
cat > $S/bin/ssh <<'EOS'
#!/bin/bash
echo "$@" > "$STUB_ARGS"
case "$STUB_MODE" in
  hang) exec sleep 297 ;;
  ok) echo "===N"; cat "$STUB_F/live-n.txt"; echo "===G"; cat "$STUB_F/live-g.txt"; echo "===D"; cat "$STUB_F/live-d.txt"; echo "===E" ;;
esac
EOS
chmod +x $S/bin/ssh
export PATH=$S/bin:$PATH STUB_ARGS=$S/args STUB_F=$F HWLOCK=$S/hwlock.sh HWW_STATE=$S/st.state HWW_LOG=$S/st.log HWW_RUNLOCK=$S/run.lock
STUB_MODE=ok bash $H/hwwatch.sh > $S/o1; grep -q ' OK ' $S/o1 && echo "PASS stub sample OK" || { echo "FAIL stub sample: $(cat $S/o1)"; fail=1; }
for o in ServerAliveInterval=5 ServerAliveCountMax=2 ConnectTimeout=8; do grep -q "$o" $S/args && echo "PASS ssh option $o" || { echo "FAIL ssh option $o"; fail=1; }; done
grep -q -- '"-n"' $S/args && grep -qE 'Select-Object|select -Last' $S/args && echo "PASS remote command is bounded (no raw -n)" || { echo "FAIL remote command"; fail=1; }
t0=$(date +%s); STUB_MODE=hang HWW_SSH_TIMEOUT=3 HWW_TIMEOUT=20 bash $H/hwwatch.sh > $S/o2 & p1=$!
sleep 1; STUB_MODE=ok bash $H/hwwatch.sh > $S/o3; grep -q 'previous sample still running' $S/o3 && echo "PASS second sample skipped while the first runs" || { echo "FAIL run lock: $(cat $S/o3)"; fail=1; }
wait $p1; dt=$(( $(date +%s) - t0 ))
[ $dt -le 12 ] && grep -q 'SKIP\|miss' $S/o2 && echo "PASS hung ssh killed after ${dt} s: $(cut -c1-80 $S/o2)" || { echo "FAIL hung ssh (${dt} s): $(cat $S/o2)"; fail=1; }
pgrep -f "sleep 297" > /dev/null && { echo "FAIL orphan sleep left"; fail=1; } || echo "PASS no orphan process"
rm -rf "$S"
rm -rf "$T"; [ $fail = 0 ] && echo "ALL PASS" || echo "FAILURES"; exit $fail
