#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Hardware gates of the all-cores image (the plan, tasks 7-11): Windows Setup booted from the all-cores FD over the native
# KIS chain, judged by cpu-native-check.py. Run by the scheduler (hw-run takes the target machine hardware lock and uses the debug host); this file is the plan, nothing in the repository runs it.
#
# Usage: allcores-test.sh REF FD LABEL {idle|load|claim|lat|give} [EXPECT_CPUS]
#   REF           the commit under test (tip of a development stream)
#   FD            the all-cores FD, <your build>/fd-allcores-<sha>/OPENBOOT.fd; its sha256 goes into --fd-ok
#   LABEL         the run label (runs/LABEL); `lat` with AB_RUN=<label of the INPUT_SVC=core run> compares with that run
#   EXPECT_CPUS   idle, load, claim, lat: the console must carry the guest cpus line of an N-CPU boot (17 in a debug boot, 18 otherwise) and the trackpad firmware line
#   idle   boot to Setup, hold 15 s, health `cpuperf; cpuperf cppc; input; input stats; el2; el2 lat; usbpt`  -> cpu-native-check.py idle [--expect-cpus N]
#   load   guest-cmd cpu-native-load.cmd (one pinned spinner per %NUMBER_OF_PROCESSORS%), health gated on events (below)  -> cpu-native-check.py load IDLE_RUN [--expect-cpus N]
#          IDLE_RUN = $IDLE_RUN (a label) when set. The health list is hw-run `poll` steps (read a monitor command every 0.5 s until its reply matches, or a counter rose by N; a ceiling is a failed check):
#            1. cpuperf until gts `rounds=` rose by 5 (the load ran 5 G-TS rounds; health-cpuperf.txt = the judged read, health-cpuperf-base.txt = the first one, at about the load's start);
#               cpuperf cppc until `reads=` rose by 1 (Windows still reads the CPPC window; health-cpuperf-cppc.txt, -base.txt likewise). The `stores=` of c0/c1/c2 in -base and in the judged read are the growth under load.
#            2. the guard bias steps, each `cpuperf bias N` then cpuperf until its guard line shows the mode: 46000 PASSIVE (health-cpuperf-2.txt), 50000 HARD (-3), 0 NORMAL again (-4, ceiling 30 s: 3 + 3 clear rounds).
#               `reaction=<ms>` (must be <= 2500 for PASSIVE and HARD) is on those guard lines and in hw-run.log (`poll cpuperf ~ ^guard mode=PASSIVE ...: reached after N reads: guard mode=PASSIVE ... reaction=<ms>`).
#            3. cpuperf cppc, input stats, el2, usbpt, and last `el2 lat` (health-el2-lat.txt): the G2 latency A/B is then
#               `python3 -I cpu-native-check.py RUNS/<tick run> lat RUNS/<AB=1 run> --expect-cpus 17` with no third boot
#   claim  guest-cmd of the obhid release driver's load.cmd, health `input` then cpuperf and cpuperf cppc twice -> cpu-native-check.py claim [--expect-cpus N]  (OBHID_LOAD_CMD overrides the path)
#   lat    guest-cmd cpu-native-load.cmd, health `cpuperf; el2 lat`                                          -> cpu-native-check.py lat [AB_RUN dir] [--expect-cpus N]
#   give   boot (a debug hold, `dbgcore=give` in the launch args), --no-monitor-after-launch --hold 25: nothing is sent on ch-0 after the jump, the VDM reboot tears down
#          -> cpu-native-check.py give (console.log only). hw-run --launch-extra dbgcore=give puts it on the `uefi launch` line.
# FLAGS: $ALLC_TEST_FLAGS (the production flags plus TICK_CONSOLE=1 TICK_STATUS=1), or $AB_FLAGS when AB=1 (the INPUT_SVC=core DBG_CORE=keep baseline). Both have the plan's values when unset.
# FIRST_CONTACT_AT: the maintainer's attestation (`date +%s` taken when the screen shows "OpenBoot hold, autoboot off"), passed to every run as --first-contact-at.
# HEALTH_EXTRA: more health reads (monitor commands and hw-run `poll` steps, ';'-separated) appended to the list of idle, load, claim and lat; `give` reads nothing and refuses it.
# DRY_RUN=1: hw-run --dry-run (build or cache hit, proofs, staging; no lock, nothing sent), no M1 check and no judge: what this script would run, checked without the hardware.
# Always `--chain auto --installed native-only`: the installed object is the gadget-less native one, the run finds the stage itself.
# The exit status is the first non-zero of hw-run and the judge (0 only when both passed).
set -euo pipefail
usage="usage: allcores-test.sh REF FD LABEL idle|load|claim|lat|give [EXPECT_CPUS]"
REF=${1:?$usage}
FD=${2:?$usage}
P=${3:?$usage}
MODE=${4:?$usage}
EXPECT=${5:-}
HERE=$(cd "$(dirname "$0")" && pwd)
M1=${M1:-m1}
RUNS=${HWRUN_DIR:-${OB_REPO:-$(cd "$(dirname "$0")/../.." && pwd)}/.hwrun}/runs
OBHID_LOAD_CMD=${OBHID_LOAD_CMD:?set OBHID_LOAD_CMD to the load.cmd of your hardware-run setup}
INTEG_FLAGS="MON_DOCKCHANNEL=1 NATIVE_KIS=1 DBG_GADGET=0 HWPROBE=1 SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_GTS_AUTO=1 CPUPERF_RAISE=1 CPUPERF_PSC_GATE=m5pro-integrated-20261114 CPUPERF_CPPC=1 CPUPERF_FANS=1"
ALLC_FLAGS="$INTEG_FLAGS INPUT_SVC=tick"
ALLC_TEST_FLAGS=${ALLC_TEST_FLAGS:-"$ALLC_FLAGS TICK_CONSOLE=1 TICK_STATUS=1"}
AB_FLAGS=${AB_FLAGS:-"$INTEG_FLAGS INPUT_SVC=core DBG_CORE=keep"}
FLAGS=$ALLC_TEST_FLAGS
[ "${AB:-0}" = 1 ] && FLAGS=$AB_FLAGS
case "$MODE" in idle | load | claim | lat | give) ;; *) echo "mode must be idle, load, claim, lat or give, got '$MODE'" >&2; exit 2 ;; esac
case "$EXPECT" in "" | [0-9]*) ;; *) echo "EXPECT_CPUS must be a number, got '$EXPECT'" >&2; exit 2 ;; esac
[ -f "$FD" ] || { echo "no FD at $FD" >&2; exit 2; }
FD_SHA=$(sha256sum "$FD" | cut -d' ' -f1)
COMMON=(--chain auto --installed native-only --ref "$REF" --flags "$FLAGS" --fd "$FD"
        --fd-ok "all-cores FD $FD_SHA: c0d0f4a boot manager unchanged (no record = REMOVABLE), ACPI CPUS/PPTT/CPPC for 18 CPUs, _OSC")
[ -n "${FIRST_CONTACT_AT:-}" ] && COMMON+=(--first-contact-at "$FIRST_CONTACT_AT")
JUDGE=(python3 -I "$HERE/cpu-native-check.py")
EXP=()
[ -n "$EXPECT" ] && EXP=(--expect-cpus "$EXPECT")
[ "${DRY_RUN:-0}" = 1 ] && { COMMON+=(--dry-run); JUDGE=(echo "dry run, no judge:"); }

# health LIST: the mode's own reads, then $HEALTH_EXTRA.
health() { local h=$1; [ -z "${HEALTH_EXTRA:-}" ] || h="$h; $HEALTH_EXTRA"; printf '%s' "$h"; }
# The load run waits for events, never for time (hw-run `poll[:CEIL_S] <cmd> ~ <regex> [~ +N]`, see the header). The guard evaluates once per G-TS round (1 Hz) and a PSC step follows within
# one tick, so a bias is read back only when a round has run; a reaction is the guard's own `reaction=` on its line. Ceilings: 15 s for PASSIVE and HARD (spec 2.5 s), 30 s back to NORMAL.
GTS_RX='gts state=[^ ]+ rounds=([0-9]+)'
CPPC_RX='cppc: window live cpus=[0-9]+ reads=([0-9]+)'
LOAD_GATE="poll:20 cpuperf ~ $GTS_RX ~ +5; poll:20 cpuperf cppc ~ $CPPC_RX ~ +1"
BIAS_STEPS="cpuperf bias 46000; poll:15 cpuperf ~ ^guard mode=PASSIVE; cpuperf bias 50000; poll:15 cpuperf ~ ^guard mode=HARD; cpuperf bias 0; poll:30 cpuperf ~ ^guard mode=NORMAL"

# The M1 must stay awake: its idle sleep drops the target machine USB link.
[ "${DRY_RUN:-0}" = 1 ] || ssh -o BatchMode=yes "$M1" 'pgrep -x caffeinate >/dev/null' || { echo "M1 has no caffeinate running: idle sleep drops the target machine USB link; start it first" >&2; exit 1; }

rc=0
case "$MODE" in
idle)
    "$HERE/hw-run" boot "${COMMON[@]}" --label "$P" --milestone setup --hold 15 --health-extra "$(health "cpuperf; cpuperf cppc; input; input stats; el2; el2 lat; usbpt")" || rc=$?
    "${JUDGE[@]}" "$RUNS/$P" idle "${EXP[@]}" || rc=$?
    ;;
load)
    IDLE=${IDLE_RUN:?load compares with the idle run: IDLE_RUN=<its label>}
    "$HERE/hw-run" guest-cmd "${COMMON[@]}" --label "$P" --cmd "$HERE/cpu-native-load.cmd" \
        --health-extra "$(health "$LOAD_GATE; $BIAS_STEPS; cpuperf cppc; input stats; el2; usbpt; el2 lat")" || rc=$?
    "${JUDGE[@]}" "$RUNS/$P" load "$RUNS/$IDLE" "${EXP[@]}" || rc=$?
    ;;
claim)
    [ -f "$OBHID_LOAD_CMD" ] || { echo "no obhid load.cmd at $OBHID_LOAD_CMD" >&2; exit 2; }
    "$HERE/hw-run" guest-cmd "${COMMON[@]}" --label "$P" --cmd "$OBHID_LOAD_CMD" --cmd-timeout 180 \
        --health-extra "$(health "input; cpuperf; cpuperf cppc; cpuperf; cpuperf cppc")" || rc=$?
    "${JUDGE[@]}" "$RUNS/$P" claim "${EXP[@]}" || rc=$?
    ;;
lat)
    "$HERE/hw-run" guest-cmd "${COMMON[@]}" --label "$P" --cmd "$HERE/cpu-native-load.cmd" --health-extra "$(health "cpuperf; el2 lat")" || rc=$?
    "${JUDGE[@]}" "$RUNS/$P" lat ${AB_RUN:+"$RUNS/$AB_RUN"} "${EXP[@]}" || rc=$?
    ;;
give)
    # hw-run reads nothing after `uefi: jumping`; the launch carries dbgcore=give.
    [ -z "${HEALTH_EXTRA:-}" ] || { echo "give reads nothing on ch-0 after the jump: no HEALTH_EXTRA" >&2; exit 2; }
    "$HERE/hw-run" boot "${COMMON[@]}" --label "$P" --launch-extra dbgcore=give --no-monitor-after-launch --hold 25 || rc=$?
    "${JUDGE[@]}" "$RUNS/$P" give || rc=$?
    ;;
esac
exit $rc
