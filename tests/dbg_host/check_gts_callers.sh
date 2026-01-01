#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The G-TS sweep (cpuperf_gts_host_step) must run on EVERY boot stage, on whichever core is awake:
#  C1  cpuperf_probe_ui_tick (the main core's UI loop: hold, menu, probe) calls it. Without this call nothing sweeps before launch (the service core starts only then) while
#      probe_host_without_smc waits for rounds forever.
#  C2  cpuperf_svc_hook (the EL2 service core after launch) calls it.
#  C3  cpuperf_tick_hook (every vCPU's CNTHP tick; the only caller left in a tick-host image, where cpuperf_svc_hook is an empty inline) calls it under
#      CPUPERF_TSENS && CPUPERF_TICK_HOSTED, before its first g_svc_ready check.
# Self-test (first): a planted copy of each caller without the call must fail its rule; the real shape passes.
# Final line: `check_gts_callers: PASS` or `check_gts_callers: FAIL <rule> <reason>`.
# Usage: check_gts_callers.sh [cpuperf_boot.c]
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src/cpuperf_boot.c}
die() { echo "check_gts_callers: FAIL $1 $2"; exit 1; }

# body FILE FUNC: the text of the definition of FUNC (from its `void FUNC(` line to the first line that is exactly `}`), comments stripped line by line
body() { awk -v f="$2" '$0 ~ "^void " f "\\(" {on=1} on {print} on && /^}/ {exit}' "$1" | sed -e 's,/\*.*\*/,,g' -e '/^[[:space:]]*\*/d' -e '/^[[:space:]]*\/\*/d'; }
calls() { grep -qE '(^|[^A-Za-z0-9_])cpuperf_gts_host_step\(' <<<"$1"; }

# C3 on a body: the call sits under the guard and before g_svc_ready
tick_ok() {
    local b=$1 head
    calls "$b" || return 1
    head=$(sed '/g_svc_ready/q' <<<"$b")
    calls "$head" || return 1
    grep -qE '^#if.*CPUPERF_TSENS.*CPUPERF_TICK_HOSTED' <<<"$head" || return 1
}

rules() {
    local f=$1 b
    b=$(body "$f" cpuperf_probe_ui_tick); [ -n "$b" ] || { echo "C1 no cpuperf_probe_ui_tick"; return 1; }
    calls "$b" || { echo "C1 cpuperf_probe_ui_tick does not call cpuperf_gts_host_step (nothing sweeps in hold, menu or probe)"; return 1; }
    b=$(body "$f" cpuperf_svc_hook); [ -n "$b" ] || { echo "C2 no cpuperf_svc_hook"; return 1; }
    calls "$b" || { echo "C2 cpuperf_svc_hook does not call cpuperf_gts_host_step"; return 1; }
    b=$(body "$f" cpuperf_tick_hook); [ -n "$b" ] || { echo "C3 no cpuperf_tick_hook"; return 1; }
    tick_ok "$b" || { echo "C3 cpuperf_tick_hook does not call cpuperf_gts_host_step first, under CPUPERF_TSENS && CPUPERF_TICK_HOSTED (no sweep in a tick-host image)"; return 1; }
    return 0
}

# ---- self-test
tmp=$(mktemp -d) || die selftest "no scratch directory"
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/ok.c" <<'EOT'
void cpuperf_svc_hook(void)
{
    cpuperf_gts_host_step(now_ms());
}
void cpuperf_tick_hook(void)
{
#if defined(CPUPERF_TSENS) && CPUPERF_TICK_HOSTED
    cpuperf_gts_host_step(1);
#endif
    if (!g_svc_ready)
        return;
}
void cpuperf_probe_ui_tick(u32 now_ms)
{
    cpuperf_gts_host_step(now_ms);
}
EOT
rules "$tmp/ok.c" >/dev/null || die selftest "rejected the good shape"
sed '/^void cpuperf_probe_ui_tick/,/^}/ s/cpuperf_gts_host_step(now_ms);/(void)now_ms;/' "$tmp/ok.c" >"$tmp/m1.c"
rules "$tmp/m1.c" >/dev/null && die selftest "accepted a probe tick without the sweep"
sed '/^void cpuperf_svc_hook/,/^}/ s/cpuperf_gts_host_step(now_ms());/(void)0;/' "$tmp/ok.c" >"$tmp/m2.c"
rules "$tmp/m2.c" >/dev/null && die selftest "accepted a service hook without the sweep"
sed '/^void cpuperf_tick_hook/,/^}/ s/cpuperf_gts_host_step(1);/(void)0;/' "$tmp/ok.c" >"$tmp/m3.c"
rules "$tmp/m3.c" >/dev/null && die selftest "accepted a vCPU tick without the sweep"
sed '/^void cpuperf_tick_hook/,/^}/ s/^#if defined.*$/#if 1/' "$tmp/ok.c" >"$tmp/m4.c"
rules "$tmp/m4.c" >/dev/null && die selftest "accepted a vCPU tick call outside the tick-host guard"
# the call after the ready check does not count
awk '/^void cpuperf_tick_hook/ {t=1} t && /^#if defined/ {skip=3} skip>0 {skip--; next} t && /return;/ {print; print "    cpuperf_gts_host_step(1);"; t=0; next} {print}' "$tmp/ok.c" >"$tmp/m5.c"
rules "$tmp/m5.c" >/dev/null && die selftest "accepted a vCPU tick call after the ready check"

# ---- the tree
msg=$(rules "$src") || die "${msg%% *}" "${msg#* }"
echo "check_gts_callers: PASS"
