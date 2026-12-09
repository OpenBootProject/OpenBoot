#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The MTP driver runs on a second core while the guest runs: once quiet it must not print.
#  1. Source: every print-capable call in ui_mtp_probe.c (printf, debug_printf, puts, putchar, iodev_console_write, lifeline_log_write,
#     ui_log, ui_event_push) is written as `if (!g_quiet) <call>(`, and there are exactly three such sites (MPRINTF, dlog, the event push).
#  2. Objects the service entry (ui_mtp_service) calls into: llvm-nm --undefined-only against an exact allow-list per object. The three
#     print-capable symbols ui_mtp_probe.o legitimately references (debug_printf, ui_log, ui_event_push, used by the bring-up before the
#     driver goes quiet) are in its list on purpose: step 1 is the proof that their call sites are gated. Any other new callee fails.
#     With any of these objects built, all of them must exist and llvm-nm must run: a missing object or tool fails, it never passes.
#  3. Reachability: ui_mtp_probe.c is compiled once more into a scratch object with the Makefile's own command (plus -DUI_HOST so that
#     UI_BX does not pin every function into one section, and -ffunction-sections); the relocations are walked from .text.ui_mtp_service
#     through every section it references, transitively, and the external symbols reached must not include the bring-up, allocation and
#     print symbols (`quiet: ui_mtp_service reaches <sym>`). The reached set is printed. Without clang or llvm-objdump this is a SKIP.
#     The fault recorder input_fault_record, called by the fault vectors on any stack, must be a leaf without calls or sp use (check_leaf).
#     The obhid claim hypercall (el2_obhid.c) runs at EL2 on a guest vCPU after the jump: el2_obhid.c is compiled the same way and walked
#     from .text.el2_obhid_claim and from .text.el2_obhid_claim_regs (the hypercall's entry) against the same deny list
#     (`quiet: el2_obhid_claim reaches <sym>`). The debug test-input registration hypercall of the same file (P:T16, el2_obhid_test_hvc) is
#     walked from .text.el2_obhid_test_hvc against that list plus every print name (el2_obhid.c has no gated print site), so
#     `quiet: el2_obhid_test_hvc reaches <sym>` names any print, allocation or bring-up call it could make.
#     The TB power service (TB_SVC_PWR, src/tbsvc/tbsvc_pwr*.c) answers the guest's TB_PWR hypercall on the calling vCPU: tbsvc_el2.c,
#     tbsvc.c, tbsvc_allow.c, tbsvc_pwr.c, tb_pwr_engine.c, tb_pwr_table.c, tb_acio_gates.c and tbsvc_pwr_el2.c are compiled the same way,
#     linked into one relocatable object (ld.lld -r) and walked from .text.tbsvc_el2_hvc, .text.tbsvc_pwr_handler and the hardware
#     callbacks the handler calls through pointers (pw_rd, pw_wr, pw_now, pw_trylock, pw_unlock, pw_irq_gate: the forwarded-interrupt gate of tbsvc_irq_el2.c) against the deny list plus every print
#     name, the waits (udelay, mdelay, poll32), the SMC, cio_reconfig, wait_nonfatal, vdd_cio, the PMGR acquire / release, the spinlock
#     (`quiet: tbsvc_pwr reaches <sym>`). tbsvc_pwr_park_all and tbsvc_pwr_el2_init are not roots: park runs with the guest gone and may wait
#     and print, init runs before the guest. Self-test: a print planted in tbsvc_pwr.c's static helper in_time is named.
#     The DP_CLK call (OB_DCPX + TB_SVC_PWR images: tbsvc_dpclk.c, tbsvc_dpclk_el2.c, dp_phyclk.c, dpclk_allow_t6050.c) is linked with the TB units
#     and walked from .text.tbsvc_dpclk_handler and its dc_hw_* callbacks against the same deny list (`quiet: tbsvc_dpclk reaches <sym>`).
#  3b. wfi: the linked image's disassembly is walked from input_core_main through bl and b targets; no `wfi` may be reachable outside
#     _deep_wfi_helper (the service core does not keep its GPRs across a bare EL2 wfi), and the helper must store x18-x30 before its wfi and
#     reload them after it. In an INPUT_SVC=tick image input_core_main is the launch helper (same walk, el2_vcpu_boot, the guest's start, not entered) and
#     the tick-hosted run's roots (el2_work_tick, ...) must reach no wfi at all. llvm-objdump cannot read the image's .rela.dyn, so a copy without that section is disassembled. Without the
#     image this is a SKIP.
#  4. Self-test: a planted ungated print in a scratch copy of the source, a planted print symbol or a new callee in a scratch object, a
#     missing object and a missing llvm-nm (also through the whole script on a scratch tree) must all fail, and so must a print planted
#     in a static helper of el2_obhid_claim in a scratch copy of el2_obhid.c, and a print planted in the static helper test_page_ok of
#     el2_obhid_test_hvc.
#  5. INPUT_SVC=tick (el2_input_svc.c, a development stream, not in every tree): its MTP round svc_round must take the
#     obhid claim, `if (el2_obhid_claim_take(...)) return ...;`, before it calls ui_mtp_service, or a claim never ends EL2's MTP service
#     in a tick image (el2_obhid.h). Checked in the source when the file exists, else a SKIP; the self-test plants both shapes.
# Usage: check_mtp_quiet.sh   (the object part is skipped without any firmware object; LLVM_NM and LLVM_OBJDUMP name the tools)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
src=$root/openboot/src/ui_mtp_probe.c
bld=$root/openboot/build
names='printf|debug_printf|puts|putchar|iodev_console_write|lifeline_log_write|ui_log|ui_event_push'
# ui_mtp_probe.o: its undefined symbols as built by `make USE_CLANG=1` (default and DCP_ZC=1 agree), plus the libc helpers a compiler
# may emit. Adding a callee means reviewing whether ui_mtp_service (drv_mailbox, drv_frames) can reach it while the guest runs.
probe_allow='adt|adt_get_reg|adt_getprop|adt_path_offset|adt_path_offset_trace|dapf_init|dart_enable_translation|dart_init_adt|dart_map'
probe_allow+='|dart_translate_silent|dbg_crc32|debug_printf|input_capture|input_status_init|mmu_add_mapping|mtfw_commit_bodies|mtfw_verdict|mtfw_watch|mtp_asc_notable'
probe_allow+='|mtp_budget_take|mtp_build_enable|mtp_build_frame|mtp_csum|mtp_dc_rx|mtp_frame_hdr|mtp_pool_take|mtp_rtkit_handle'
probe_allow+='|mtp_rtkit_init|mtp_rtkit_want_ep|smc_msg_initialize|smc_msg_key_info|smc_msg_write_key|smc_result|ticks_to_usecs'
probe_allow+='|timeout_calculate|timeout_expired|udelay|ui_clock_ms|ui_event_push|ui_log|ui_m|ui_mtfw_blob|ui_mtfw_blob_crc32'
probe_allow+='|ui_mtfw_blob_len|ui_mtfw_blob_sha256|memcpy|memset|memcmp'
# dbg_region_accepted: D_DART refuses to start the MTP without the DBG region (the pool and the tables lie in it), a data read of the bring-up path
probe_allow+='|dbg_region_accepted'
# log_verbose_mask: the console verbose switch (log_verbose.h), a plain data read that gates the traces; it prints nothing and the input core may read it
probe_allow+='|log_verbose_mask'
# dart_table_arena, dart_table_fallbacks: the dart-mtp tables go to the DBG region (D_DART, D_POOL, drv_fail); mmu_add_mapping was listed already
probe_allow+='|dart_table_arena|dart_table_fallbacks'
# dbg_snprintf and ui_diag_set: the failure line on screen (mtp_diag, gated by g_quiet, called from drv_fail and the bring-up only, never from the service core's drv_mailbox path while quiet)
probe_allow+='|dbg_snprintf|ui_diag_set'
# ob_layout: the DBG region base (DBG_REGION_BASE) is derived at the start of the boot (ob_layout.h) and read-only afterwards: a plain data read, prints nothing
probe_allow+='|ob_layout'
# mtfw_select, mtfw_word, mtfw_src_name, mtfw_slot_view (mtfw_src.c, pure; the slot view is a data read of obslot_boot): the trackpad firmware source, used by the bring-up before the driver goes quiet, never by the service entry
probe_allow+='|mtfw_select|mtfw_word|mtfw_src_name|mtfw_slot_view'
loop_allow='cpuperf_svc_hook|_deep_wfi_helper|el2_usbpt_kick_poll|ui_mtp_service|ui_clock_ms|input_cmd_poll|input_svc_account|input_idle_verdict|input_vectors|udelay|memset|memcpy'
# el2_usbpt_kick_poll (USBPT_PHY_KICK, el2_usbpt_kick.c): the one deliberate addition, the deferred PHY kick; it prints and writes the USB2 PHY of a passed port, guarded by check_usbpt_phykick.sh
# input_vectors.o: the quiet fault vectors call the page writer and read the page address, nothing else
vectors_allow='input_fault_record|input_fault_page'
# INPUT_SVC=tick (src/input_svc_tick.c, src/el2_input_svc.c): the pure run takes its clock and work through function pointers and calls only the accounting;
# the glue calls the service entry, the clock of the UI and the PHY-kick poll (which does not print in a tick image: check_usbpt_phykick.sh)
# the launch helper (input_loop.o of a tick image): the register-saving wfi, the one tick entry, its slot reader and the pure choice, the vCPU entry it becomes
# on the guest's CPU_ON, the clock, and the quiet fault vectors
helper_allow='_deep_wfi_helper|el2_work_tick|smp_posted|helper_next|el2_vcpu_boot|ticks_to_usecs|input_vectors'
svctick_allow='input_svc_account'
svcglue_allow='el2_usbpt_kick_poll|ui_mtp_service|ui_clock_ms|input_svc_tick_run|input_svc_claim_inline'
# what ui_mtp_service must never reach: bring-up (mapping, DART, DAPF, SMC, ADT), allocation and every way to print
reach_deny='mmu_add_mapping|dart_map|dart_init_adt|dart_enable_translation|dapf_init|smc_msg_initialize|smc_msg_write_key|smc_msg_key_info|adt_path_offset|adt_getprop|heapblock_alloc|malloc|memalign|puts|putchar|iodev_console_write|lifeline_log_write'
# the obhid test-input registration (el2_obhid_test_hvc, P:T16): the same list and every print name, gated or not
test_hvc_deny="$reach_deny|$names"
# the TB power hypercall (TB_SVC_PWR): no print, wait, SMC, PMGR blocking path, spinlock or allocation on the guest's vCPU
tbpwr_deny="$reach_deny|$names|udelay|mdelay|poll32|smc_[a-z_0-9]*|snprintf|vsnprintf|dbg_snprintf|cio_reconfig|wait_nonfatal|vdd_cio|pmgr_acquire|pmgr_release|pmgr_ps_info_id|pmgr_dev_describe|spin_lock|spin_trylock|spin_unlock|adt_get_reg|adt_path_offset_trace"
tbpwr_units='tbsvc/tbsvc_el2 tbsvc/tbsvc tbsvc/tbsvc_allow tbsvc/tbsvc_pwr soc/t6050/tb_pwr_engine soc/t6050/tb_pwr_table soc/t6050/tb_acio_gates tbsvc/tbsvc_pwr_el2 tbsvc/tbsvc_hpm tbsvc/tbsvc_dart tbsvc/tbsvc_rc tbsvc/tbsvc_rc_el2 tbsvc/tbsvc_irq tbsvc/tbsvc_irq_el2'
tbpwr_roots='.text.tbsvc_el2_hvc .text.tbsvc_pwr_handler .text.pw_rd .text.pw_wr .text.pw_now .text.pw_cost .text.pw_trylock .text.pw_unlock .text.tbsvc_hpm_handler .text.tbdart_handler .text.tbrc_handler .text.tbsvc_p0_handle_dabort .text.rc_rd .text.rc_wr .text.rc_now .text.pw_irq_gate .text.tbsvc_irq_el2_gate'
# the HPM live ops of TB_HPM_ACK (tbsvc_hpm_el2.c live_op, reached through the handler's pointer) and the tick's part of the job engine: ENABLE / DISABLE /
# SERVICE are START ops (HP-polish item d): the hypercall touches MMIO words and records a job, no SPMI transfer and no wait; the transfers run in
# tbsvc_hpm_el2_work (el2_work_tick) as visits of the job engine (tbsvc_hpm_job.c, hpm_mediator.c) through the transfer callbacks x_begin / x_step, which
# are reached through a pointer table and so named as roots. All of them are walked with the full list of tbpwr_deny: no print, no wait (udelay too), no lock.
# spmi.c (spmi_async_begin / spmi_async_poll: no wait, no print) and hpm_debug.c are outside the walk (external symbols). The IRQ path
# (tbsvc_hpm_irq_event, from the take) is walked with the same list.
tbhpm_units='tbsvc/tbsvc_hpm_el2 tbsvc/tbsvc_hpm_job tbcore/hpm_mediator'
tbhpm_live_roots='.text.tbsvc_hpm_ack_handler .text.live_op .text.tbsvc_hpm_el2_work .text.x_begin .text.x_step'
tbhpm_irq_roots='.text.tbsvc_hpm_irq_event'
tbhpm_deny="$tbpwr_deny"
# the DP_CLK call (TB_SVC call 7, OB_DCPX + TB_SVC_PWR images: tbsvc_dpclk.c, tbsvc_dpclk_el2.c, dp_phyclk.c, dpclk_allow_t6050.c): the handler and the
# callbacks it reaches through the hw table run on the guest's vCPU in the HVC; the pointer-table callbacks are named as roots. Same deny list as TB_PWR: no
# print, no wait (not even udelay / poll32), no lock beyond the try-lock atomic, no allocation. tbsvc_dpclk_el2_init runs before the guest and is not a root.
tbdpclk_units='tbsvc/tbsvc_dpclk tbsvc/tbsvc_dpclk_el2 soc/t6050/dpclk_allow_t6050 tbcore/dp_phyclk'
tbdpclk_roots='.text.tbsvc_dpclk_handler .text.dc_hw_rd .text.dc_hw_wr .text.dc_hw_now .text.dc_hw_trylock .text.dc_hw_unlock .text.dc_hw_bound'
nm=${LLVM_NM:-llvm-nm}
objcopy=${LLVM_OBJCOPY:-llvm-objcopy}
objdump=${LLVM_OBJDUMP:-llvm-objdump}
fail=0
skipped=()

# check_src FILE: prints a message per ungated print site; returns 1 on any, or when the site count is not 3.
check_src() {
    local f=$1 n=0 bad=0 ln line
    while IFS=: read -r ln line; do
        n=$((n + 1))
        if ! grep -qE "if \(!g_quiet\)[[:space:]]*($names)[[:space:]]*\(" <<<"$line"; then
            echo "quiet: $(basename "$f"):$ln: $line" >&2
            bad=1
        fi
    done < <(grep -nE "(^|[^_[:alnum:]])($names)[[:space:]]*\(" "$f" || true)
    [ "$n" = 3 ] || { echo "check_mtp_quiet: $n output sites in $(basename "$f"), expected 3" >&2; bad=1; }
    return $bad
}

# check_obj OBJ ALLOW-REGEX-OF-SYMBOLS: every undefined symbol must match the allow list. A missing object or a failing llvm-nm
# is a failure, never an empty symbol list.
check_obj() {
    local o=$1 allow=$2 s out bad=0
    if [ ! -f "$o" ]; then
        echo "quiet: $(basename "$o") is missing" >&2
        return 1
    fi
    out=$("$nm" --undefined-only "$o") || { echo "quiet: $nm failed on $o" >&2; return 1; }
    for s in $(awk '{print $2}' <<<"$out"); do
        grep -qxE "$allow" <<<"$s" || { echo "quiet: $(basename "$o") references $s" >&2; bad=1; }
    done
    return $bad
}

# check_leaf OBJ FUNC: FUNC is a leaf that does not touch the stack (no call, no jump through a relocation, no sp). The fault vectors call
# input_fault_record on whatever stack the core had, which may be the cause of the fault.
check_leaf() {
    local o=$1 f=$2 dis
    [ -f "$o" ] || return 0 # a missing object is check_obj's failure
    dis=$("$objdump" -dr --disassemble-symbols="$f" "$o") || { echo "quiet: $objdump failed on $o" >&2; return 1; }
    grep -q "<$f>:" <<<"$dis" || { echo "quiet: $f is not in $(basename "$o")" >&2; return 1; }
    if grep -qE '[[:space:]](bl|blr|br)[[:space:]]|R_AARCH64_(CALL26|JUMP26)|[^[:alnum:]_](w?sp)([^[:alnum:]_]|$)' <<<"${dis#*<$f>:}"; then
        echo "quiet: $f calls or uses the stack" >&2
        return 1
    fi
}

# check_objects DIR: the five objects of the service path against their lists; 1 on any violation or missing piece.
check_objects() {
    local d=$1 rc=0
    check_obj "$d/ui_mtp_core.o" 'memcpy|memset|memcmp' || rc=1
    check_obj "$d/input_ring.o" 'dbg_crc32|memcpy|memset|memcmp' || rc=1
    check_leaf "$d/input_ring.o" input_fault_record || rc=1
    check_obj "$d/ui_mtp_probe.o" "$probe_allow" || rc=1
    if [ "$(cat "$d/input_svc_mode" 2>/dev/null)" = tick ]; then
        # an INPUT_SVC=tick image: no service core; input_loop.o is the launch helper (el2_work_tick, the spin-table slot, the vCPU entry), and the
        # tick-hosted run and its glue serve from the vCPU ticks
        check_obj "$d/input_loop.o" "$helper_allow" || rc=1
        check_obj "$d/input_vectors.o" "$vectors_allow" || rc=1
        check_obj "$d/input_svc_tick.o" "$svctick_allow" || rc=1
        check_obj "$d/el2_input_svc.o" "$svcglue_allow" || rc=1
        check_obj "$d/el2_work.o" 'cpuperf_tick_hook|el2_input_svc_tick|wdt_tick_check|el2_tick_status_tick|el2_con_relay_tick|tbsvc_hpm_el2_work' || rc=1 # the one tick entry: its three parts and nothing else
    else
        check_obj "$d/input_loop.o" "$loop_allow" || rc=1
        check_obj "$d/input_vectors.o" "$vectors_allow" || rc=1
    fi
    # mtfw_load.o (the trackpad load steps, pure; P:T13 also reaches mtfw_tp_loaded_flag from the launch path): no callee but the libc helpers
    check_obj "$d/mtfw_load.o" 'memcpy|memset|memcmp' || rc=1
    return $rc
}

# reach_walk OBJ ROOT-SECTION: the external (undefined) symbols reachable from ROOT-SECTION through relocations, one per line, sorted.
# A relocation names a section (a local function or datum) or a symbol; a symbol defined in the object is followed into its section.
# llvm-objdump -t puts `.hidden`, `.protected` or `.internal` between the size and the name; ui.h declares everything hidden.
# A missing root section or a failing llvm-objdump is a failure with no output.
reach_walk() {
    local o=$1 root=$2 t r
    t=$("$objdump" -t "$o") || return 1
    r=$("$objdump" -r "$o") || return 1
    { sed 's/^/S /' <<<"$t"; sed 's/^/R /' <<<"$r"; } | awk -v root="$root" -v showloc="${REACH_LOCALS:-0}" '
        $1 == "S" && NF >= 4 { k = NF - 2; if ($(NF - 1) ~ /^\.(hidden|protected|internal)$/) k = NF - 3; sec[$NF] = $k; defd[$k] = 1 }
        $1 == "R" && $2 == "RELOCATION" { cur = $5; gsub(/[\[\]:]/, "", cur); known[cur] = 1; next }
        $1 == "R" && NF == 4 && $2 ~ /^[0-9a-f]+$/ { v = $4; sub(/[+-]0x[0-9a-f]+$/, "", v); rel[cur, ++nrel[cur]] = v }
        END {
            if (!(root in known) && !(root in defd)) exit 2
            queue[qn = 1] = root; seen[root] = 1
            for (qi = 1; qi <= qn; qi++) {
                s = queue[qi]
                for (i = 1; i <= nrel[s]; i++) {
                    v = rel[s, i]; tgt = ""
                    if (substr(v, 1, 1) == ".") tgt = v
                    else if ((v in sec) && sec[v] != "*UND*") tgt = sec[v]
                    else ext[v] = 1
                    if (tgt != "" && !(tgt in seen)) { seen[tgt] = 1; queue[++qn] = tgt }
                }
            }
            for (e in ext) print e
            if (showloc == 1) for (e in seen) print "sec:" e
        }' | sort
    return "${PIPESTATUS[1]}"
}

# reach_check OBJ ROOT-SECTION DENY-REGEX LABEL: prints the reached set once and `quiet: <label> reaches <sym>` per denied symbol; 1 on any.
reach_check() {
    local o=$1 root=$2 deny=$3 label=$4 out s bad=0
    out=$(reach_walk "$o" "$root") || { echo "quiet: cannot walk the relocations of $(basename "$o") from $root" >&2; return 1; }
    echo "check_mtp_quiet: $label reaches $(tr '\n' ' ' <<<"$out" | sed 's/ $//; s/ /, /g')"
    for s in $out; do
        grep -qxE "$deny" <<<"$s" && { echo "quiet: $label reaches $s" >&2; bad=1; }
    done
    return $bad
}

# wfi_reach DIS ROOT HELPER: DIS is llvm-objdump -d text of a linked image. Prints `<function>` for every function reachable from ROOT
# (through bl, and b to another function; calls through registers are not followed) that holds a wfi, other than HELPER, which is not
# entered (a regex over the whole name: `a|b` stops at either). Prints `!root` and returns 2 when ROOT is not in DIS.
wfi_reach() {
    awk -v root="$2" -v helper="$3" '
        /^[0-9a-f]+ <[^>]+>:$/ { f = $2; gsub(/[<>:]/, "", f); known[f] = 1; next }
        $0 ~ /^[[:space:]]+[0-9a-f]+:/ && f != "" {
            if ($0 ~ /[[:space:]]wfi[[:space:]]*$/) hasw[f] = 1
            if ($0 ~ /[[:space:]]b(l)?[[:space:]]+0x[0-9a-f]+ <[^>]+>/) {
                t = $0; sub(/.*</, "", t); sub(/>.*/, "", t); sub(/[+-]0x[0-9a-f]+$/, "", t)
                if (t != f) edge[f, ++ne[f]] = t
            }
        }
        END {
            if (!(root in known)) { print "!root"; exit 2 }
            queue[qn = 1] = root; seen[root] = 1
            for (qi = 1; qi <= qn; qi++) {
                s = queue[qi]
                if (s ~ ("^(" helper ")$")) continue
                if (s in hasw) print s
                for (i = 1; i <= ne[s]; i++) { t = edge[s, i]; if (!(t in seen)) { seen[t] = 1; queue[++qn] = t } }
            }
        }' <<<"$1"
}

# check_helper DIS HELPER: inside HELPER the registers x18..x30 are all stored by stp before the wfi and all loaded by ldp after it.
check_helper() {
    local blk
    blk=$(awk -v h="$2" '/^[0-9a-f]+ <[^>]+>:$/ { on = ($2 == "<" h ">:"); next } on { print }' <<<"$1")
    [ -n "$blk" ] || { echo "quiet: $2 is not in the image" >&2; return 1; }
    awk '
        function mark(set, line,   r, n) {
            n = split(line, r, /[[:space:],\[\]]+/)
            for (i = 1; i <= n; i++) if (r[i] ~ /^x[0-9]+$/) set[r[i]] = 1
        }
        /[[:space:]]wfi[[:space:]]*$/ { nw++; seen_w = 1; next }
        /[[:space:]]stp[[:space:]]/ && !seen_w { mark(st, $0) }
        /[[:space:]]ldp[[:space:]]/ && seen_w { mark(ld, $0) }
        /[[:space:]]ret[[:space:]]*$/ { nret++ }
        END {
            bad = (nw != 1 || nret < 1)
            for (n = 18; n <= 30; n++) if (!(("x" n) in st) || !(("x" n) in ld)) bad = 1
            exit bad
        }' <<<"$blk" || { echo "quiet: $2 does not save and restore x18-x30 around exactly one wfi" >&2; return 1; }
}

# check_wfi DIS ROOT HELPER: 0 when no wfi is reachable from ROOT outside HELPER and HELPER keeps x18-x30.
check_wfi() {
    local out f rc=0
    out=$(wfi_reach "$1" "$2" "$3"); [ $? -eq 0 ] || { echo "quiet: $2 is not in the image" >&2; return 1; }
    for f in $out; do echo "quiet: a bare wfi is reachable from $2 in $f" >&2; rc=1; done
    check_helper "$1" "$3" || rc=1
    return $rc
}

# image_dis ELF: the disassembly of ELF without .rela.dyn (llvm-objdump aborts on the image's one); 1 on any tool failure.
image_dis() {
    local e=$1 t
    t=$(mktemp -d) || return 1
    if "$objcopy" --remove-section=.rela.dyn "$e" "$t/i.elf" 2>/dev/null && "$objdump" -d --no-show-raw-insn "$t/i.elf" 2>/dev/null; then
        rm -rf "$t"
    else
        rm -rf "$t"
        return 1
    fi
}

# scratch_tree: a copy of src, sysinc, config.h, include, uefi/OpenBootPkg/Include and win/input/obhid/core with an EMPTY build/build_cfg.h, so that units which include it through release_gate.h
# compile in the default configuration without depending on openboot/build (absent in a clean export, or holding `#define RELEASE`
# after a RELEASE=1 build: the walk from el2_obhid_test_hvc needs the default object). Made once; the path is in $scratch_dir.
scratch_dir=""
scratch_tree() {
    [ -n "$scratch_dir" ] && return 0
    local d
    d=$(mktemp -d) || return 1
    mkdir -p "$d/openboot/build" "$d/include" || return 1
    cp -R "$root/openboot/src" "$root/openboot/sysinc" "$root/openboot/config.h" "$d/openboot/" || return 1
    cp -R "$root/include/." "$d/include/" || return 1
    mkdir -p "$d/uefi/OpenBootPkg" "$d/win/input/obhid" || return 1
    cp -R "$root/uefi/OpenBootPkg/Include" "$d/uefi/OpenBootPkg/" || return 1
    cp -R "$root/win/input/obhid/core" "$d/win/input/obhid/" || return 1
    # an empty dbg_cfg.h: the default configuration (ui_mtp_probe.c includes dbg/dbg_config.h for SMC_INIT_PROBE)
    : >"$d/openboot/build/build_cfg.h"
    : >"$d/openboot/build/dbg_cfg.h"
    scratch_dir=$d
}

# scratch_obj OUT NAME [SRC]: src/NAME.c (or SRC in its place) compiled with the Makefile's own command for build/NAME.o into OUT,
# run in the scratch tree (default configuration). 0 done, 2 not possible (no Makefile).
scratch_obj() {
    local out=$1 name=$2 alt=${3:-} line a args=() skip=0
    [ -f "$root/openboot/Makefile" ] || return 2
    scratch_tree || return 1
    line=$(env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -B -C "$root/openboot" USE_CLANG=1 ${scratch_mkvars:-} "build/$name.o" 2>/dev/null |
        grep -E "^[^ ]*clang[^ ]* .*src/$name\\.c" | head -n 1)
    [ -n "$line" ] || return 1
    eval "a=($line)"
    for t in "${a[@]}"; do
        if [ "$skip" = 1 ]; then skip=0; continue; fi
        case $t in
            -MMD|-MP) ;;
            -MF|-MQ|-o) skip=1 ;;
            src/$name.c) args+=("${alt:-$t}") ;;
            *) args+=("$t") ;;
        esac
    done
    # the switches an image's Makefile line puts into build/dbg_cfg.h (scratch_dbgdefs): written for this compile only
    for t in ${scratch_dbgdefs:-}; do echo "#define $t"; done >"$scratch_dir/openboot/build/dbg_cfg.h"
    (cd "$scratch_dir/openboot" && "${args[@]}" -DUI_HOST -ffunction-sections -o "$out") >/dev/null 2>&1
    skip=$?
    : >"$scratch_dir/openboot/build/dbg_cfg.h"
    return $skip
}

# probe_scratch DIR: ui_mtp_probe.c compiled with the Makefile's own command into DIR/probe.o. 0 done, 2 not possible (no Makefile).
probe_scratch() {
    scratch_obj "$1/probe.o" ui_mtp_probe
}

# tbpwr_obj OUT [PWRSRC]: the TB_SVC_PWR units compiled with the Makefile's command (tbsvc_pwr.c replaced by PWRSRC if given) and linked with
# ld.lld -r into OUT. 0 done, 2 not possible (no Makefile or no ld.lld), 1 a unit does not compile or link.
tbpwr_obj() {
    local out=$1 alt=${2:-} althpm=${3:-} u objs=() r
    command -v "${LLVM_LD:-ld.lld}" >/dev/null 2>&1 || return 2
    for u in $tbpwr_units ${tbpwr_extra:-}; do
        if [ "$u" = tbsvc/tbsvc_pwr ] && [ -n "$alt" ]; then scratch_obj "$out.${u//\//_}.o" "$u" "$alt"
        elif [ "$u" = tbsvc/tbsvc_hpm ] && [ -n "$althpm" ]; then scratch_obj "$out.${u//\//_}.o" "$u" "$althpm"; else scratch_obj "$out.${u//\//_}.o" "$u"; fi
        r=$?
        [ $r = 0 ] || return $r
        objs+=("$out.${u//\//_}.o")
    done
    "${LLVM_LD:-ld.lld}" -r -o "$out" "${objs[@]}" >/dev/null 2>&1 || return 1
}
# tbpwr_check OBJ LABEL: every root of the TB_PWR hypercall reaches nothing on tbpwr_deny; 1 on any (or a missing root)
tbpwr_check() {
    local o=$1 label=$2 r rc=0
    for r in $tbpwr_roots; do
        reach_check "$o" "$r" "$tbpwr_deny" "$label" || rc=1
    done
    return $rc
}

# dcpx_service in DCPX_F_NOWAIT mode (src/dcpx/dcpx.c, run from an EL2 tick on one core): no print, no wait, no allocation. The walk starts at
# .text.dcpx_service and follows relocations only, so the loud paths must sit behind a pointer (z.log -> log_console, z.tx_wait -> tx_wait) and
# the walk must not reach their sections. External: the print names, udelay / mdelay, the locks and the bring-up list; local sections: the
# waiting send, the loud sink, the pump and the A2I wait (the budget loop is a deadline read inside them). vsnprintf formats into the ring and is allowed.
dcpx_deny="$reach_deny|$names|udelay|mdelay|poll32|spin_lock|spin_trylock|spin_unlock|malloc|calloc|realloc|memalign|free|parse_epic_service_init"
dcpx_deny_sec='^sec:\.text\.(mb_send|tx_wait|log_console|pump|a2i_wait|budget|over_budget|dcpx_pump|dcpx_attach|dcpx_port_send|dcpx_mode)$'
# dcpx_check OBJ LABEL [ROOT...]: the external set against dcpx_deny and the local sections against dcpx_deny_sec, from each root (default: the
# service entry); 1 on any. The W2 no-wait entries dcpx_port_post, dcpx_port_result and dcpx_call_finish (W2c: dcpx_ib_post, dcpx_ib_result, dcpx_ib_rx, dcpx_ib_abandon, dcpx_ib_lists; W3: dcpx_ib_post_layer and the no-wait DART primitives dcpx_dart_*) run on the same tick and are walked the same way.
dcpx_roots='.text.dcpx_service .text.dcpx_port_post .text.dcpx_port_result .text.dcpx_port_abandon .text.dcpx_call_finish .text.dcpx_ib_post .text.dcpx_ib_result .text.dcpx_ib_rx .text.dcpx_ib_abandon .text.dcpx_ib_lists .text.dcpx_ib_post_layer .text.dcpx_dart_map_nw .text.dcpx_dart_unmap_nw .text.dcpx_dart_flush_post .text.dcpx_dart_flush_busy .text.dcpx_dart_probe'
dcpx_check() {
    local o=$1 label=$2 out s r bad=0
    shift 2
    [ $# -gt 0 ] || set -- $dcpx_roots
    for r in "$@"; do
        reach_check "$o" "$r" "$dcpx_deny" "$label ${r#.text.}" || bad=1
        out=$(REACH_LOCALS=1 reach_walk "$o" "$r") || { echo "quiet: cannot walk $label from $r" >&2; return 1; }
        for s in $out; do
            grep -qE "$dcpx_deny_sec" <<<"$s" && { echo "quiet: $label ${r#.text.} reaches ${s#sec:.text.}" >&2; bad=1; }
        done
    done
    return $bad
}

# The OB_DCPX glue (src/dcpx/dcpx_el2.c, an OB_DCPX=1 image): the tick and the HVC entries run on a guest vCPU, so they reach no print, wait, allocation or
# loud sink either. Compiled with the Makefile's command of an OB_DCPX image (scratch_mkvars), walked from dcpx_el2_tick (which reaches tick_link and tick_mode), dcpx_el2_ext and dcpx_el2_svc. W2c: compiled with OB_DCPX_AUTOMODE=1, so the start of the mode machine is walked too.
# The try-locks are allowed here (the glue is made of them); a waiting lock, the delays and the bring-up names are not. dcpx_service and the AP post
# entries are other objects (walked above).
dcpxel2_deny="$reach_deny|$names|udelay|mdelay|poll32|spin_lock|calloc|realloc|free|parse_epic_service_init|dcpx_attach|dcpx_port_send|dcpx_pump|dcpx_mode|el2_vgic_spi_line_now|el2_vgic_spi_pulse_now"
dcpxel2_roots='.text.dcpx_el2_tick .text.dcpx_el2_ext .text.dcpx_el2_svc .text.dcpx_el2_dpx_bound .text.dcpx_el2_dpev_ack .text.dcpx_el2_set_dp_ports .text.dcpx_el2_note_raised'
# W3 A4: the map / unmap / show / gate answers, the flip-core sync / job effect, the job step, the slot admission and the hot scheduler are roots too.
# W2b: the pure core's entries that the tick and the HVC run through a pointer (the handler table: call, syslog) or directly (events, settle, the tail drop) are walked
# from their own object, with the same deny list as dcpx_service (no print, wait, allocation, lock)
dcpxcore_roots='.text.dcpx_svc_sess_on_call .text.dcpx_svc_sess_on_syslog .text.dcpx_svc_sess_take_events .text.dcpx_svc_sess_settle .text.dcpx_fwd_drop_tail .text.dcpx_fwd_reply .text.dcpx_fwd_expire .text.dcpx_svc_ext2 .text.dcpx_mm_start .text.dcpx_mm_next .text.dcpx_mm_on_result .text.dcpx_mm_take_abandon .text.dcpx_mm_sync .text.dcpx_mm_busy .text.dcpx_svc_map .text.dcpx_svc_unmap .text.dcpx_svc_show .text.dcpx_svc_gate .text.dcpx_svc_status .text.dcpx_svc_modes .text.dcpx_svc_set_mode_decide .text.dcpx_xf_sync .text.dcpx_xf_job_finish .text.dcpx_xf_request_mode .text.dcpx_svc_ev_word .text.dcpx_dev_note .text.dcpx_mapjob_step .text.dcpx_slot_admit .text.dcpx_sched_pick'
dcpxel2_check() {
    local o=$1 label=$2 r rc=0
    for r in $dcpxel2_roots; do
        reach_check "$o" "$r" "$dcpxel2_deny" "$label ${r#.text.}" || rc=1
    done
    return $rc
}

check_src "$src" || fail=1

# tick_hook FILE: 0 when svc_round in FILE takes the obhid claim before its ui_mtp_service call, 1 otherwise (also with no svc_round)
tick_hook() {
    awk '/^static u32 svc_round\(/ { f = 1; next }
         f && /^}/ { exit }
         f && pend { if (/^[ \t]*return/) hook = 1; pend = 0 }
         f && !svc && /if \(el2_obhid_claim_take\(.*\)\)/ { if (/\) *return/) hook = 1; else pend = 1 }
         f && /ui_mtp_service\(/ { svc = 1 }
         END { exit !(hook && svc) }' "$1"
}
tickok=""
if [ -f "$root/openboot/src/el2_input_svc.c" ]; then
    if tick_hook "$root/openboot/src/el2_input_svc.c"; then
        tickok="; the tick-hosted svc_round takes the obhid claim before ui_mtp_service"
    else
        echo "check_mtp_quiet: el2_input_svc.c: svc_round does not take the obhid claim (el2_obhid_claim_take) before ui_mtp_service" >&2
        fail=1
    fi
else
    skipped+=("obhid claim hook of the tick-hosted service: no el2_input_svc.c in this tree")
fi

objok=""
wfiok=""
tbpwrok=""
dcpxok=""
dcpxcoreok=""
if [ -f "$bld/ui_mtp_core.o" ] || [ -f "$bld/input_ring.o" ] || [ -f "$bld/ui_mtp_probe.o" ] || [ -f "$bld/input_loop.o" ] ||
   [ -f "$bld/input_vectors.o" ] || [ -f "$bld/el2_input_svc.o" ]; then
    if check_objects "$bld"; then
        objok="; ui_mtp_core.o, input_ring.o, ui_mtp_probe.o, input_loop.o, input_vectors.o (or, in a tick image, input_svc_tick.o and el2_input_svc.o) and mtfw_load.o reference only their allow-lists"
    else
        fail=1
    fi
else
    skipped+=("object allow-lists: no firmware build")
    skipped+=("input_loop.o, input_vectors.o: no firmware build")
fi

# No wfi on the service-core path outside the register-saving helper.
elf=$bld/openboot-raw.elf
if [ -f "$elf" ]; then
    if dis=$(image_dis "$elf") && [ -n "$dis" ]; then
        if grep -q '<el2_input_svc_tick>:' <<<"$dis"; then
            # an INPUT_SVC=tick image: no wfi at all may be reachable from the tick-hosted run (it runs in a guest core's EL2 tick)
            # (the run calls its work through function pointers, which the walk does not follow: the two callbacks are roots too)
            wfi_out=""
            for root_fn in el2_work_tick el2_input_svc_tick svc_round svc_late wdt_tick_check; do
                one=$(wfi_reach "$dis" "$root_fn" _none_) || { echo "quiet: $root_fn is not in the image" >&2; fail=1; }
                wfi_out+="$one "
            done
            # the launch helper (input_core_main of a tick image): its only wfi is the register-saving helper's; el2_vcpu_boot is not entered, it is the
            # guest's start (a CPU_ON), whose own WFI trap is not the helper's wait
            one=$(wfi_reach "$dis" input_core_main '_deep_wfi_helper|el2_vcpu_boot') || { echo "quiet: input_core_main is not in the image" >&2; fail=1; }
            wfi_out+="$one "
            check_helper "$dis" _deep_wfi_helper || fail=1
            if [ -z "${wfi_out// /}" ]; then
                wfiok="; no wfi reachable from el2_work_tick, el2_input_svc_tick, svc_round, svc_late or wdt_tick_check, none from the launch helper outside _deep_wfi_helper (which keeps x18-x30)"
            else
                for wf in $wfi_out; do echo "quiet: a wfi is reachable from the tick-hosted service run in $wf" >&2; done
                fail=1
            fi
        elif check_wfi "$dis" input_core_main _deep_wfi_helper; then
            wfiok="; no bare wfi reachable from input_core_main, _deep_wfi_helper keeps x18-x30"
        else
            fail=1
        fi
    else
        echo "check_mtp_quiet: cannot disassemble $elf (llvm-objcopy or llvm-objdump failed)" >&2
        fail=1
    fi
else
    skipped+=("wfi walk: no openboot-raw.elf")
fi

# ui_mtp_service reaches nothing that maps, allocates, talks to the SMC or prints. The scratch tree of the self-test has no Makefile.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp" "$scratch_dir"' EXIT
if command -v clang >/dev/null 2>&1 && command -v "$objdump" >/dev/null 2>&1; then
    probe_scratch "$tmp"
    case $? in
        0) reach_check "$tmp/probe.o" .text.ui_mtp_service "$reach_deny" "ui_mtp_service" || fail=1 ;;
        2) skipped+=("ui_mtp_service relocation walk: no openboot Makefile") ;;
        *) echo "check_mtp_quiet: cannot compile ui_mtp_probe.c with the Makefile's command" >&2; fail=1 ;;
    esac
    # the obhid claim hypercall, on a guest vCPU after the jump: the same deny list
    scratch_obj "$tmp/el2_obhid.o" el2_obhid
    case $? in
        0) reach_check "$tmp/el2_obhid.o" .text.el2_obhid_claim "$reach_deny" "el2_obhid_claim" || fail=1
           # the hypercall's own entry, el2_obhid_claim_regs (el2_guest.c guest_hvc): the claim plus the stored record flags
           reach_check "$tmp/el2_obhid.o" .text.el2_obhid_claim_regs "$reach_deny" "el2_obhid_claim_regs" || fail=1
           # the debug test-input registration (el2_guest.c guest_hvc, EL2_HVC_FID_OBHID_TEST): one mailbox store, nothing else
           reach_check "$tmp/el2_obhid.o" .text.el2_obhid_test_hvc "$test_hvc_deny" "el2_obhid_test_hvc" || fail=1 ;;
        2) skipped+=("el2_obhid_claim relocation walk: no openboot Makefile") ;;
        *) echo "check_mtp_quiet: cannot compile el2_obhid.c with the Makefile's command" >&2; fail=1 ;;
    esac
    # the TB power hypercall (TB_SVC_PWR): its units linked into one object, walked from the entry, the handler and the callbacks
    if [ -f "$root/openboot/src/tbsvc/tbsvc_pwr.c" ]; then
        tbpwr_obj "$tmp/tbpwr.o"
        case $? in
            0) if tbpwr_check "$tmp/tbpwr.o" tbsvc_pwr; then tbpwrok="; the TB_PWR hypercall (tbsvc_el2_hvc, tbsvc_pwr_handler, its callbacks) reaches no print, wait, SMC, PMGR blocking path or lock"; else fail=1; fi ;;
            2) skipped+=("tbsvc_pwr relocation walk: no openboot Makefile or no ld.lld") ;;
            *) echo "check_mtp_quiet: cannot compile or link the TB_SVC_PWR units with the Makefile's command" >&2; fail=1 ;;
        esac
        # the HPM live ops (TB_HPM_ACK) and the HPM IRQ path: the TB units plus tbsvc_hpm_el2.c
        tbpwr_extra=$tbhpm_units tbpwr_obj "$tmp/tbhpm.o"
        case $? in
            0) hrc=0
               for r in $tbhpm_live_roots; do reach_check "$tmp/tbhpm.o" "$r" "$tbhpm_deny" tbsvc_hpm_live || hrc=1; done
               for r in $tbhpm_irq_roots; do reach_check "$tmp/tbhpm.o" "$r" "$tbpwr_deny" tbsvc_hpm_irq || hrc=1; done
               if [ $hrc = 0 ]; then tbpwrok+="; the HPM live ops, the tick's job visits and the transfer steps reach no print, lock or wait (not even udelay), the HPM IRQ path none"; else fail=1; fi ;;
            2) skipped+=("tbsvc_hpm_el2 relocation walk: no openboot Makefile or no ld.lld") ;;
            *) echo "check_mtp_quiet: cannot compile or link tbsvc_hpm_el2.c with the TB units" >&2; fail=1 ;;
        esac
        # the DP_CLK call: the TB units plus its own four
        if [ -f "$root/openboot/src/tbsvc/tbsvc_dpclk.c" ]; then
            tbpwr_extra=$tbdpclk_units tbpwr_obj "$tmp/tbdpclk.o"
            case $? in
                0) drc=0
                   for r in $tbdpclk_roots; do reach_check "$tmp/tbdpclk.o" "$r" "$tbpwr_deny" tbsvc_dpclk || drc=1; done
                   if [ $drc = 0 ]; then tbpwrok+="; the DP_CLK call (tbsvc_dpclk_handler and its callbacks) reaches no print, lock or wait (not even udelay / poll32)"; else fail=1; fi ;;
                2) skipped+=("tbsvc_dpclk relocation walk: no openboot Makefile or no ld.lld") ;;
                *) echo "check_mtp_quiet: cannot compile or link the DP_CLK units with the TB units" >&2; fail=1 ;;
            esac
        fi
    else
        skipped+=("tbsvc_pwr relocation walk: no src/tbsvc/tbsvc_pwr.c in this tree")
    fi
    # dcpx_service in no-wait mode: the object compiled with the Makefile's command, walked from the service entry
    dcpxok=""
    if [ -f "$root/openboot/src/dcpx/dcpx.c" ]; then
        scratch_obj "$tmp/dcpx.o" dcpx/dcpx
        case $? in
            0) if dcpx_check "$tmp/dcpx.o" dcpx; then dcpxok="; dcpx_service (no-wait mode) reaches no print, wait, allocation or loud sink"; else fail=1; fi ;;
            2) skipped+=("dcpx_service relocation walk: no openboot Makefile") ;;
            *) echo "check_mtp_quiet: cannot compile dcpx.c with the Makefile's command" >&2; fail=1 ;;
        esac
    else
        skipped+=("dcpx_service relocation walk: no src/dcpx/dcpx.c in this tree")
    fi
    # dcpx_el2.c in an OB_DCPX image: the tick and the HVC entries
    dcpxel2ok=""
    if [ -f "$root/openboot/src/dcpx/dcpx_el2.c" ]; then
        scratch_mkvars='DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=1 OB_DCPX_LAB_GOP=1' scratch_dbgdefs='OBLINK DCP_ZC OB_DCP_FLIP PMU_RTC OB_DCPX OB_DCPX_AUTOMODE OB_DCPX_LAB_GOP' scratch_obj "$tmp/dcpx_el2.o" dcpx/dcpx_el2
        case $? in
            0) if dcpxel2_check "$tmp/dcpx_el2.o" dcpx_el2; then dcpxel2ok="; the OB_DCPX tick and HVC entries (dcpx_el2_tick, dcpx_el2_ext, dcpx_el2_svc) reach no print, wait, allocation or waiting lock"; else fail=1; fi ;;
            2) skipped+=("dcpx_el2 relocation walk: no openboot Makefile") ;;
            *) echo "check_mtp_quiet: cannot compile dcpx_el2.c with the Makefile's command (OB_DCPX=1)" >&2; fail=1 ;;
        esac
    else
        skipped+=("dcpx_el2 relocation walk: no src/dcpx/dcpx_el2.c in this tree")
    fi
    # dcpx_svc_core.c: the handler entries, events, settle and the forward queue the tick and the HVC reach
    dcpxcoreok=""
    if [ -f "$root/openboot/src/dcpx/dcpx_svc_core.c" ]; then
        scratch_mkvars='DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1' scratch_dbgdefs='OBLINK DCP_ZC OB_DCP_FLIP PMU_RTC OB_DCPX' scratch_obj "$tmp/dcpx_svc_core.o" dcpx/dcpx_svc_core
        case $? in
            0) if dcpx_check "$tmp/dcpx_svc_core.o" dcpx_svc_core $dcpxcore_roots; then dcpxcoreok="; the dcpx_svc_core entries of the tick and the HVC (call, syslog, events, settle, the forward queue) reach no print, wait, allocation or lock"; else fail=1; fi ;;
            2) skipped+=("dcpx_svc_core relocation walk: no openboot Makefile") ;;
            *) echo "check_mtp_quiet: cannot compile dcpx_svc_core.c with the Makefile's command (OB_DCPX=1)" >&2; fail=1 ;;
        esac
    else
        skipped+=("dcpx_svc_core relocation walk: no src/dcpx/dcpx_svc_core.c in this tree")
    fi
else
    skipped+=("ui_mtp_service relocation walk: no clang or llvm-objdump")
fi

# Self-test. The scratch-tree runs of this script set CHECK_MTP_QUIET_NOSELF so that they do not recurse.

plant() { # NAME SED-EXPR: a copy of the source with the edit applied; the check must fail
    sed "$2" "$src" >"$tmp/$1.c"
    if cmp -s "$src" "$tmp/$1.c"; then echo "check_mtp_quiet: self-test $1: the edit did not apply" >&2; fail=1; return; fi
    if check_src "$tmp/$1.c" 2>/dev/null; then echo "check_mtp_quiet: self-test $1: a planted ungated print was accepted" >&2; fail=1; fi
}

# selftree OBJ: this script on a scratch tree whose six objects are all OBJ (no undefined symbols): it must pass; without any one
# of the objects, and with a missing llvm-nm, it must fail.
selftree() {
    local ok=$1 ring=$2 t=$tmp/tree o
    mkdir -p "$t/tests/dbg_host" "$t/openboot/src" "$t/openboot/build"
    cp "$0" "$t/tests/dbg_host/check_mtp_quiet.sh"
    cp "$src" "$t/openboot/src/"
    for o in ui_mtp_core input_ring ui_mtp_probe input_loop input_vectors mtfw_load; do cp "$ok" "$t/openboot/build/$o.o"; done
    cp "$ring" "$t/openboot/build/input_ring.o" # the one object that must define the leaf input_fault_record
    if ! CHECK_MTP_QUIET_NOSELF=1 bash "$t/tests/dbg_host/check_mtp_quiet.sh" >/dev/null 2>&1; then
        echo "check_mtp_quiet: self-test: a complete scratch build was refused" >&2
        fail=1
    fi
    for o in ui_mtp_core input_ring ui_mtp_probe input_loop input_vectors mtfw_load; do
        mv "$t/openboot/build/$o.o" "$t/$o.o.off"
        CHECK_MTP_QUIET_NOSELF=1 bash "$t/tests/dbg_host/check_mtp_quiet.sh" >/dev/null 2>&1 &&
            { echo "check_mtp_quiet: self-test: a build without $o.o was accepted" >&2; fail=1; }
        mv "$t/$o.o.off" "$t/openboot/build/$o.o"
    done
    LLVM_NM=/nonexistent/llvm-nm CHECK_MTP_QUIET_NOSELF=1 bash "$t/tests/dbg_host/check_mtp_quiet.sh" >/dev/null 2>&1 &&
        { echo "check_mtp_quiet: self-test: a build with no llvm-nm was accepted" >&2; fail=1; }
}

if [ -z "${CHECK_MTP_QUIET_NOSELF:-}" ]; then
    plant printf '/^UI_STATIC void drv_frames/,/^{/ s/^{$/{ debug_printf("planted\\n");/'
    plant puts '/^UI_STATIC void drv_frames/,/^{/ s/^{$/{ puts("planted");/'
    plant console '/^UI_STATIC void drv_frames/,/^{/ s/^{$/{ iodev_console_write(0, "x", 1);/'
    plant comment '/^UI_STATIC void drv_frames/,/^{/ s/^{$/{ puts("x"); \/* if (!g_quiet) *\//'
    plant lifeline '/^UI_STATIC void drv_frames/,/^{/ s/^{$/{ lifeline_log_write("x", 1);/'
    plant event 's/if (!g_quiet) ui_event_push(/ui_event_push(/'

    # el2_obhid_claim: a print in its static helper claim_wait, in a scratch copy compiled with the Makefile's command, is reached and named
    if [ -f "$root/openboot/Makefile" ] && command -v clang >/dev/null 2>&1 && command -v "$objdump" >/dev/null 2>&1; then
        osrc=$root/openboot/src/el2_obhid.c
        sed -e '1i int puts(const char *);' -e '/^static s64 claim_wait/,/^{/ s/^{$/{ puts("planted");/' "$osrc" >"$tmp/obhid_planted.c"
        if ! grep -q 'puts("planted")' "$tmp/obhid_planted.c"; then
            echo "check_mtp_quiet: self-test obhid: the edit did not apply" >&2
            fail=1
        elif scratch_obj "$tmp/obhid_planted.o" el2_obhid "$tmp/obhid_planted.c"; then
            reach_check "$tmp/obhid_planted.o" .text.el2_obhid_claim "$reach_deny" selftest >/dev/null 2>"$tmp/obhid_planted.err" &&
                { echo "check_mtp_quiet: self-test: a print reachable from el2_obhid_claim was accepted" >&2; fail=1; }
            grep -qx 'quiet: selftest reaches puts' "$tmp/obhid_planted.err" ||
                { echo "check_mtp_quiet: self-test: the walk from el2_obhid_claim did not name puts" >&2; fail=1; }
        else
            echo "check_mtp_quiet: self-test obhid: the planted copy of el2_obhid.c does not compile" >&2
            fail=1
        fi
        # el2_obhid_test_hvc: a print in its static helper test_page_ok (debug_printf, which ui_mtp_service may reach gated) is named
        sed -e '/^static bool test_page_ok/,/^{/ s/^{$/{ debug_printf("planted\\n");/' "$osrc" >"$tmp/obhid_tplanted.c"
        if ! grep -q 'debug_printf("planted' "$tmp/obhid_tplanted.c"; then
            echo "check_mtp_quiet: self-test obhid test: the edit did not apply" >&2
            fail=1
        elif scratch_obj "$tmp/obhid_tplanted.o" el2_obhid "$tmp/obhid_tplanted.c"; then
            reach_check "$tmp/obhid_tplanted.o" .text.el2_obhid_test_hvc "$test_hvc_deny" selftest >/dev/null 2>"$tmp/obhid_tplanted.err" &&
                { echo "check_mtp_quiet: self-test: a print reachable from el2_obhid_test_hvc was accepted" >&2; fail=1; }
            grep -qx 'quiet: selftest reaches debug_printf' "$tmp/obhid_tplanted.err" ||
                { echo "check_mtp_quiet: self-test: the walk from el2_obhid_test_hvc did not name debug_printf" >&2; fail=1; }
        else
            echo "check_mtp_quiet: self-test obhid test: the planted copy of el2_obhid.c does not compile" >&2
            fail=1
        fi
    else
        skipped+=("el2_obhid_claim self-test: no openboot Makefile, clang or llvm-objdump")
    fi
    # tbsvc_pwr: a print planted in the static helper in_time of a scratch copy of tbsvc_pwr.c is reached from the handler and named
    if [ -f "$root/openboot/src/tbsvc/tbsvc_pwr.c" ] && [ -f "$root/openboot/Makefile" ] && command -v clang >/dev/null 2>&1 &&
       command -v "$objdump" >/dev/null 2>&1 && command -v "${LLVM_LD:-ld.lld}" >/dev/null 2>&1; then
        scratch_tree || fail=1
        tp=$scratch_dir/openboot/src/tbsvc/tbsvc_pwr_planted.c # next to tbsvc_pwr.c: its includes are relative to its directory
        sed -e '1i int puts(const char *);' -e 's/^\treturn now(c) + need < c->deadline;/\tputs("planted");\n&/' \
            "$root/openboot/src/tbsvc/tbsvc_pwr.c" >"$tp"
        if ! grep -q 'puts("planted")' "$tp"; then
            echo "check_mtp_quiet: self-test tbsvc_pwr: the edit did not apply" >&2
            fail=1
        elif tbpwr_obj "$tmp/tbpwr_planted.o" "$tp"; then
            reach_check "$tmp/tbpwr_planted.o" .text.tbsvc_pwr_handler "$tbpwr_deny" selftest >/dev/null 2>"$tmp/tbpwr_planted.err" &&
                { echo "check_mtp_quiet: self-test: a print reachable from tbsvc_pwr_handler was accepted" >&2; fail=1; }
            grep -qx 'quiet: selftest reaches puts' "$tmp/tbpwr_planted.err" ||
                { echo "check_mtp_quiet: self-test: the walk from tbsvc_pwr_handler did not name puts" >&2; fail=1; }
        else
            echo "check_mtp_quiet: self-test tbsvc_pwr: the planted copy of tbsvc_pwr.c does not compile or link" >&2
            fail=1
        fi
    else
        skipped+=("tbsvc_pwr self-test: no tbsvc_pwr.c, openboot Makefile, clang, llvm-objdump or ld.lld")
    fi
    # dcpx_service: a print planted in the send helper txq_try, and the waiting send called directly from tx, are reached and named
    if [ -f "$root/openboot/src/dcpx/dcpx.c" ] && [ -f "$root/openboot/Makefile" ] && command -v clang >/dev/null 2>&1 &&
       command -v "$objdump" >/dev/null 2>&1; then
        scratch_tree || fail=1
        dp=$scratch_dir/openboot/src/dcpx/dcpx_planted.c
        sed -e '1i int puts(const char *);' -e 's/^    return !s->z.ioerr \&\& !a2i_full(s) \&\& mb_put(s, ep, msg);/    puts("planted");\n&/' \
            "$root/openboot/src/dcpx/dcpx.c" >"$dp"
        if ! grep -q 'puts("planted")' "$dp"; then
            echo "check_mtp_quiet: self-test dcpx: the print edit did not apply" >&2
            fail=1
        elif scratch_obj "$tmp/dcpx_planted.o" dcpx/dcpx "$dp"; then
            dcpx_check "$tmp/dcpx_planted.o" selftest >/dev/null 2>"$tmp/dcpx_planted.err" &&
                { echo "check_mtp_quiet: self-test: a print reachable from dcpx_service was accepted" >&2; fail=1; }
            grep -qx 'quiet: selftest dcpx_service reaches puts' "$tmp/dcpx_planted.err" ||
                { echo "check_mtp_quiet: self-test: the walk from dcpx_service did not name puts" >&2; fail=1; }
        else
            echo "check_mtp_quiet: self-test dcpx: the planted copy of dcpx.c does not compile" >&2
            fail=1
        fi
        sed -e '1i void free(void *);' -e 's/^    return !s->z.ioerr \&\& !a2i_full(s) \&\& mb_put(s, ep, msg);/    free(0);\n&/' \
            "$root/openboot/src/dcpx/dcpx.c" >"$dp"
        if ! grep -q 'free(0)' "$dp"; then
            echo "check_mtp_quiet: self-test dcpx: the free edit did not apply" >&2
            fail=1
        elif scratch_obj "$tmp/dcpx_free.o" dcpx/dcpx "$dp"; then
            dcpx_check "$tmp/dcpx_free.o" selftest >/dev/null 2>"$tmp/dcpx_free.err" &&
                { echo "check_mtp_quiet: self-test: a free reachable from dcpx_service was accepted" >&2; fail=1; }
            grep -qx 'quiet: selftest dcpx_service reaches free' "$tmp/dcpx_free.err" ||
                { echo "check_mtp_quiet: self-test: the walk from dcpx_service did not name free" >&2; fail=1; }
        else
            echo "check_mtp_quiet: self-test dcpx: the planted free copy of dcpx.c does not compile" >&2
            fail=1
        fi
        sed -e 's/^    return s->z.tx_wait(s, ep, msg);/    return mb_send(s, ep, msg);/' "$root/openboot/src/dcpx/dcpx.c" >"$dp"
        if cmp -s "$dp" "$root/openboot/src/dcpx/dcpx.c"; then
            echo "check_mtp_quiet: self-test dcpx: the wait edit did not apply" >&2
            fail=1
        elif scratch_obj "$tmp/dcpx_wait.o" dcpx/dcpx "$dp"; then
            dcpx_check "$tmp/dcpx_wait.o" selftest >/dev/null 2>"$tmp/dcpx_wait.err" &&
                { echo "check_mtp_quiet: self-test: a waiting send reachable from dcpx_service was accepted" >&2; fail=1; }
            grep -qx 'quiet: selftest dcpx_service reaches mb_send' "$tmp/dcpx_wait.err" ||
                { echo "check_mtp_quiet: self-test: the walk from dcpx_service did not name mb_send" >&2; fail=1; }
        else
            echo "check_mtp_quiet: self-test dcpx: the planted wait copy of dcpx.c does not compile" >&2
            fail=1
        fi
        # W2: a print planted in the frame builder cmd_frame (reached from dcpx_port_post), in the result reader (dcpx_port_result) and in the shared
        # reply builder port_reply_send (reached from dcpx_call_finish) is named by the walk of that entry; the loud entry dcpx_port_send is not a root
        # and the builder cmd_frame is shared with it, so this also proves that the walk is per root
        pl=""
        for pl in "dcpx_port_post|^    u8 seq = ++E->cmd_seq;|cmd_frame" "dcpx_port_result|^    rc = E->retcode;|result" "dcpx_call_finish|^    s->z.dfr.active = false;|finish" "dcpx_ib_post|^    plen = dcpzc_ib_payload(pay, sizeof pay, op, body, blen);|ibpost" "dcpx_ib_result|^    \*reason_out = E->retcode;|ibresult" "dcpx_ib_lists|^    if (E->pend_op == DCPZC_OP_GET_TIMING)|iblists"; do
            IFS='|' read -r proot pat ptag <<<"$pl"
            sed -e '1i int puts(const char *);' -e "s/$pat/    puts(\"planted\");\n&/" "$root/openboot/src/dcpx/dcpx.c" >"$dp"
            if ! grep -q 'puts("planted")' "$dp"; then
                echo "check_mtp_quiet: self-test dcpx: the $ptag print edit did not apply" >&2
                fail=1
            elif scratch_obj "$tmp/dcpx_$ptag.o" dcpx/dcpx "$dp"; then
                dcpx_check "$tmp/dcpx_$ptag.o" selftest >/dev/null 2>"$tmp/dcpx_$ptag.err" &&
                    { echo "check_mtp_quiet: self-test: a print reachable from $proot was accepted" >&2; fail=1; }
                grep -qx "quiet: selftest $proot reaches puts" "$tmp/dcpx_$ptag.err" ||
                    { echo "check_mtp_quiet: self-test: the walk from $proot did not name puts" >&2; fail=1; }
            else
                echo "check_mtp_quiet: self-test dcpx: the planted $ptag copy of dcpx.c does not compile" >&2
                fail=1
            fi
        done
    else
        skipped+=("dcpx_service self-test: no dcpx.c, openboot Makefile, clang or llvm-objdump")
    fi

    # tbsvc_hpm: a print planted in the TB_HPM_GET handler of a scratch copy is reached from .text.tbsvc_hpm_handler and named
    if [ -f "$root/openboot/src/tbsvc/tbsvc_hpm.c" ] && [ -f "$root/openboot/Makefile" ] && command -v clang >/dev/null 2>&1 &&
       command -v "$objdump" >/dev/null 2>&1 && command -v "${LLVM_LD:-ld.lld}" >/dev/null 2>&1; then
        scratch_tree || fail=1
        tp=$scratch_dir/openboot/src/tbsvc/tbsvc_hpm_planted.c
        sed -e '1i int puts(const char *);' -e 's/^\tp = &h->p\[req->port - 2\];/\tputs("planted");\n&/' \
            "$root/openboot/src/tbsvc/tbsvc_hpm.c" >"$tp"
        if ! grep -q 'puts("planted")' "$tp"; then
            echo "check_mtp_quiet: self-test tbsvc_hpm: the edit did not apply" >&2
            fail=1
        elif tbpwr_obj "$tmp/tbhpm_planted.o" "" "$tp"; then
            reach_check "$tmp/tbhpm_planted.o" .text.tbsvc_hpm_handler "$tbpwr_deny" selftest >/dev/null 2>"$tmp/tbhpm_planted.err" &&
                { echo "check_mtp_quiet: self-test: a print reachable from tbsvc_hpm_handler was accepted" >&2; fail=1; }
            grep -qx 'quiet: selftest reaches puts' "$tmp/tbhpm_planted.err" ||
                { echo "check_mtp_quiet: self-test: the walk from tbsvc_hpm_handler did not name puts" >&2; fail=1; }
        else
            echo "check_mtp_quiet: self-test tbsvc_hpm: the planted copy of tbsvc_hpm.c does not compile or link" >&2
            fail=1
        fi
    else
        skipped+=("tbsvc_hpm self-test: no tbsvc_hpm.c, openboot Makefile, clang, llvm-objdump or ld.lld")
    fi

    # tick_hook: the hooked round passes (hook on two lines or one); the round as a development stream 8774620 has it (no hook),
    # a hook after the service call, a check that does not return and a file without svc_round fail
    printf 'static u32 svc_round(void *ctx)\n{\n    struct input_status *s = ctx;\n\n    if (el2_obhid_claim_take(s))\n        return 0;\n    ui_mtp_service(ui_clock_ms());\n    return 1;\n}\n' >"$tmp/tick_ok.c"
    printf 'static u32 svc_round(void *ctx)\n{\n    struct input_status *s = ctx;\n    u32 before = s->frames;\n\n    ui_mtp_service(ui_clock_ms());\n    return s->frames != before;\n}\n' >"$tmp/tick_none.c"
    printf 'static u32 svc_round(void *ctx)\n{\n    struct input_status *s = ctx;\n\n    ui_mtp_service(ui_clock_ms());\n    if (el2_obhid_claim_take(s)) return 0;\n    return 1;\n}\n' >"$tmp/tick_late.c"
    printf 'static u32 svc_round(void *ctx)\n{\n    if (el2_obhid_claim_take(ctx)) return 0;\n    ui_mtp_service(0);\n    return 1;\n}\n' >"$tmp/tick_one.c"
    printf 'static u32 svc_round(void *ctx)\n{\n    if (el2_obhid_claim_take(ctx))\n        count++;\n    ui_mtp_service(0);\n    return 1;\n}\n' >"$tmp/tick_noret.c"
    printf 'static u32 other_round(void *ctx)\n{\n    if (el2_obhid_claim_take(ctx)) return 0;\n    ui_mtp_service(0);\n    return 1;\n}\n' >"$tmp/tick_gone.c"
    tick_hook "$tmp/tick_ok.c" || { echo "check_mtp_quiet: self-test: a svc_round that takes the claim first was refused" >&2; fail=1; }
    tick_hook "$tmp/tick_none.c" && { echo "check_mtp_quiet: self-test: a svc_round without the claim hook was accepted" >&2; fail=1; }
    tick_hook "$tmp/tick_late.c" && { echo "check_mtp_quiet: self-test: a claim hook after ui_mtp_service was accepted" >&2; fail=1; }
    tick_hook "$tmp/tick_one.c" || { echo "check_mtp_quiet: self-test: a one-line claim hook was refused" >&2; fail=1; }
    tick_hook "$tmp/tick_noret.c" && { echo "check_mtp_quiet: self-test: a claim check that does not return was accepted" >&2; fail=1; }
    tick_hook "$tmp/tick_gone.c" && { echo "check_mtp_quiet: self-test: a file without svc_round was accepted" >&2; fail=1; }

    # The wfi walk on hand-written disassembly: a bare wfi in a callee or a tail-called function is reported, the helper's own wfi is not,
    # and a helper that does not keep x18-x30 is refused.
    helper_good='0000000000000100 <_deep_wfi_helper>:
   100: stp x30, x0, [sp, #-0x10]!
   104: stp x28, x29, [sp, #-0x10]!
   108: stp x26, x27, [sp, #-0x10]!
   10c: stp x24, x25, [sp, #-0x10]!
   110: stp x22, x23, [sp, #-0x10]!
   114: stp x20, x21, [sp, #-0x10]!
   118: stp x18, x19, [sp, #-0x10]!
   11c: wfi
   120: ldp x18, x19, [sp], #0x10
   124: ldp x20, x21, [sp], #0x10
   128: ldp x22, x23, [sp], #0x10
   12c: ldp x24, x25, [sp], #0x10
   130: ldp x26, x27, [sp], #0x10
   134: ldp x28, x29, [sp], #0x10
   138: ldp x30, x0, [sp], #0x10
   13c: ret
'
    helper_good=$(sed -E 's/(stp|ldp) /\1\t/' <<<"$helper_good")$'\n' # the real disassembly separates the mnemonic with a tab
    helper_nold=${helper_good/ldp$'\t'x20, x21/ldp$'\t'x20, x20}
    helper_nost=${helper_good/stp$'\t'x18, x19/stp$'\t'x18, x18}
    root_ok='0000000000000200 <root>:
   200: bl 0x100 <_deep_wfi_helper>
   204: bl 0x300 <mid>
   208: ret
0000000000000300 <mid>:
   300: b.eq 0x310 <mid+0x10>
   304: b 0x300 <mid>
   308: ret
0000000000000400 <unreached>:
   400: wfi
   404: ret
'
    root_bare='0000000000000200 <root>:
   200: bl 0x300 <mid>
   204: ret
0000000000000300 <mid>:
   300: b 0x400 <tail>
0000000000000400 <tail>:
   400: dsb sy
   404: wfi
   408: ret
'
    check_wfi "$helper_good$root_ok" root _deep_wfi_helper 2>/dev/null ||
        { echo "check_mtp_quiet: self-test: a path with the wfi only in the helper was refused" >&2; fail=1; }
    check_wfi "$helper_good$root_bare" root _deep_wfi_helper 2>"$tmp/wfi.err" &&
        { echo "check_mtp_quiet: self-test: a bare wfi behind a tail call was accepted" >&2; fail=1; }
    grep -q 'reachable from root in tail' "$tmp/wfi.err" ||
        { echo "check_mtp_quiet: self-test: the wfi walk did not name the function with the bare wfi" >&2; fail=1; }
    check_wfi "$helper_nold$root_ok" root _deep_wfi_helper 2>/dev/null &&
        { echo "check_mtp_quiet: self-test: a helper that does not reload x20-x21 was accepted" >&2; fail=1; }
    check_wfi "$helper_nost$root_ok" root _deep_wfi_helper 2>/dev/null &&
        { echo "check_mtp_quiet: self-test: a helper that does not store x19 was accepted" >&2; fail=1; }
    check_wfi "$helper_good$root_ok" no_such_root _deep_wfi_helper 2>/dev/null &&
        { echo "check_mtp_quiet: self-test: a missing root was accepted" >&2; fail=1; }
    check_wfi "$root_ok" root _deep_wfi_helper 2>/dev/null &&
        { echo "check_mtp_quiet: self-test: a missing helper was accepted" >&2; fail=1; }

    # A missing object and a missing llvm-nm must fail, never read as "no undefined symbols".
    : >"$tmp/any.o"
    check_obj "$tmp/does-not-exist.o" 'x' 2>/dev/null && { echo "check_mtp_quiet: self-test: a missing object was accepted" >&2; fail=1; }
    (nm=/nonexistent/llvm-nm check_obj "$tmp/any.o" 'x') 2>/dev/null &&
        { echo "check_mtp_quiet: self-test: a missing llvm-nm was accepted" >&2; fail=1; }

    if command -v clang >/dev/null 2>&1 && command -v "$nm" >/dev/null 2>&1; then
        cc() { clang --target=aarch64-linux-gnu -ffreestanding -c -o "$1.o" "$1.c" 2>/dev/null; }
        for sym in debug_printf puts ui_log; do
            printf 'void %s(const char *, ...);\nvoid f(void) { %s("x"); }\n' "$sym" "$sym" >"$tmp/p_$sym.c"
            if cc "$tmp/p_$sym"; then
                check_obj "$tmp/p_$sym.o" "$loop_allow" 2>/dev/null &&
                    { echo "check_mtp_quiet: self-test: planted $sym in an object was accepted" >&2; fail=1; }
            else
                skipped+=("object self-test $sym: clang cannot build for aarch64")
            fi
        done
        # check_leaf: a leaf passes, a function with a call or with stack use is refused
        printf 'long g;\nvoid leaf(long *p, long a) { p[1] = a; g = a; }\n' >"$tmp/leaf.c"
        printf 'void ext(long);\nvoid caller(long a) { ext(a); ext(a + 1); }\n' >"$tmp/callee.c"
        printf 'void ext(long *);\nvoid framed(long a) { volatile long x[4]; x[0] = a; ext((long *)x); }\n' >"$tmp/framed.c"
        cc2() { clang --target=aarch64-linux-gnu -ffreestanding -O2 -ffunction-sections -c -o "$1.o" "$1.c" 2>/dev/null; }
        if cc2 "$tmp/leaf" && cc2 "$tmp/callee" && cc2 "$tmp/framed"; then
            check_leaf "$tmp/leaf.o" leaf 2>/dev/null ||
                { echo "check_mtp_quiet: self-test: a leaf was refused" >&2; fail=1; }
            check_leaf "$tmp/callee.o" caller 2>/dev/null &&
                { echo "check_mtp_quiet: self-test: a function with calls passed the leaf check" >&2; fail=1; }
            check_leaf "$tmp/framed.o" framed 2>/dev/null &&
                { echo "check_mtp_quiet: self-test: a function with a stack frame passed the leaf check" >&2; fail=1; }
            check_leaf "$tmp/leaf.o" no_such_function 2>/dev/null &&
                { echo "check_mtp_quiet: self-test: a missing function passed the leaf check" >&2; fail=1; }
        else
            skipped+=("leaf self-test: clang cannot build for aarch64")
        fi
        # input_vectors.o: the fault recorder and the page address are listed; a print, a new callee and a stray name are not
        printf 'void input_fault_record(void);\nextern long input_fault_page;\nvoid f(void) { input_fault_record(); input_fault_page = 1; }\n' >"$tmp/v_ok.c"
        printf 'void input_fault_record(void);\nvoid puts(const char *);\nvoid f(void) { input_fault_record(); puts("x"); }\n' >"$tmp/v_bad.c"
        if cc "$tmp/v_ok" && cc "$tmp/v_bad"; then
            check_obj "$tmp/v_ok.o" "$vectors_allow" 2>/dev/null ||
                { echo "check_mtp_quiet: self-test: the vectors' own symbols were refused" >&2; fail=1; }
            check_obj "$tmp/v_bad.o" "$vectors_allow" 2>/dev/null &&
                { echo "check_mtp_quiet: self-test: a print in a vectors-like object was accepted" >&2; fail=1; }
        else
            skipped+=("object self-test vectors-like: clang cannot build for aarch64")
        fi
        # a name that merely starts like an allowed one (ui_m is in the list) must not pass: the match is anchored
        printf 'void ui_mtp_dump(void);\nvoid f(void) { ui_mtp_dump(); }\n' >"$tmp/dump.c"
        if cc "$tmp/dump"; then
            check_obj "$tmp/dump.o" "$probe_allow" 2>/dev/null &&
                { echo "check_mtp_quiet: self-test: ui_mtp_dump passed the probe allow-list through its ui_m prefix" >&2; fail=1; }
        else
            skipped+=("object self-test ui_mtp_dump: clang cannot build for aarch64")
        fi
        # the relocation walk: puts behind a static helper is reached, mmu_add_mapping behind an unrelated function is not
        printf 'void puts(const char *);\nvoid mmu_add_mapping(void);\nstatic void helper(void) { puts("x"); }\nvoid ui_mtp_service(int a) { if (a) helper(); }\nvoid other(void) { mmu_add_mapping(); }\n' >"$tmp/w_bad.c"
        printf 'void *memcpy(void *, const void *, unsigned long);\nvoid mmu_add_mapping(void);\nstatic void helper(char *d) { memcpy(d, d, 4); }\nvoid ui_mtp_service(char *a) { helper(a); }\nvoid other(void) { mmu_add_mapping(); }\n' >"$tmp/w_ok.c"
        if clang --target=aarch64-linux-gnu -ffreestanding -O0 -ffunction-sections -c -o "$tmp/w_bad.o" "$tmp/w_bad.c" 2>/dev/null &&
           clang --target=aarch64-linux-gnu -ffreestanding -O0 -ffunction-sections -c -o "$tmp/w_ok.o" "$tmp/w_ok.c" 2>/dev/null &&
           command -v "$objdump" >/dev/null 2>&1; then
            reach_check "$tmp/w_bad.o" .text.ui_mtp_service "$reach_deny" selftest >"$tmp/w_bad.out" 2>"$tmp/w_bad.err" &&
                { echo "check_mtp_quiet: self-test: puts reached through a static helper was accepted" >&2; fail=1; }
            grep -qx 'quiet: selftest reaches puts' "$tmp/w_bad.err" ||
                { echo "check_mtp_quiet: self-test: the walk did not name puts" >&2; fail=1; }
            ! grep -q mmu_add_mapping "$tmp/w_bad.err" ||
                { echo "check_mtp_quiet: self-test: the walk reached a function ui_mtp_service does not call" >&2; fail=1; }
            reach_check "$tmp/w_ok.o" .text.ui_mtp_service "$reach_deny" selftest >/dev/null 2>&1 ||
                { echo "check_mtp_quiet: self-test: a service path reaching only memcpy was refused" >&2; fail=1; }
            reach_check "$tmp/w_ok.o" .text.no_such_function "$reach_deny" selftest >/dev/null 2>&1 &&
                { echo "check_mtp_quiet: self-test: a missing root section was accepted" >&2; fail=1; }
            # ui.h declares under `#pragma GCC visibility push(hidden)`: llvm-objdump -t then prints `.hidden` before the name
            printf 'void mmu_add_mapping(void);\n#pragma GCC visibility push(hidden)\n__attribute__((noinline)) void hid_tick(int a) { mmu_add_mapping(); }\nvoid ui_mtp_service(int a) { hid_tick(a); }\n' >"$tmp/w_hdef.c"
            printf '#pragma GCC visibility push(hidden)\nvoid puts(const char *);\nstatic void helper(void) { puts("x"); }\nvoid ui_mtp_service(int a) { if (a) helper(); }\n' >"$tmp/w_hext.c"
            if clang --target=aarch64-linux-gnu -ffreestanding -O0 -ffunction-sections -c -o "$tmp/w_hdef.o" "$tmp/w_hdef.c" 2>/dev/null &&
               clang --target=aarch64-linux-gnu -ffreestanding -O0 -ffunction-sections -c -o "$tmp/w_hext.o" "$tmp/w_hext.c" 2>/dev/null; then
                reach_check "$tmp/w_hdef.o" .text.ui_mtp_service "$reach_deny" selftest >/dev/null 2>"$tmp/w_hdef.err" &&
                    { echo "check_mtp_quiet: self-test: a denied symbol behind a hidden function was accepted" >&2; fail=1; }
                grep -qx 'quiet: selftest reaches mmu_add_mapping' "$tmp/w_hdef.err" ||
                    { echo "check_mtp_quiet: self-test: the walk did not name mmu_add_mapping behind a hidden function" >&2; fail=1; }
                reach_check "$tmp/w_hext.o" .text.ui_mtp_service "$reach_deny" selftest >/dev/null 2>"$tmp/w_hext.err" &&
                    { echo "check_mtp_quiet: self-test: a hidden-declared denied external was accepted" >&2; fail=1; }
                grep -qx 'quiet: selftest reaches puts' "$tmp/w_hext.err" ||
                    { echo "check_mtp_quiet: self-test: the walk did not name a hidden puts" >&2; fail=1; }
            else
                skipped+=("hidden-symbol walk self-test: clang cannot build for aarch64")
            fi
        else
            skipped+=("relocation walk self-test: clang cannot build for aarch64 or no llvm-objdump")
        fi
        # ui_mtp_probe.o: the three gated print-capable symbols are listed; puts and any new callee are not
        printf 'void debug_printf(const char *, ...);\nvoid ui_log(int);\nvoid ui_event_push(void *);\nvoid f(void) { debug_printf("x"); ui_log(1); ui_event_push(0); }\n' >"$tmp/ok.c"
        printf 'void debug_printf(const char *, ...);\nvoid puts(const char *);\nvoid f(void) { debug_printf("x"); puts("y"); }\n' >"$tmp/q.c"
        printf 'void dart_unmap(void);\nvoid f(void) { dart_unmap(); }\n' >"$tmp/r.c"
        printf 'void f(void) {}\n' >"$tmp/clean.c"
        if cc "$tmp/ok" && cc "$tmp/q" && cc "$tmp/r" && cc "$tmp/clean"; then
            check_obj "$tmp/ok.o" "$probe_allow" 2>/dev/null ||
                { echo "check_mtp_quiet: self-test: the gated symbols of a probe-like object were refused" >&2; fail=1; }
            check_obj "$tmp/q.o" "$probe_allow" 2>/dev/null &&
                { echo "check_mtp_quiet: self-test: planted puts in a probe-like object was accepted" >&2; fail=1; }
            check_obj "$tmp/r.o" "$probe_allow" 2>/dev/null &&
                { echo "check_mtp_quiet: self-test: a new callee in a probe-like object was accepted" >&2; fail=1; }
            printf 'void f(void) {}\nvoid input_fault_record(void) {}\n' >"$tmp/ring.c"
            clang --target=aarch64-linux-gnu -ffreestanding -O2 -ffunction-sections -c -o "$tmp/ring.o" "$tmp/ring.c" 2>/dev/null
            selftree "$tmp/clean.o" "$tmp/ring.o"
        else
            skipped+=("object self-test probe-like: clang cannot build for aarch64")
        fi
    else
        skipped+=("object self-test: no clang or llvm-nm")
    fi
fi

for s in "${skipped[@]}"; do echo "SKIP $s"; done
[ "$fail" = 0 ] || exit 1
echo "check_mtp_quiet: ui_mtp_probe.c gates its 3 output sites on g_quiet$objok$wfiok$tickok$tbpwrok$dcpxok$dcpxel2ok$dcpxcoreok; planted prints, a missing object and a missing llvm-nm rejected"
