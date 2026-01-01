#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Hardware gates of the integrated 1TR object (the plan, tasks 8 and 9): Windows Setup booted from the
# integrated FD over the native KIS chain, CPU control judged by cpu-native-check.py. Run by the scheduler (hw-run takes the target machine hardware lock and uses the
# M1); this file is the plan, nothing in the repository runs it.
#
# Usage: integ-test.sh REF FD LABEL_PREFIX {idle|load|claim}
#   REF           the integration commit under test (T6 tip of a development stream)
#   FD            the integrated FD, <your build>/fd-integ-<sha>/OPENBOOT.fd (CPPC tables, the installed boot manager); its sha256 goes into --fd-ok
#   LABEL_PREFIX  runs/<prefix>-idle, runs/<prefix>-load, runs/<prefix>-claim
#   idle   boot to Setup, hold 15 s, health `cpuperf; cpuperf cppc`                         -> cpu-native-check.py idle      (run first: load compares with it)
#   load   guest-cmd cpu-native-load.cmd (16 spinners, one pinned to each CPU), health with the guard bias steps -> cpu-native-check.py load <idle run>
#          health-cpuperf-2..6 are the guard reads of the bias steps (46000 PASSIVE, 50000 HARD, 0 back to NORMAL): read them by hand (step 3)
#   claim  guest-cmd of the obhid release driver's load.cmd (drvload + pnputil; the carrier's \obhid is staged first, steps 1-2), health `input` then
#          cpuperf and cpuperf cppc twice                                                 -> cpu-native-check.py claim
#          OBHID_LOAD_CMD overrides the load.cmd path.
# Always `--chain auto --installed native-only`: the installed object is the gadget-less native one, the run finds the stage itself.
# The exit status is the first non-zero of hw-run and the judge (0 only when both passed).
set -euo pipefail
REF=${1:?usage: integ-test.sh REF FD LABEL_PREFIX idle|load|claim}
FD=${2:?usage: integ-test.sh REF FD LABEL_PREFIX idle|load|claim}
P=${3:?usage: integ-test.sh REF FD LABEL_PREFIX idle|load|claim}
MODE=${4:?usage: integ-test.sh REF FD LABEL_PREFIX idle|load|claim}
HERE=$(cd "$(dirname "$0")" && pwd)
M1=${M1:-m1}
RUNS=${HWRUN_DIR:-${OB_REPO:-$(cd "$(dirname "$0")/../.." && pwd)}/.hwrun}/runs
OBHID_LOAD_CMD=${OBHID_LOAD_CMD:?set OBHID_LOAD_CMD to the load.cmd of your hardware-run setup}
# The image's flags (the plan's INTEG_FLAGS); hw-run adds its BASE_FLAGS itself.
FLAGS="MON_DOCKCHANNEL=1 NATIVE_KIS=1 DBG_GADGET=0 HWPROBE=1 SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_GTS_AUTO=1 CPUPERF_RAISE=1 CPUPERF_PSC_GATE=m5pro-integrated-20261114 CPUPERF_CPPC=1 CPUPERF_FANS=1"
case "$MODE" in idle | load | claim) ;; *) echo "mode must be idle, load or claim, got '$MODE'" >&2; exit 2 ;; esac
[ -f "$FD" ] || { echo "no FD at $FD" >&2; exit 2; }
FD_SHA=$(sha256sum "$FD" | cut -d' ' -f1)
COMMON=(--chain auto --installed native-only --ref "$REF" --flags "$FLAGS" --fd "$FD"
        --fd-ok "integrated FD $FD_SHA: c0d0f4a boot manager unchanged (no record = REMOVABLE), ACPI CPUS/PPTT/CPPC/_OSC")

# The M1 must stay awake: its idle sleep drops the target machine USB link.
ssh -o BatchMode=yes "$M1" 'pgrep -x caffeinate >/dev/null' || { echo "M1 has no caffeinate running: idle sleep drops the target machine USB link; start it first" >&2; exit 1; }

rc=0
case "$MODE" in
idle)
    "$HERE/hw-run" boot "${COMMON[@]}" --label "$P-idle" --milestone setup --hold 15 --health-extra "cpuperf; cpuperf cppc" || rc=$?
    python3 -I "$HERE/cpu-native-check.py" "$RUNS/$P-idle" idle || rc=$?
    ;;
load)
    "$HERE/hw-run" guest-cmd "${COMMON[@]}" --label "$P-load" --cmd "$HERE/cpu-native-load.cmd" \
        --health-extra "cpuperf; cpuperf cppc; cpuperf bias 46000; cpuperf; cpuperf; cpuperf; cpuperf bias 50000; cpuperf; cpuperf bias 0; cpuperf; cpuperf cppc" || rc=$?
    python3 -I "$HERE/cpu-native-check.py" "$RUNS/$P-load" load "$RUNS/$P-idle" || rc=$?
    ;;
claim)
    [ -f "$OBHID_LOAD_CMD" ] || { echo "no obhid load.cmd at $OBHID_LOAD_CMD" >&2; exit 2; }
    "$HERE/hw-run" guest-cmd "${COMMON[@]}" --label "$P-claim" --cmd "$OBHID_LOAD_CMD" --cmd-timeout 180 \
        --health-extra "input; cpuperf; cpuperf cppc; cpuperf; cpuperf cppc" || rc=$?
    python3 -I "$HERE/cpu-native-check.py" "$RUNS/$P-claim" claim || rc=$?
    ;;
esac
exit $rc
