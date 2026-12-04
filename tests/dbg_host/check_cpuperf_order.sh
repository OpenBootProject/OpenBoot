#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The memory orders of the dead-man latch must not be weakened unnoticed (final-review S-8; review task-FR2-S8 L-1, final-review-3
# carried lows, task FR3-LOWS). The single-threaded host tests cannot see an ordering, so a RELAXED latch load or a dropped fence
# passes every test group; this check pins them in the source and in the write-set object.
# Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native
# Windows driver.
#  S1  cpuperf_policy.c deadman_latched returns `__atomic_load_n(&p->deadman, __ATOMIC_ACQUIRE)` (the service core's load).
#  S2  the runtime re-check: desired_of calls deadman_latched(p), and veto_wr64's first statement is `if (deadman_latched(v->p)) {`
#      with `return -1;` before the forwarded `return v->in->wr64(` (the store is withheld when the latch is set).
#  S3  the latch publish in cpuperf_deadman: `__atomic_store_n(&p->deadman, true, __ATOMIC_SEQ_CST);` directly followed by
#      `__atomic_thread_fence(__ATOMIC_SEQ_CST);`, both before the first `psc_begin(` of the body (latch first, then the drops).
#  S4  cpuperf_svc.c cpuperf_status_publish copies the latch with `__atomic_load_n(&p->deadman, __ATOMIC_ACQUIRE)`.
#  S5  every file of openboot/src that names `struct cpuperf_policy` or `g_pol`: each code access `->deadman` / `.deadman`
#      (comments stripped) is one of the two forms of S1/S3, or the status-page store `page->deadman = ` of S4; exactly one latch
#      store exists (in cpuperf_deadman).
#  O1  the write-set object (SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=hosttest), compiled with the
#      Makefile's own command line (`make -n -B build/cpuperf_policy.o`) into a scratch directory, never into openboot/build:
#      cpuperf_deadman has an `stlrb`, then a `dmb ish` (not ishld/ishst), both before its first call to psc_begin.
#  O2  veto_wr64 has an `ldarb` before its tail call (`br`/`blr`) to the inner wr64.
#  O3  cpuperf_runtime_step (or an out-of-line desired_of/deadman_latched) has at least one `ldarb`.
#  O4  the object calls no `__atomic_*` library function (the u8/bool atomics are inline).
#  L1  the cross-core rule states the window it leaves (review task-FR2-S8 M-1): cpuperf_policy.h and the comment above
#      cpuperf_tick_hook in cpuperf_boot.c both say `both cores can pass psc_begin's BUSY check` and carry `UNRESOLVED U-B27`;
#      the header also names the fake's assumption `last write wins` and the INFERRED wait-for-BUSY-clear source.
#  Rules of the tick host (design.md 26.5 R2-R5, task B8-TICK):
#  T1  cpuperf_tick.c: the step lock is taken by exactly one `__atomic_exchange_n(&t->lock, 1u, __ATOMIC_ACQUIRE)` in
#      cpuperf_tick_step, before its cpuperf_svc_poll call; after the call the RELEASE store
#      `__atomic_store_n(&t->lock, 0u, __ATOMIC_RELEASE);` comes directly before `return CPUPERF_TICK_RAN;`; every code access
#      to `->lock` in the file is one of these two forms.
#  T2  cpuperf_tick_deadman takes no lock (no `->lock`), claims with
#      `__atomic_compare_exchange_n(&t->judge_ms, &j, now_ms, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)` before its
#      cpuperf_deadman call, every other judge_ms access is a RELAXED __atomic load; cpuperf_tick_run judges before it steps.
#  T3  every member access `->round_ok_ms` / `.round_ok_ms` in openboot/src (comments stripped) is a RELAXED __atomic load or the
#      store `__atomic_store_n(&s->round_ok_ms, now_ms, __ATOMIC_RELAXED);`; exactly two stores, one in cpuperf_svc.c complete
#      (only under `if (live)`: a round with no live sample is no heartbeat, cpu-perf review 2026-11-18) and one in cpuperf_svc_handover.
#  T4  the host switch: cpuperf_tick.h selects the tick host with `#if defined(CPUPERF_TICK_HOST) || defined(INPUT_SVC_TICK)`;
#      cpuperf_hooks.h declares cpuperf_svc_hook only under `#if defined(CPUPERF_GUARD) && !CPUPERF_TICK_HOSTED`; cpuperf_boot.c
#      defines it only under `#if !CPUPERF_TICK_HOSTED`. Object probe: a host object calling cpuperf_svc_hook() with
#      -DCPUPERF_GUARD references the symbol (positive control), with -DCPUPERF_TICK_HOST or -DINPUT_SVC_TICK=1 it does not.
#  O5  cpuperf_tick_step of the write-set cpuperf_tick.o has an acquire exchange (`swpa`/`swpal`/`ldaxr`) before its call to
#      cpuperf_svc_poll and an `stlr` after it.
#  T1b the gate re-check: between that exchange and the cpuperf_svc_poll call, `if (within(__atomic_load_n(&t->last_us, __ATOMIC_RELAXED),
#      now_us, CPUPERF_TICK_GATE_US)) {` followed by the RELEASE unlock and `return CPUPERF_TICK_GATED;` (two vCPUs past the first gate must
#      not step back to back: Ruling T1-a). Mutants: the re-check deleted, the re-check without the unlock.
#  Rule of the G-TS carrier (plan BU4-3, task B8-GUARD: the debug core publishes, the guard host consumes; tsens_gts.c):
#  G1  tsens_gts_publish: the odd seq store `__atomic_store_n(&p->seq, odd, __ATOMIC_RELAXED);` is directly followed by
#      `__atomic_thread_fence(__ATOMIC_RELEASE);`, every field access after it is a RELAXED __atomic, and the last statement is
#      `__atomic_store_n(&p->seq, odd + 1u, __ATOMIC_RELEASE);`. tsens_gts_consume_info: `s1 = __atomic_load_n(&p->seq,
#      __ATOMIC_ACQUIRE);` first, every field load RELAXED and before `__atomic_thread_fence(__ATOMIC_ACQUIRE);`, which directly
#      precedes `s2 = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);`, and the round is taken only when `s1 != s2` is false.
#      Mutants: the even store relaxed, the release fence deleted, the first seq load relaxed, the acquire fence deleted, the
#      acquire fence after the second seq load, the s1 != s2 test deleted.
#  Self-test (first): the real files pass every rule; drift mutants of cpuperf_policy.c / cpuperf_svc.c / cpuperf_policy.h /
#      cpuperf_boot.c in $tmp must each fail their rule: acquire->relaxed (S1, O2, O3), latch store relaxed (S3, O1), latch store
#      release (S3), fence deleted (S3, O1), fence acquire-only (S3, O1), latch and fence moved after the drop loop (S3, O1), the
#      veto re-check deleted (S2, O2), a plain latch store (S5), the status copy relaxed (S4), the UNRESOLVED line deleted (L1);
#      tick host: the lock exchange relaxed (T1, O5), the lock release relaxed (T1, O5), the release moved before the poll (T1), the
#      judge taking the lock (T2), the claim without compare-and-swap (T2), the step before the judgement (T2), a plain heartbeat
#      store (T3), the hand-over's heartbeat store deleted (T3), cpuperf_svc_hook declared in a tick-host image (T4 and its
#      probe), the INPUT_SVC_TICK switch dropped (T4 and its probe).
# Final line: `check_cpuperf_order: PASS` or `check_cpuperf_order: FAIL <rule> <reason>`.
# Usage: check_cpuperf_order.sh   (LLVM_OBJDUMP names llvm-objdump, LLVM_NM names llvm-nm)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
ob=$root/openboot
src=$ob/src
od=${LLVM_OBJDUMP:-llvm-objdump}
nm=${LLVM_NM:-llvm-nm}
tmp=$(mktemp -d)
WSET='SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=hosttest'

mkq() { env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -C "$ob" USE_CLANG=1 "$@"; }
restore() { mkq build/dbg_cfg.h >/dev/null 2>&1; rm -rf "$tmp"; }
trap restore EXIT
die() { echo "check_cpuperf_order: FAIL $1 $2"; exit 1; }

pol_c=$src/cpuperf_policy.c
pol_h=$src/cpuperf_policy.h
svc_c=$src/cpuperf_svc.c
boot_c=$src/cpuperf_boot.c
tick_c=$src/cpuperf_tick.c
tick_h=$src/cpuperf_tick.h
hooks_h=$src/cpuperf_hooks.h
gts_c=$src/tsens_gts.c

# fbody FILE DEF: the body of the function whose definition line holds DEF (a line without ';'), up to the first line that is "}".
fbody() { awk -v pat="$2" 'index($0, pat) && !/;/ { on = 1 } on { print } on && $0 == "}" { exit }' "$1"; }
# idx BODY STR: 0-based index of the first body line holding STR (fixed string), or -1
idx() { awk -v s="$2" 'index($0, s) { print NR - 1; f = 1; exit } END { if (!f) print -1 }' <<<"$1"; }
# code FILE: the file without // and one-line /* */ comments and without the inner lines of multi-line comments
code() { sed -E 's://.*$::; s:/\*([^*]|\*+[^*/])*\*+/::g' "$1" | awk '/\/\*/ { c = 1; sub(/\/\*.*/, "") ; print; next } c && /\*\// { c = 0; sub(/.*\*\//, ""); print; next } c { next } { print }'; }

LOAD='__atomic_load_n(&p->deadman, __ATOMIC_ACQUIRE)'
STORE='    __atomic_store_n(&p->deadman, true, __ATOMIC_SEQ_CST);'
FENCE='    __atomic_thread_fence(__ATOMIC_SEQ_CST);'

s1() { fbody "$1" 'static bool deadman_latched(const struct cpuperf_policy *p)' | grep -qxF "    return $LOAD;"; }
s2() {
    local b i r w
    fbody "$1" 'static u8 desired_of(' | grep -qF 'deadman_latched(p)' || { echo "desired_of no longer calls deadman_latched(p)"; return 1; }
    b=$(fbody "$1" 'static int veto_wr64(void *ctx, u64 pa, u64 val)')
    [ -n "$b" ] || { echo "veto_wr64 not found"; return 1; }
    i=$(idx "$b" '    if (deadman_latched(v->p)) {'); r=$(idx "$b" '        return -1;'); w=$(idx "$b" 'return v->in->wr64(')
    [ "$i" -ge 0 ] && [ "$r" -gt "$i" ] && [ "$w" -gt "$r" ] || { echo "veto_wr64: the latch re-check, its return -1 and the forwarded store are missing or out of order"; return 1; }
}
s3() {
    local b s f p
    b=$(fbody "$1" 'bool cpuperf_deadman(struct cpuperf_policy *p, u64 now_ms, u64 round_ok_ms)')
    [ -n "$b" ] || { echo "cpuperf_deadman not found"; return 1; }
    s=$(awk -v s="$STORE" '$0 == s { print NR - 1; f = 1; exit } END { if (!f) print -1 }' <<<"$b")
    f=$(awk -v s="$FENCE" '$0 == s { print NR - 1; f = 1; exit } END { if (!f) print -1 }' <<<"$b")
    p=$(idx "$b" 'psc_begin(')
    [ "$s" -ge 0 ] || { echo "cpuperf_deadman: the seq_cst latch store line is missing"; return 1; }
    [ "$f" = $((s + 1)) ] || { echo "cpuperf_deadman: the seq_cst fence does not follow the latch store directly"; return 1; }
    [ "$p" -gt "$f" ] || { echo "cpuperf_deadman: a psc_begin precedes the latch publish"; return 1; }
}
s4() { fbody "$1" 'void cpuperf_status_publish(' | grep -qF "page->deadman = p ? $LOAD : 0;"; }
s5() { # FILES...: prints offenders
    local f n=0 l bad=0
    for f in "$@"; do
        while IFS= read -r l; do
            case $l in
                *"$LOAD"*|"$STORE") ;;
                *) echo "$f: $l"; bad=1 ;;
            esac
            case $l in *'__atomic_store_n(&'*deadman*) n=$((n + 1)) ;; esac
        done < <(code "$f" | grep -E '(->|\.)deadman\b' | sed -E 's/^[[:space:]]*page->deadman = p \? /    /')
    done
    [ "$n" = 1 ] || { echo "latch stores: $n, want exactly 1"; bad=1; }
    [ "$bad" = 0 ]
}
# joined FILE-or-TEXT: comment text on one line (leading ' * ' dropped, blanks collapsed)
joined() { sed -E 's:^[[:space:]]*/?\*+/?[[:space:]]?::; s:\*/::' | tr '\n' ' ' | tr -s ' '; }
L1_BOTH="both cores can pass psc_begin's BUSY check"
l1() { # HEADER BOOT-C
    local h b t
    h=$(awk '/Cross-core rule/ { on = 1 } on { print } on && /\*\// { exit }' "$1" | joined)
    for t in "$L1_BOTH" 'UNRESOLVED U-B27:' 'last write wins' 'INFERRED from Linux'; do
        grep -qF -- "$t" <<<"$h" || { echo "cpuperf_policy.h cross-core rule lacks '$t'"; return 1; }
    done
    b=$(awk '/^\/\* Every vCPU.s tick, both hosts/ { on = 1 } on { print } on && /^void cpuperf_tick_hook\(void\)$/ { exit }' "$2" | joined)
    for t in "$L1_BOTH" 'UNRESOLVED U-B27'; do
        grep -qF -- "$t" <<<"$b" || { echo "cpuperf_boot.c cpuperf_tick_hook comment lacks '$t'"; return 1; }
    done
}

# pol_obj OUT [SRC]: compile SRC (default the real cpuperf_policy.c) with the Makefile's write-set command line into $tmp/OUT.o
cmdline=
pol_cmd() {
    local line t skip=0 a
    mkq $WSET build/dbg_cfg.h >/dev/null 2>&1 || return 1
    line=$(mkq -n -B $WSET build/cpuperf_policy.o 2>/dev/null | grep -E '^[^ ]*clang[^ ]* .*src/cpuperf_policy\.c' | head -n 1)
    [ -n "$line" ] || return 1
    eval "a=($line)"
    cmdline=()
    for t in "${a[@]}"; do
        if [ "$skip" = 1 ]; then skip=0; continue; fi
        case $t in
            -MMD|-MP) ;;
            -MF|-MQ|-o) skip=1 ;;
            src/cpuperf_policy.c) cmdline+=(@SRC@) ;;
            *) cmdline+=("$t") ;;
        esac
    done
}
pol_obj() {
    local out=$1 s=${2:-$pol_c} t args=()
    for t in "${cmdline[@]}"; do [ "$t" = @SRC@ ] && args+=("$s") || args+=("$t"); done
    (cd "$ob" && "${args[@]}" -o "$tmp/$out.o") >"$tmp/$out.log" 2>&1
}
# fdis OBJ FUNC: disassembly (with relocations) of FUNC
fdis() { "$od" -d -r --no-show-raw-insn "$1" | awk -v h="<$2>:" 'index($0, h) && $0 ~ /^[0-9a-f]+ </ { on = 1; next } on && /^$/ { exit } on { print }'; }
first() { awk -v re="$2" '$0 ~ re { print NR; f = 1; exit } END { if (!f) print -1 }' <<<"$1"; }
o1() {
    local d s m c
    d=$(fdis "$1" cpuperf_deadman); [ -n "$d" ] || { echo "cpuperf_deadman not in the object"; return 1; }
    s=$(first "$d" '\tstlrb\t'); m=$(first "$d" '\tdmb\tish$'); c=$(first "$d" 'R_AARCH64_CALL26[ \t]+psc_begin$')
    [ "$c" -gt 0 ] || { echo "cpuperf_deadman: no call to psc_begin"; return 1; }
    [ "$s" -gt 0 ] && [ "$s" -lt "$c" ] || { echo "cpuperf_deadman: no stlrb before the first psc_begin call"; return 1; }
    [ "$m" -gt "$s" ] && [ "$m" -lt "$c" ] || { echo "cpuperf_deadman: no 'dmb ish' between the stlrb and the first psc_begin call"; return 1; }
}
o2() {
    local d l t
    d=$(fdis "$1" veto_wr64); [ -n "$d" ] || { echo "veto_wr64 not in the object"; return 1; }
    l=$(first "$d" '\tldarb\t'); t=$(first "$d" '\tbl?r\t')
    [ "$t" -gt 0 ] && [ "$l" -gt 0 ] && [ "$l" -lt "$t" ] || { echo "veto_wr64: no ldarb before the forwarded store"; return 1; }
}
o3() {
    local f d
    for f in cpuperf_runtime_step desired_of deadman_latched; do
        # a variable, not `fdis | grep -q`: grep -q quits at the first match and pipefail then reports the writer's SIGPIPE as a failure
        d=$(fdis "$1" $f); grep -qP '\tldarb\t' <<<"$d" && return 0
    done
    echo "cpuperf_runtime_step: no ldarb (the latch load in desired_of)"; return 1
}
o4() { ! "$nm" -u "$1" | grep -qE '__atomic_'; }
objrules() { o1 "$1" && o2 "$1" && o3 "$1" && o4 "$1"; }

# ---- tick host (design.md 26.5)
XCHG='__atomic_exchange_n(&t->lock, 1u, __ATOMIC_ACQUIRE)'
GATE2='    if (within(__atomic_load_n(&t->last_us, __ATOMIC_RELAXED), now_us, CPUPERF_TICK_GATE_US)) {'
REL='    __atomic_store_n(&t->lock, 0u, __ATOMIC_RELEASE);'
CAS='__atomic_compare_exchange_n(&t->judge_ms, &j, now_ms, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)'
t1() { # TICK-C
    local b x p r n l
    b=$(fbody "$1" 'u32 cpuperf_tick_step(struct cpuperf_tick *t, struct cpuperf_svc *s, u64 now_us)')
    [ -n "$b" ] || { echo "cpuperf_tick_step not found"; return 1; }
    n=$(grep -cF "$XCHG" <<<"$b"); [ "$n" = 1 ] || { echo "cpuperf_tick_step: $n ACQUIRE lock exchanges, want 1"; return 1; }
    x=$(idx "$b" "$XCHG"); p=$(idx "$b" 'cpuperf_svc_poll(')
    [ "$p" -gt "$x" ] || { echo "cpuperf_tick_step: cpuperf_svc_poll is not after the lock exchange"; return 1; }
    # F2 (review task-B8-TICK): the gate is checked again under the lock, its branch releases the lock and returns GATED
    local g gr gt
    g=$(awk -v s="$GATE2" -v x="$x" 'NR - 1 > x && $0 == s { print NR - 1; f = 1; exit } END { if (!f) print -1 }' <<<"$b")
    [ "$g" -gt "$x" ] && [ "$g" -lt "$p" ] || { echo "cpuperf_tick_step: no gate re-check between the lock exchange and cpuperf_svc_poll"; return 1; }
    gr=$(sed -n "$((g + 2))p" <<<"$b"); gt=$(sed -n "$((g + 4))p" <<<"$b")
    [ "$gr" = "    $REL" ] && [ "$gt" = '        return CPUPERF_TICK_GATED;' ] || { echo "cpuperf_tick_step: the gate re-check does not release the lock and return CPUPERF_TICK_GATED"; return 1; }
    r=$(awk -v s="$REL" '$0 == s { l = NR - 1 } END { print (l == "" ? -1 : l) }' <<<"$b")
    [ "$r" -gt "$p" ] || { echo "cpuperf_tick_step: no RELEASE store of the lock after cpuperf_svc_poll"; return 1; }
    [ "$(sed -n "$((r + 2))p" <<<"$b")" = '    return CPUPERF_TICK_RAN;' ] || { echo "cpuperf_tick_step: the RELEASE store is not directly before return CPUPERF_TICK_RAN"; return 1; }
    while IFS= read -r l; do
        case $l in *"$XCHG"*|*'__atomic_store_n(&t->lock, 0u, __ATOMIC_RELEASE);') ;; *) echo "cpuperf_tick.c: other lock access: $l"; return 1 ;; esac
    done < <(code "$1" | grep -E -- '->lock\b')
}
t2() { # TICK-C
    local b c d l r st
    b=$(fbody "$1" 'bool cpuperf_tick_deadman(struct cpuperf_tick *t, struct cpuperf_svc *s, u64 now_ms)')
    [ -n "$b" ] || { echo "cpuperf_tick_deadman not found"; return 1; }
    grep -qE -- '->lock\b' <<<"$b" && { echo "cpuperf_tick_deadman touches the step lock"; return 1; }
    c=$(idx "$b" "$CAS"); d=$(idx "$b" 'cpuperf_deadman(')
    [ "$c" -ge 0 ] || { echo "cpuperf_tick_deadman: no ACQ_REL compare-and-swap of judge_ms"; return 1; }
    [ "$d" -gt "$c" ] || { echo "cpuperf_tick_deadman: cpuperf_deadman before the claim"; return 1; }
    while IFS= read -r l; do
        case $l in *"$CAS"*|*'__atomic_load_n(&t->judge_ms, __ATOMIC_RELAXED)'*) ;; *) echo "cpuperf_tick.c: other judge_ms access: $l"; return 1 ;; esac
    done < <(code "$1" | grep -E -- '->judge_ms\b')
    r=$(fbody "$1" 'u32 cpuperf_tick_run(struct cpuperf_tick *t, struct cpuperf_svc *s, bool tick_host, u64 now_us, bool *dropped)')
    [ -n "$r" ] || { echo "cpuperf_tick_run not found"; return 1; }
    d=$(idx "$r" 'cpuperf_tick_deadman('); st=$(idx "$r" 'cpuperf_tick_step(')
    [ "$d" -ge 0 ] && [ "$st" -gt "$d" ] || { echo "cpuperf_tick_run: the step is not after the judgement"; return 1; }
}
RSTORE='    __atomic_store_n(&s->round_ok_ms, now_ms, __ATOMIC_RELAXED);'
RSTORE_LIVE='        __atomic_store_n(&s->round_ok_ms, now_ms, __ATOMIC_RELAXED);' # complete(): one level deeper, under `if (live)`
t3() { # SVC-C FILES...
    local svc=$1 f l n=0 bad=0
    shift
    for f in "$@"; do
        while IFS= read -r l; do
            case $l in
                "$RSTORE"|"$RSTORE_LIVE") n=$((n + 1)) ;;
                *'__atomic_load_n(&s->round_ok_ms, __ATOMIC_RELAXED)'*|*'__atomic_load_n(&g_svc.round_ok_ms, __ATOMIC_RELAXED)'*) ;;
                *) echo "$f: $l"; bad=1 ;;
            esac
        done < <(code "$f" | grep -E '(->|\.)round_ok_ms\b')
    done
    [ "$n" = 2 ] || { echo "round_ok_ms stores: $n, want 2"; bad=1; }
    fbody "$svc" 'static void complete(struct cpuperf_svc *s, u64 now_ms, bool live)' | grep -B1 -xF "$RSTORE_LIVE" | head -n 1 | grep -qxF '    if (live)' || { echo "complete() does not store round_ok_ms under 'if (live)'"; bad=1; }
    fbody "$svc" 'void cpuperf_svc_handover(struct cpuperf_svc *s, u64 now_ms)' | grep -qxF "$RSTORE" || { echo "cpuperf_svc_handover does not store round_ok_ms"; bad=1; }
    [ "$bad" = 0 ]
}
t4() { # TICK-H HOOKS-H BOOT-C
    grep -qxF '#if defined(CPUPERF_TICK_HOST) || defined(INPUT_SVC_TICK)' "$1" || { echo "cpuperf_tick.h: the switch is not CPUPERF_TICK_HOST || INPUT_SVC_TICK"; return 1; }
    grep -B1 -xF 'void cpuperf_svc_hook(void);' "$2" | head -n 1 | grep -qxF '#if defined(CPUPERF_GUARD) && !CPUPERF_TICK_HOSTED' || { echo "cpuperf_hooks.h: cpuperf_svc_hook is declared outside '#if defined(CPUPERF_GUARD) && !CPUPERF_TICK_HOSTED'"; return 1; }
    grep -B3 -xF 'void cpuperf_svc_hook(void)' "$3" | grep -qxF '#if !CPUPERF_TICK_HOSTED' || { echo "cpuperf_boot.c: cpuperf_svc_hook is defined outside '#if !CPUPERF_TICK_HOSTED'"; return 1; }
}
# probe DIR DEFS...: a host object calling cpuperf_svc_hook() with DIR's cpuperf_hooks.h; prints whether it references the symbol
probe() {
    local d=$1
    shift
    printf '#include "cpuperf_hooks.h"\nvoid probe(void);\nvoid probe(void) { cpuperf_svc_hook(); }\n' >"$d/probe.c"
    clang -std=gnu11 -O1 -c -DDBG_HOST "$@" -I"$src" -I"$root/include" "$d/probe.c" -o "$d/probe.o" 2>"$d/probe.log" || { echo "probe-fail"; return; }
    "$nm" -u "$d/probe.o" | grep -qw cpuperf_svc_hook && echo ref || echo none
}
t4probe() { # DIR (holding cpuperf_hooks.h and cpuperf_tick.h)
    [ "$(probe "$1" -DCPUPERF_GUARD)" = ref ] || { echo "probe: the svc-host control does not reference cpuperf_svc_hook ($(cat "$1/probe.log" | head -n 2))"; return 1; }
    [ "$(probe "$1" -DCPUPERF_GUARD -DCPUPERF_TICK_HOST)" = none ] || { echo "probe: a CPUPERF_TICK_HOST object references cpuperf_svc_hook"; return 1; }
    [ "$(probe "$1" -DCPUPERF_GUARD -DINPUT_SVC_TICK=1)" = none ] || { echo "probe: an INPUT_SVC_TICK object references cpuperf_svc_hook"; return 1; }
}
o5() {
    local d x c r
    d=$(fdis "$1" cpuperf_tick_step); [ -n "$d" ] || { echo "cpuperf_tick_step not in the object"; return 1; }
    x=$(first "$d" '\t(swpa|swpal|swpab|swpalb|ldaxr)\t'); c=$(first "$d" 'R_AARCH64_CALL26[ \t]+cpuperf_svc_poll$')
    [ "$c" -gt 0 ] || { echo "cpuperf_tick_step: no call to cpuperf_svc_poll"; return 1; }
    [ "$x" -gt 0 ] && [ "$x" -lt "$c" ] || { echo "cpuperf_tick_step: no acquire exchange before the cpuperf_svc_poll call"; return 1; }
    r=$(awk -v c="$c" 'NR > c && /\tstlr\t/ { print NR; f = 1; exit } END { if (!f) print -1 }' <<<"$d")
    [ "$r" -gt "$c" ] || { echo "cpuperf_tick_step: no stlr after the cpuperf_svc_poll call"; return 1; }
}

# ---- G-TS carrier (plan BU4-3)
G_ODD='    __atomic_store_n(&p->seq, odd, __ATOMIC_RELAXED);'
G_EVEN='    __atomic_store_n(&p->seq, odd + 1u, __ATOMIC_RELEASE);'
G_S1='    s1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);'
G_S2='    s2 = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);'
# the regex goes to awk through ENVIRON: -v re= would process its backslash escapes (gawk drops `\(`, the CI runner's awk)
G_RELAXED='__atomic_(store|load)_n\(&p->[a-z_]+(\[c\])?, .*__ATOMIC_RELAXED\)'
g1() {
    local b i f e n bad a s c l
    b=$(fbody "$1" 'void tsens_gts_publish(')
    [ -n "$b" ] || { echo "tsens_gts_publish not found"; return 1; }
    i=$(idx "$b" "$G_ODD"); f=$(idx "$b" '    __atomic_thread_fence(__ATOMIC_RELEASE);'); e=$(idx "$b" "$G_EVEN"); n=$(wc -l <<<"$b")
    [ "$i" -ge 0 ] && [ "$f" = $((i + 1)) ] || { echo "publish: the odd seq store is not directly followed by the RELEASE fence"; return 1; }
    [ "$e" -ge 0 ] && [ "$e" = $((n - 2)) ] || { echo "publish: the last statement is not the RELEASE store of the even seq"; return 1; }
    bad=$(RE="$G_RELAXED" awk -v f="$f" -v e="$e" 'BEGIN { re = ENVIRON["RE"] } NR - 1 > f && NR - 1 < e && /p->/ && $0 !~ re' <<<"$b")
    [ -z "$bad" ] || { echo "publish: a field access that is not a RELAXED __atomic: $bad"; return 1; }
    b=$(fbody "$1" 'bool tsens_gts_consume_info(')
    [ -n "$b" ] || { echo "tsens_gts_consume_info not found"; return 1; }
    a=$(idx "$b" "$G_S1"); f=$(idx "$b" '    __atomic_thread_fence(__ATOMIC_ACQUIRE);'); s=$(idx "$b" "$G_S2"); c=$(idx "$b" 's1 != s2')
    l=$(awk '/__atomic_load_n\(&p->/ && !/&p->seq/ { k = NR - 1 } END { print k + 0 }' <<<"$b")
    [ "$a" -ge 0 ] && [ "$f" -gt "$l" ] && [ "$l" -gt "$a" ] || { echo "consume: the ACQUIRE seq load, the field loads and the ACQUIRE fence are missing or out of order"; return 1; }
    [ "$s" = $((f + 1)) ] && [ "$c" -gt "$s" ] || { echo "consume: the second seq load does not follow the fence, or s1 != s2 is not tested after it"; return 1; }
    bad=$(RE="$G_RELAXED" awk -v a="$a" -v f="$f" 'BEGIN { re = ENVIRON["RE"] } NR - 1 > a && NR - 1 < f && /p->/ && $0 !~ re' <<<"$b")
    [ -z "$bad" ] || { echo "consume: a field load that is not a RELAXED __atomic: $bad"; return 1; }
}

command -v clang >/dev/null 2>&1 || die O1 "no clang"
command -v "$od" >/dev/null 2>&1 || die O1 "no $od"
command -v "$nm" >/dev/null 2>&1 || die O4 "no $nm"
for f in "$pol_c" "$pol_h" "$svc_c" "$boot_c" "$tick_c" "$tick_h" "$hooks_h" "$gts_c"; do [ -f "$f" ] || die selftest "missing $f"; done

# ---- self-test: the real files pass, then each mutant fails its rule
s1 "$pol_c" || die S1 "deadman_latched is not the ACQUIRE load"
r=$(s2 "$pol_c") || die S2 "$r"
r=$(s3 "$pol_c") || die S3 "$r"
s4 "$svc_c" || die S4 "cpuperf_status_publish does not copy the latch with an ACQUIRE load"
pol_files=$(grep -rlE 'struct cpuperf_policy|\bg_pol\b' "$src" --include='*.c' --include='*.h' | sort)
[ -n "$pol_files" ] || die S5 "no file names struct cpuperf_policy"
r=$(s5 $pol_files) || die S5 "a non-atomic or other-order latch access: $(echo $r)"
r=$(l1 "$pol_h" "$boot_c") || die L1 "$r"
pol_cmd || die O1 "no compile line for build/cpuperf_policy.o from make -n -B $WSET"
pol_obj real || die O1 "the write-set cpuperf_policy.o does not compile: $(tail -n 3 "$tmp/real.log" | tr '\n' ' ')"
r=$(objrules "$tmp/real.o") || die O "${r:-__atomic library call in cpuperf_policy.o}"
r=$(t1 "$tick_c") || die T1 "$r"
r=$(t2 "$tick_c") || die T2 "$r"
rok_files=$(grep -rlE '(->|\.)round_ok_ms\b' "$src" --include='*.c' --include='*.h' | sort)
r=$(t3 "$svc_c" $rok_files) || die T3 "$(echo $r)"
r=$(t4 "$tick_h" "$hooks_h" "$boot_c") || die T4 "$r"
mkdir -p "$tmp/p_real" && cp "$hooks_h" "$tick_h" "$tmp/p_real/"
r=$(t4probe "$tmp/p_real") || die T4 "$r"
pol_obj tick "$tick_c" || die O5 "the write-set cpuperf_tick.o does not compile: $(tail -n 3 "$tmp/tick.log" | tr '\n' ' ')"
r=$(o5 "$tmp/tick.o") || die O5 "$r"
o4 "$tmp/tick.o" || die O5 "__atomic library call in cpuperf_tick.o"
r=$(g1 "$gts_c") || die G1 "$r"

mutsrc() { # NAME FILE SED-OR-AWK...: write $tmp/NAME.<ext> and set m to it; it must differ from FILE
    local name=$1 f=$2
    shift 2
    m=$tmp/$name.${f##*.}
    "$@" "$f" >"$m"
    cmp -s "$m" "$f" && die selftest "mutant $name changed nothing"
    return 0
}
# mutant NAME SOURCE-RULE OBJ(yes/no) SED-PROGRAM: a cpuperf_policy.c mutant fails the source rule and, with yes, the object rules
mutant() {
    local name=$1 rule=$2 obj=$3 m
    mutsrc "$name" "$pol_c" sed -e "$4"
    $rule "$m" >/dev/null && die selftest "source rule $rule accepted mutant $name"
    if [ "$obj" = yes ]; then
        cp "$m" "$tmp/cpuperf_policy.c"
        pol_obj "m_$name" "$tmp/cpuperf_policy.c" || die selftest "mutant $name does not compile: $(tail -n 2 "$tmp/m_$name.log" | tr '\n' ' ')"
        objrules "$tmp/m_$name.o" >/dev/null && die selftest "the object rules accepted mutant $name"
    fi
    return 0
}
mutant acq_relaxed s1 yes 's/return __atomic_load_n(&p->deadman, __ATOMIC_ACQUIRE);/return __atomic_load_n(\&p->deadman, __ATOMIC_RELAXED);/'
mutant store_relaxed s3 yes 's/__atomic_store_n(&p->deadman, true, __ATOMIC_SEQ_CST);/__atomic_store_n(\&p->deadman, true, __ATOMIC_RELAXED);/'
mutant store_release s3 no 's/__atomic_store_n(&p->deadman, true, __ATOMIC_SEQ_CST);/__atomic_store_n(\&p->deadman, true, __ATOMIC_RELEASE);/'
mutant fence_deleted s3 yes '/^    __atomic_thread_fence(__ATOMIC_SEQ_CST);$/d'
mutant fence_acquire s3 yes 's/^    __atomic_thread_fence(__ATOMIC_SEQ_CST);$/    __atomic_thread_fence(__ATOMIC_ACQUIRE);/'
mutant veto_deleted s2 yes '/^static int veto_wr64(void \*ctx, u64 pa, u64 val)$/,/^}$/{/^    if (deadman_latched(v->p)) {$/,/^    }$/d}'
# the old order: latch and fence after the drop loop (moved in front of cpuperf_deadman's `return true;`)
mutsrc after_drops "$pol_c" awk -v s="$STORE" -v f="$FENCE" '
    /^bool cpuperf_deadman\(/ { on = 1 }
    on && ($0 == s || $0 == f) { held = held $0 "\n"; next }
    on && $0 == "    return true;" { printf "%s", held; on = 0 }
    { print }'
s3 "$m" >/dev/null && die selftest "S3 accepted the latch after the drops"
cp "$m" "$tmp/cpuperf_policy.c"
pol_obj m_after_drops "$tmp/cpuperf_policy.c" || die selftest "mutant after_drops does not compile"
o1 "$tmp/m_after_drops.o" >/dev/null && die selftest "O1 accepted the latch after the drops"
mutsrc plain_store "$pol_c" sed -e 's/^    __atomic_store_n(&p->deadman, true, __ATOMIC_SEQ_CST);$/    p->deadman = true;/'
s5 "$m" >/dev/null && die selftest "S5 accepted a plain latch store"
mutsrc svc_relaxed "$svc_c" sed -e 's/page->deadman = p ? __atomic_load_n(&p->deadman, __ATOMIC_ACQUIRE)/page->deadman = p ? __atomic_load_n(\&p->deadman, __ATOMIC_RELAXED)/'
s4 "$m" && die selftest "S4 accepted a RELAXED status copy"
mutsrc no_label "$pol_h" sed -e '/UNRESOLVED U-B27:/d'
l1 "$m" "$boot_c" >/dev/null && die selftest "L1 accepted a header without the UNRESOLVED U-B27 line"
mutsrc boot_no_label "$boot_c" sed -e "s/both cores can pass psc_begin's BUSY check/both cores may reach psc_begin/"
l1 "$pol_h" "$m" >/dev/null && die selftest "L1 accepted a cpuperf_boot.c comment without the BUSY window"
# ---- tick-host mutants (design.md 26.5)
# tmutant NAME RULE OBJ(yes/no) SED-PROGRAM: a cpuperf_tick.c mutant fails RULE and, with yes, O5
tmutant() {
    local name=$1 rule=$2 obj=$3 m
    mutsrc "$name" "$tick_c" sed -e "$4"
    $rule "$m" >/dev/null && die selftest "rule $rule accepted mutant $name"
    if [ "$obj" = yes ]; then
        cp "$m" "$tmp/cpuperf_tick.c"
        pol_obj "m_$name" "$tmp/cpuperf_tick.c" || die selftest "mutant $name does not compile: $(tail -n 2 "$tmp/m_$name.log" | tr '\n' ' ')"
        o5 "$tmp/m_$name.o" >/dev/null && die selftest "O5 accepted mutant $name"
    fi
    return 0
}
tmutant xchg_relaxed t1 yes 's/__atomic_exchange_n(&t->lock, 1u, __ATOMIC_ACQUIRE)/__atomic_exchange_n(\&t->lock, 1u, __ATOMIC_RELAXED)/'
tmutant unlock_relaxed t1 yes 's/__atomic_store_n(&t->lock, 0u, __ATOMIC_RELEASE);/__atomic_store_n(\&t->lock, 0u, __ATOMIC_RELAXED);/'
mutsrc unlock_early "$tick_c" awk -v r="$REL" '
    $0 == "    __atomic_store_n(&t->last_us, now_us, __ATOMIC_RELAXED);" { print; print r; moved = 1; next }
    moved && $0 == r && !done { done = 1; next }
    { print }'
t1 "$m" >/dev/null && die selftest "T1 accepted the lock released before the poll"
# F2: the gate re-check under the lock deleted (the second of the two `if (within(` blocks), and kept but without the unlock
mutsrc recheck_deleted "$tick_c" awk -v g="$GATE2" '
    index($0, "__atomic_exchange_n(&t->lock, 1u") { seen = 1 }
    seen && $0 == g && !done { skip = 1; done = 1 }
    skip { if ($0 == "    }") skip = 0; next }
    { print }'
t1 "$m" >/dev/null && die selftest "T1 accepted the gate re-check deleted"
mutsrc recheck_no_unlock "$tick_c" awk -v g="$GATE2" '
    index($0, "__atomic_exchange_n(&t->lock, 1u") { seen = 1 }
    seen && $0 == g { hit = 1 }
    hit && $0 ~ /__atomic_store_n\(&t->lock, 0u/ { hit = 0; next }
    { print }'
t1 "$m" >/dev/null && die selftest "T1 accepted a gate re-check that keeps the lock"
tmutant judge_locks t2 no 's/^    if (!cpuperf_deadman_mask(s->pol))$/    if (__atomic_exchange_n(\&t->lock, 1u, __ATOMIC_ACQUIRE) || !cpuperf_deadman_mask(s->pol))/'
tmutant judge_no_cas t2 no 's/__atomic_compare_exchange_n(&t->judge_ms, &j, now_ms, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)/__atomic_exchange_n(\&t->judge_ms, now_ms, __ATOMIC_RELAXED) != j/'
tmutant step_first t2 no 's/^    bool d = cpuperf_tick_deadman(t, s, now_us \/ 1000u);$/    u32 rc0 = tick_host ? cpuperf_tick_step(t, s, now_us) : 0u;\n    bool d = rc0 \&\& cpuperf_tick_deadman(t, s, now_us \/ 1000u);/'
mutsrc rok_plain "$svc_c" sed -e 's/^    __atomic_store_n(&s->round_ok_ms, now_ms, __ATOMIC_RELAXED);$/    s->round_ok_ms = now_ms;/'
t3 "$m" "$m" >/dev/null && die selftest "T3 accepted a plain round_ok_ms store"
mutsrc rok_no_handover "$svc_c" awk -v s="$RSTORE" '/^void cpuperf_svc_handover\(/ { on = 1 } on && $0 == s { on = 0; next } { print }'
t3 "$m" "$m" >/dev/null && die selftest "T3 accepted a hand-over without the heartbeat store"
mutsrc hook_declared "$hooks_h" sed -e 's/^#if defined(CPUPERF_GUARD) \&\& !CPUPERF_TICK_HOSTED$/#if defined(CPUPERF_GUARD)/'
t4 "$tick_h" "$m" "$boot_c" >/dev/null && die selftest "T4 accepted cpuperf_svc_hook declared in a tick-host image"
mkdir -p "$tmp/p_decl" && cp "$m" "$tmp/p_decl/cpuperf_hooks.h" && cp "$tick_h" "$tmp/p_decl/"
t4probe "$tmp/p_decl" >/dev/null && die selftest "the T4 probe accepted cpuperf_svc_hook declared in a tick-host image"
mutsrc no_isvc "$tick_h" sed -e 's/^#if defined(CPUPERF_TICK_HOST) || defined(INPUT_SVC_TICK)$/#if defined(CPUPERF_TICK_HOST)/'
t4 "$m" "$hooks_h" "$boot_c" >/dev/null && die selftest "T4 accepted a switch without INPUT_SVC_TICK"
mkdir -p "$tmp/p_isvc" && cp "$m" "$tmp/p_isvc/cpuperf_tick.h" && cp "$hooks_h" "$tmp/p_isvc/"
t4probe "$tmp/p_isvc" >/dev/null && die selftest "the T4 probe accepted a switch without INPUT_SVC_TICK"
# ---- G-TS carrier mutants (plan BU4-3)
mutsrc g_even_relaxed "$gts_c" sed -e 's/^    __atomic_store_n(&p->seq, odd + 1u, __ATOMIC_RELEASE);$/    __atomic_store_n(\&p->seq, odd + 1u, __ATOMIC_RELAXED);/'
g1 "$m" >/dev/null && die selftest "G1 accepted a RELAXED even seq store"
mutsrc g_no_rfence "$gts_c" sed -e '/^    __atomic_thread_fence(__ATOMIC_RELEASE);/d'
g1 "$m" >/dev/null && die selftest "G1 accepted a publish without the release fence"
mutsrc g_s1_relaxed "$gts_c" sed -e 's/^    s1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);$/    s1 = __atomic_load_n(\&p->seq, __ATOMIC_RELAXED);/'
g1 "$m" >/dev/null && die selftest "G1 accepted a RELAXED first seq load"
mutsrc g_no_afence "$gts_c" sed -e '/^    __atomic_thread_fence(__ATOMIC_ACQUIRE);/d'
g1 "$m" >/dev/null && die selftest "G1 accepted a consume without the acquire fence"
mutsrc g_afence_late "$gts_c" awk -v s="$G_S2" '/^    __atomic_thread_fence\(__ATOMIC_ACQUIRE\);/ { held = $0; next } { print } $0 == s && held { print held; held = "" }'
g1 "$m" >/dev/null && die selftest "G1 accepted the acquire fence after the second seq load"
mutsrc g_no_seqcmp "$gts_c" sed -e 's/if (s1 != s2 || inf.round == 0/if (inf.round == 0/'
g1 "$m" >/dev/null && die selftest "G1 accepted a consume that does not compare the two seq loads"
# the real files still pass after the mutants
s1 "$pol_c" && s2 "$pol_c" >/dev/null && s3 "$pol_c" >/dev/null && s4 "$svc_c" || die selftest "a real file fails after the mutants"
t1 "$tick_c" >/dev/null && t2 "$tick_c" >/dev/null && t3 "$svc_c" $rok_files >/dev/null && t4 "$tick_h" "$hooks_h" "$boot_c" >/dev/null || die selftest "a real tick-host file fails after the mutants"
g1 "$gts_c" >/dev/null || die selftest "the real tsens_gts.c fails G1 after the mutants"
[ ! -e "$ob/build/cpuperf_policy.o" ] || [ "$ob/build/cpuperf_policy.o" -ot "$tmp" ] || die selftest "an object was written into openboot/build"

echo "check_cpuperf_order: PASS"
