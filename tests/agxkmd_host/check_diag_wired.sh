#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# the hazard list 13: the firmware-side GPU report must be taken BEFORE any reset, and must be reachable through agxlog -g. Text guards on the glue (the Windows-only code has no host build).
set -u
d="$(cd "$(dirname "$0")/../../win/gpu/agxkmd" && pwd)"
w="$d/wddm/agx_wddm.c"; a="$d/wddm/agx_wddm_aux.c"; ah="$d/wddm/agx_wddm_aux.h"; ih="$d/sys/agxsys_ioctl.h"; al="$d/tools/agxlog.c"; rc=0
need() { grep -q -- "$2" "$1" || { echo "check_diag_wired: $1 lacks: $2"; rc=1; }; }
line() { grep -n -- "$2" "$1" | head -1 | cut -d: -f1; }
# 1. the hang branch: capture, then the HUNG log (nothing resets in between) and before the request is marked abortable by dxgkrnl's TDR
c=$(line "$w" 'agx_wddm_diag_capture(a, "hang"'); h=$(line "$w" 'agxkmd: HUNG: fence')
[ -n "$c" ] && [ -n "$h" ] && [ "$c" -lt "$h" ] || { echo "check_diag_wired: the hang capture is not before the HUNG line ($c / $h)"; rc=1; }
# 2. the recovery: capture before agx_gpu_hang_recover (inside agx_wddm_engine_recover)
e=$(line "$w" '^static NTSTATUS agx_wddm_engine_recover('); c=$(line "$w" 'agx_wddm_diag_capture(a, who'); r=$(awk -v e="${e:-0}" 'NR>e && /^        agx_gpu_hang_recover\(&a->g, &a->rpool, &hr\);/ {print NR; exit}' "$w")  # the call INSIDE agx_wddm_engine_recover (TDRDISP's fault recovery has an earlier one)
[ -n "$c" ] && [ -n "$r" ] && [ "$c" -lt "$r" ] || { echo "check_diag_wired: the recovery capture is not before agx_gpu_hang_recover ($c / $r)"; rc=1; }
# 3. the control device path
need "$w" 'agx_wddm_ctl_gpustate'; need "$w" 'g_ctl_ops = {agx_wddm_ctl_get_log, agx_wddm_ctl_rerun, agx_wddm_ctl_gpustate, agx_wddm_ctl_knob, agx_wddm_ctl_scanout, agx_wddm_ctl_snap}'; need "$w" 'static long agx_wddm_ctl_knob(void'; need "$a" 'case IOCTL_AGXSYS_KNOB:'; need "$ih" 'IOCTL_AGXSYS_KNOB'; need "$al" 'IOCTL_AGXSYS_KNOB'
need "$ah" 'gpustate'; need "$a" 'IOCTL_AGXSYS_GET_GPUSTATE'; need "$ih" 'IOCTL_AGXSYS_GET_GPUSTATE'; need "$ih" '0x805'
need "$al" '"-g"'; need "$al" '"--hang"'; need "$al" 'IOCTL_AGXSYS_GET_GPUSTATE'
# the IOCTL function codes stay unique
n=$(grep -o 'AGXSYS_DEVICE_TYPE, 0x80[0-9a-f]' "$ih" | sort | uniq -d | wc -l)
[ "$n" = 0 ] || { echo "check_diag_wired: a function code of agxsys_ioctl.h is used twice"; rc=1; }
# 4. the read-only promise: the report module never writes a register or a ring index
if grep -nE 'agx_wr(32|64)|->hdr\[[0-9]+\] *=[^=]|agx_dcache_clean' "$d/core/agx_gpudiag.c" | grep -v '^\s*/[*]'; then echo "check_diag_wired: agx_gpudiag.c writes"; rc=1; fi
# 5. DWMHANG.md Q4: the hung-job part writes the MMU fault selector d800 only, only for a kind-3 restart under a hang latch, and puts it back
j="$d/core/agx_gpudiag_job.c"
if grep -nE 'agx_wr(32|64)|->hdr\[[0-9]+\] *=[^=]|agx_dcache_clean' "$j" | grep -v 'AGX_GFX_OFF_MMU_FAULT_SEL'; then echo "check_diag_wired: agx_gpudiag_job.c writes something other than d800"; rc=1; fi
need "$j" 'kind == 3 && g->latch_hung'; need "$j" 'agx_wr64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL, d800_was);'
need "$d/core/agx_gpudiag.c" 'agx_diag_hung_job(s, g);'
# 6. F6V3.md Q1: the MMU fault snapshot is taken in agx_gpu_recover before the ack (state 2), only at state 1 for a firmware kind-3 stop or (P9HANG.md round 7) a host stop, and d800 is put back
gc="$d/../../../shared/agx/agx_gpu.c"
need "$gc" '(kind == 3 && rec_state == 1 && host == 0) || (rec_state == 1 && hs)'; need "$gc" 'agx_wr64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL, d800_was);'
s6=$(line "$gc" '    rec_fault_snap(g, !self);'); a6=$(grep -n 'agx_gpu_rec_blk(g) + AGX_GPU_REC_ST) = 2;' "$gc" | head -1 | cut -d: -f1)
[ -n "$s6" ] && [ -n "$a6" ] && [ "$s6" -lt "$a6" ] || { echo "check_diag_wired: the fault snapshot is not before the ack ($s6 / $a6)"; rc=1; }
if sed -n '/^static void rec_fault_snap/,/^}/p' "$gc" | grep -nE 'agx_wr(32|64)' | grep -v 'AGX_GFX_OFF_MMU_FAULT_SEL'; then echo "check_diag_wired: rec_fault_snap writes something other than d800"; rc=1; fi
need "$d/core/agx_gpudiag_job.c" 'mmu fault snapshot (firmware stop, before the ack):'
[ $rc = 0 ] && echo "check_diag_wired: ok"
exit $rc
