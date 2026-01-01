#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The trackpad path's SMC session has one owner at a time and is handed to cpuperf only by a one-way claim (design.md section 21.3
# items 1-2 and 7; plan task BS-3). Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed
# registers), later a native Windows driver.
#  O1. No caller of the host register path: `ui_mtp_ctl|ui_mtp_rd|ui_mtp_wr|ui_mtp_step` occur (whole words) in openboot/src only in
#      ui_mtp_probe.c (definitions), ui.h (prototypes) and proxy.c (P_MTP_RD / P_MTP_CTL, which call the guarded entry points ui_mtp_rd / ui_mtp_ctl; no ui_mtp_wr, no ui_mtp_step). PROVEN no other caller at 5545759 (F-S5), proxy.c added by the merge with the proxy hold branch. A caller would be a second SMC mailbox
#      user next to the cpuperf session and needs a review of design.md section 21.3 first.
#  O2. `ui_mtp_smc_peek|ui_mtp_smc_claim` occur in openboot/src only in ui_mtp_probe.c (definitions), ui_mtp_smc.h (prototypes) and
#      smc.c (the session glue, the only caller, on the boot core after input_handover). A mention inside a one-line comment is not
#      a use (smc_session.h: "filled by ui_mtp_smc_peek (BS-3)").
#  O3. The default ui_mtp_probe.o defines neither symbol; the SMC_INIT_PROBE=1 one defines both. Both objects are compiled with the
#      Makefile's own command line (taken from `make -n -B build/ui_mtp_probe.o`) into a scratch directory, so no ui_mtp_probe.o is
#      left in openboot/build (check_mtp_quiet.sh would then demand the other firmware objects). The SMC_INIT_PROBE=1 build/dbg_cfg.h
#      is written for a single-object compile (never an image goal); the EXIT trap writes
#      the default build/dbg_cfg.h back. Without clang or llvm-nm this fails, it never passes.
#  O4. The hand-over itself, textually, inside each function body (awk extractor: from the definition line without ';' to the first
#      line that is exactly '}'): (1) ui_mtp_wr starts with #ifdef SMC_INIT_PROBE / if (g_smc_taken && (slot == 5 || slot == 7)) /
#      return 0xBAD0; / #endif, before slot_va((2) smc_ctl starts with if (g_smc_taken && cmd >= 0x400 && cmd <= 0x40f) / return
#      0x100;, before cmd == 0x601; (3) smc_tick (the host SMC client's tick, final-review-2 L-2), afe_tick and afe_finish start with the guarded if (g_smc_taken) / return;; (4) af_start has
#      if (g_smc_taken) {, g_af = AF_FAIL; and return; before its first map_page((5) ui_mtp_smc_claim holds the refusing condition,
#      return false;, g_smc_taken = true; and return true;; (6) ui_mtp_smc_peek holds the exact state mapping, the next_id and the win
#      lines; (7) `g_smc_taken = ` occurs exactly once in the file. (Review task-BS-3 M-1.)
#  Self-test (first): O1 on smc_session_bad/planted_ctl_caller.c and O2 on smc_session_bad/planted_claim_caller.c must fail; O4 must
#      fail on seven mutants of ui_mtp_probe.c made in $tmp (af_start guard deleted, smc_tick guard deleted, claim reduced to `if (g_smc_taken)`, the wr guard
#      covering slot 5 only, afe_tick guard deleted, the latch line removed, peek DONE mapped to BUSY).
#  The session sender must not drift away from the trackpad AFE path unnoticed (design.md section 21.3 item 6, section 21.5; plan BS-5).
#  Fixed-string checks (grep -F; a define line of smc_session.h or smc_xport_mbox.h matches as a whole line up to a trailing comment).
#  Every ui_mtp_probe.c token is searched inside the body of the one function that holds the AFE path (af_start for W1, afe_tick for
#  W2, W4's window line and W6; the fbody extractor), never in the whole file (smc_ctl holds a second copy of the START_EP word), and
#  every token is closed on the right by its delimiter (`2))`, `20) {`, `3000 &&`, `0x4000)`), so `>= 200` is not `>= 20`
#  (review task-BS-5 M-1). smc.c's SMC_INITIALIZE define is matched as a whole line.
#  W1  AP_PWR_STATE ON word: af_start `smc_send(0, (0xBULL << 52) | 0x20)` = smc_session.h SMC_SESS_W_AP_PWR_ON.
#  W2  START_EP 0x20 word: afe_tick `smc_send(0, (5ULL << 52) | (0x20ULL << 32) | 2))` = SMC_SESS_W_START_EP20.
#  W3  INITIALIZE: ui_mtp_core.c smc_msg_initialize `0x17 | ((u64)(id & 15) << 12)`; smc.c `#define SMC_INITIALIZE       0x17` (whole line), SMC_MSG_TYPE GENMASK(7, 0)
#      and FIELD_PREP(SMC_MSG_TYPE, SMC_INITIALIZE) inside its `#ifdef SMC_INIT_PROBE` block (the glue passes it to smc_sess_begin).
#  W4  region and window check: SMC_REGION_PA/SZ of ui_mtp_probe.c = SMC_SESS_REGION_PA/SZ_T6050, `m + 64 >` and
#      `((m & 0x3fff) + 64) > 0x4000)` on the afe_tick window check line = SMC_SESS_WIN_CHECK_LEN 64u.
#  W5  mailbox: SMC_PA_MBOX and the seven lines `#define A2I_CTRL 0x110` .. `#define MBOX_EMPTY (1u << 17)` of ui_mtp_probe.c; the
#      SMC_MBOX_* values of smc_xport_mbox.h are equal numbers (shell arithmetic after dropping u/ULL suffixes).
#  W6  timing: afe_tick `now_ms - g_af_t >= 20) {`, `>= 80) {`, `> 3000 &&` = SMC_SESS_T_STARTEP_US 20000u, T_INIT_US 80000u,
#      T_WINDOW_US 3000000u.
#  W7  the ten name strings of dbg_cpuperf.c's step_names equal those of smc_sess_why_str's table (smc_session.c) in order.
#  W8  provenance pointers (final-review-2 L-1): smc_session.[ch], smc_xport_mbox.[ch] and smc_engine.h cite `ui_mtp_probe.c` only with the
#      revision the line number belongs to (`ui_mtp_probe.c@22d7368:1285`) or by function name; a bare `ui_mtp_probe.c:<n>` drifts
#      whenever that file gains a line (BS-3 did) and is refused, and so is the space form `ui_mtp_probe.c <n>` (review task-FR2-S9L L-2). smc_engine.h no longer mentions an rtkit binding (the RTKit path is gone).
#  N1  smc_session.[ch], smc_xport_mbox.[ch], cpuperf_boot.c and the `#ifdef SMC_INIT_PROBE` block of smc.c (awk-extracted, nested
#      #if depth counted) match none of: the ASC page and its CPU_CONTROL word, the RTKit and ASC-driver calls, the IOP power state,
#      quiesce and shutdown words, the SMC write opcodes (comments count: reword them). Pattern list in the NBAN variable below.
#  N2  smc_session.c has exactly three `smc_mbox_post(` calls, naming SMC_SESS_W_AP_PWR_ON, SMC_SESS_W_START_EP20 and
#      `smc_with_id(s->init_word, 0)`; smc.c (the glue) never calls smc_mbox_post.
#  Self-test (before the rules): W8 on smc_session_bad/planted_cite.h and on its space-form copy in $tmp must fail; N1 on smc_session_bad/planted_rtkit.c and W2 against smc_session_bad/planted_startep.h must fail, plus
#      sed mutants of smc_session.h (a changed time, a changed region size), six drift mutants of ui_mtp_probe.c/smc.c in $tmp (afe_tick
#      START_EP word `| 3` with smc_ctl's copy untouched, `>= 200`, `>= 800`, `> 30000`, `> 0x40000`, SMC_INITIALIZE 0x170) and of smc_session.c (a fourth post) in $tmp.
# Final line: `check_smc_session: PASS` or `check_smc_session: FAIL <rule> <reason>`.
# Usage: check_smc_session.sh   (LLVM_NM names llvm-nm)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
ob=$root/openboot
src=$ob/src
bad=$here/smc_session_bad
nm=${LLVM_NM:-llvm-nm}
tmp=$(mktemp -d)

mkq() { env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -C "$ob" USE_CLANG=1 "$@"; }
restore() { mkq build/dbg_cfg.h >/dev/null 2>&1; rm -rf "$tmp"; }
trap restore EXIT
die() { echo "check_smc_session: FAIL $1 $2"; exit 1; }

# offenders MODE ALLOWED-FILES PATTERN PATHS...: every file under PATHS with a whole-word PATTERN hit that is not one of ALLOWED-FILES.
# MODE all counts every hit (O1); MODE code ignores hits inside one-line /* */ and // comments (O2: smc_session.h names the peek in
# the comment of struct smc_afe_snap, a plan-given line that BS-5 compares textually). A name in a multi-line comment still counts.
offenders() {
    local mode=$1 allowed=$2 pat=$3 f
    shift 3
    grep -rlwE -- "$pat" "$@" 2>/dev/null | while read -r f; do
        case " $allowed " in *" $f "*) continue ;; esac
        if [ "$mode" = code ]; then
            sed -E 's://.*$::; s:/\*([^*]|\*+[^*/])*\*+/::g' "$f" | grep -qwE -- "$pat" || continue
        fi
        echo "$f"
    done
}
# proxy.c (merged from main, not in the cpuperf branch): its P_MTP_RD / P_MTP_CTL opcodes call ui_mtp_rd and ui_mtp_ctl, which are the guarded entry points
# of ui_mtp_probe.c themselves (O4 pins the claim guards inside them); proxy.c has no register path of its own and never calls ui_mtp_wr or ui_mtp_step.
o1() { offenders all "$src/ui_mtp_probe.c $src/ui.h $src/proxy.c" 'ui_mtp_ctl|ui_mtp_rd|ui_mtp_wr|ui_mtp_step' "$@"; }
o2() { offenders code "$src/ui_mtp_probe.c $src/ui_mtp_smc.h $src/smc.c" 'ui_mtp_smc_peek|ui_mtp_smc_claim' "$@"; }

# o4 FILE: prints the first violated item of O4 and returns 1, or returns 0.
fbody() { awk -v pat="$2" 'index($0, pat) && !/;/ { on = 1 } on { print } on && $0 == "}" { exit }' "$1"; }
o4() {
    local f=$1 b n i want
    local -a L
    # first_lines NAME DEF-PATTERN BEFORE-PATTERN PREFIX...: lines 2.. of the body (line 1 is the "{") start with the given prefixes.
    first_lines() {
        local name=$1 def=$2 before=$3 k
        shift 3
        b=$(fbody "$f" "$def"); [ -n "$b" ] || { echo "$name not found"; return 1; }
        mapfile -t L <<<"$b"
        [ "${L[1]:-}" = "{" ] || { echo "$name: no opening brace after the definition"; return 1; }
        k=2
        for want in "$@"; do
            case "${L[$k]:-}" in "$want"*) ;; *) echo "$name: line $k of the body is not '$want'"; return 1 ;; esac
            k=$((k + 1))
        done
        [ -z "$before" ] || case "${L[$k]:-}" in *"$before"*) ;; *) echo "$name: '$before' does not follow the guard directly"; return 1 ;; esac
    }
    has() { grep -qxF -- "$2" <<<"$1"; }
    first_lines ui_mtp_wr 'UI_BX u64 ui_mtp_wr(u32 slot, u32 off, u32 size, u64 val)' 'slot_va(' \
        '#ifdef SMC_INIT_PROBE' '    if (g_smc_taken && (slot == 5 || slot == 7))' '        return 0xBAD0;' '#endif' || return 1
    first_lines smc_ctl 'UI_STATIC u64 smc_ctl(u32 cmd)' 'cmd == 0x601' \
        '#ifdef SMC_INIT_PROBE' '    if (g_smc_taken && cmd >= 0x400 && cmd <= 0x40f)' '        return 0x100;' '#endif' || return 1
    for n in smc_tick afe_tick afe_finish; do
        first_lines $n "UI_STATIC void $n(" '' '#ifdef SMC_INIT_PROBE' '    if (g_smc_taken)' '        return;' '#endif' || return 1
        [ "${L[2]}" = '#ifdef SMC_INIT_PROBE' ] && [ "${L[3]}" = '    if (g_smc_taken)' ] || { echo "$n: guard is not the first statement"; return 1; }
    done
    b=$(fbody "$f" 'UI_STATIC void af_start(u32 now_ms)'); [ -n "$b" ] || { echo "af_start not found"; return 1; }
    mapfile -t L <<<"$b"
    local pg=-1 pa=-1 pr=-1 pm=-1
    for i in "${!L[@]}"; do
        case "${L[$i]}" in
            '    if (g_smc_taken) {'*) [ $pg -lt 0 ] && pg=$i ;;
            '        g_af = AF_FAIL;') [ $pa -lt 0 ] && pa=$i ;;
            '        return;') [ $pr -lt 0 ] && pr=$i ;;
            *'map_page('*) [ $pm -lt 0 ] && pm=$i ;;
        esac
    done
    [ $pg -ge 0 ] && [ $pa -gt $pg ] && [ $pr -gt $pa ] || { echo "af_start: 'if (g_smc_taken) {', 'g_af = AF_FAIL;', 'return;' missing or out of order"; return 1; }
    [ $pm -gt $pr ] || { echo "af_start: the guard does not precede the first map_page("; return 1; }
    b=$(fbody "$f" 'UI_BX bool ui_mtp_smc_claim(void)'); [ -n "$b" ] || { echo "ui_mtp_smc_claim not found"; return 1; }
    mapfile -t L <<<"$b"
    [ "${L[2]:-}" = '    if (g_smc_taken || (g_af != AF_DONE && g_af != AF_OFF))' ] && [ "${L[3]:-}" = '        return false;' ] \
        && [ "${L[4]:-}" = '    g_smc_taken = true;' ] && [ "${L[5]:-}" = '    return true;' ] \
        || { echo "ui_mtp_smc_claim: the refusing condition, the latch or the returns changed"; return 1; }
    b=$(fbody "$f" 'UI_BX bool ui_mtp_smc_peek(struct smc_afe_snap *out)'); [ -n "$b" ] || { echo "ui_mtp_smc_peek not found"; return 1; }
    has "$b" '    out->state = g_af == AF_OFF ? SMC_AFE_OFF : g_af == AF_DONE ? SMC_AFE_DONE : g_af == AF_FAIL ? SMC_AFE_FAIL : SMC_AFE_BUSY;' \
        || { echo "ui_mtp_smc_peek: the state mapping changed"; return 1; }
    has "$b" '    out->next_id = (u8)(g_af_id & 15);' || { echo "ui_mtp_smc_peek: next_id line changed"; return 1; }
    has "$b" '    out->win = g_af_win;' || { echo "ui_mtp_smc_peek: win line changed"; return 1; }
    n=$(grep -cF -- 'g_smc_taken = ' "$f")
    [ "$n" = 1 ] || { echo "'g_smc_taken = ' occurs $n times, want exactly 1"; return 1; }
    return 0
}

# Self-test: each planted caller must be found by its rule.
for f in "$bad/planted_ctl_caller.c" "$bad/planted_claim_caller.c"; do
    [ -f "$f" ] || die selftest "fixture missing: $f"
done
[ -n "$(o1 "$src" "$bad/planted_ctl_caller.c")" ] || die selftest "O1 accepted smc_session_bad/planted_ctl_caller.c"
[ -n "$(o2 "$src" "$bad/planted_claim_caller.c")" ] || die selftest "O2 accepted smc_session_bad/planted_claim_caller.c"

# O4 self-test: the real file passes, and each mutant (name|sed or awk program) must fail.
real=$src/ui_mtp_probe.c
r=$(o4 "$real") || die O4 "$r"
mut() { # NAME PROGRAM...: write $tmp/mut_NAME.c with the sed program; it must differ from the real file and O4 must reject it
    local name=$1 pr=$tmp/mut_$1.c
    shift
    sed "$@" "$real" >"$pr"
    cmp -s "$pr" "$real" && die selftest "mutant $name changed nothing"
    o4 "$pr" >/dev/null && die selftest "O4 accepted mutant $name"
    return 0
}
mut af_start_guard_deleted '/^UI_STATIC void af_start(u32 now_ms)$/,/^}$/{/^#ifdef SMC_INIT_PROBE$/,/^#endif$/d}'
mut claim_reduced -e '/^UI_BX bool ui_mtp_smc_claim(void)$/,/^}$/s/if (g_smc_taken || (g_af != AF_DONE \&\& g_af != AF_OFF))/if (g_smc_taken)/'
mut wr_guard_slot5_only 's/if (g_smc_taken \&\& (slot == 5 || slot == 7))/if (g_smc_taken \&\& slot == 5)/'
mut afe_tick_guard_deleted '/^UI_STATIC void afe_tick(u32 now_ms)$/,/^}$/{/^#ifdef SMC_INIT_PROBE$/,/^#endif$/d}'
mut smc_tick_guard_deleted '/^UI_STATIC void smc_tick(u32 now_ms)$/,/^}$/{/^#ifdef SMC_INIT_PROBE$/,/^#endif$/d}'
mut latch_removed '/^    g_smc_taken = true;$/d'
mut peek_done_busy 's/g_af == AF_DONE ? SMC_AFE_DONE/g_af == AF_DONE ? SMC_AFE_BUSY/'


# ---- W1-W7, N1-N2: the session code against the trackpad AFE path (plan BS-5) ----
mbox_h=$src/smc_xport_mbox.h
sess_h=$src/smc_session.h
sess_c=$src/smc_session.c
probe_c=$src/ui_mtp_probe.c
core_c=$src/ui_mtp_core.c
smc_c=$src/smc.c
dbgc=$src/dbg/dbg_cpuperf.c
# a define line of HDR: exactly STR, or STR followed by blanks and anything (a trailing comment)
has_def() { awk -v s="$2" 'index($0, s) == 1 && (length($0) == length(s) || substr($0, length(s) + 1, 1) ~ /[ \t]/) { f = 1 } END { exit !f }' "$1"; }
has_str() { grep -qF -- "$2" "$1"; }
has_line() { grep -qxF -- "$2" "$1"; }
# first line of FILE holding STR that also holds every further argument
line_with() { local f=$1 l t ok; shift; while IFS= read -r l; do ok=1; for t in "$@"; do case $l in *"$t"*) ;; *) ok=0 ;; esac; done; [ $ok = 1 ] && return 0; done <"$f"; return 1; }
# num DEFINE-NAME FILE: the value of `#define NAME value` after dropping comments and u/ULL suffixes, evaluated by the shell
num() {
    local v
    v=$(awk -v n="$1" '$1 == "#define" && $2 == n { $1 = ""; $2 = ""; print; exit }' "$2" | sed -e 's://.*$::' -e 's:/\*.*\*/::' \
        -e 's/\([0-9a-fA-FxX]\)[uU][lL]*\b/\1/g') || return 1
    [ -n "$v" ] || return 1
    echo $((v))
}
# smc_block FILE: the lines of the outermost `#ifdef SMC_INIT_PROBE` block of FILE (nested #if/#ifdef/#ifndef counted)
smc_block() {
    awk '/^#ifdef SMC_INIT_PROBE/ && !on { on = 1; d = 1; next }
         on && /^#(if|ifdef|ifndef)[ \t]/ { d++ }
         on && /^#endif/ { d--; if (d == 0) { exit } }
         on { print }' "$1"
}
NBAN='0x28c600000|0x28c600044|\b0x44\b|CPU_CONTROL|rtkit_|asc_(init|cpu|send|recv)|IOP_PWR|\b0x220\b|quiesce|smc_shutdown|smc_write_u32|SMC_WRITE_KEY|SMC_RW_KEY'
n1() { grep -nE -- "$NBAN" "$@"; } # prints the offenders; returns 0 when there are some

# in_fn FILE FUNC-DEFINITION STR: STR occurs in the body of that function (fbody), not elsewhere in FILE
in_fn() { fbody "$1" "$2" | grep -qF -- "$3"; }
AFT='UI_STATIC void afe_tick(u32 now_ms)'
AFS='UI_STATIC void af_start(u32 now_ms)'
w1() { in_fn "$1" "$AFS" 'smc_send(0, (0xBULL << 52) | 0x20)' && has_def "$2" '#define SMC_SESS_W_AP_PWR_ON ((0xBULL << 52) | 0x20)'; }
w2() { in_fn "$1" "$AFT" 'smc_send(0, (5ULL << 52) | (0x20ULL << 32) | 2))' && has_def "$2" '#define SMC_SESS_W_START_EP20 ((5ULL << 52) | (0x20ULL << 32) | 2)'; }
w3() { # ui_mtp_core.c smc.c
    has_str "$1" 'return 0x17 | ((u64)(id & 15) << 12);' && has_line "$2" '#define SMC_INITIALIZE       0x17' \
        && has_str "$2" '#define SMC_MSG_TYPE GENMASK(7, 0)' && smc_block "$2" | grep -qF 'FIELD_PREP(SMC_MSG_TYPE, SMC_INITIALIZE)'
}
w4() { # ui_mtp_probe.c smc_session.h
    has_str "$1" '#define SMC_REGION_PA 0x28de00000ULL' && has_str "$1" '#define SMC_REGION_SZ 0x140000ULL' \
        && has_def "$2" '#define SMC_SESS_REGION_PA_T6050 0x28de00000ULL' && has_def "$2" '#define SMC_SESS_REGION_SZ_T6050 0x140000ULL' \
        && fbody "$1" "$AFT" | grep -F -- 'm + 64 >' | grep -qF -- '((m & 0x3fff) + 64) > 0x4000)' && has_def "$2" '#define SMC_SESS_WIN_CHECK_LEN 64u'
}
w5() { # ui_mtp_probe.c smc_xport_mbox.h
    local f=$1 h=$2 a b pair
    has_line "$f" '#define SMC_PA_MBOX 0x28c608000ULL' || return 1
    for a in '#define A2I_CTRL 0x110' '#define I2A_CTRL 0x114' '#define A2I_SEND0 0x800' '#define A2I_SEND1 0x808' '#define I2A_RECV0 0x830' \
             '#define I2A_RECV1 0x838' '#define MBOX_EMPTY (1u << 17)'; do
        has_line "$f" "$a" || return 1
    done
    for pair in SMC_PA_MBOX:SMC_MBOX_PA_T6050 A2I_CTRL:SMC_MBOX_A2I_CTRL I2A_CTRL:SMC_MBOX_I2A_CTRL A2I_SEND0:SMC_MBOX_A2I_SEND0 \
                A2I_SEND1:SMC_MBOX_A2I_SEND1 I2A_RECV0:SMC_MBOX_I2A_RECV0 I2A_RECV1:SMC_MBOX_I2A_RECV1 MBOX_EMPTY:SMC_MBOX_CTRL_EMPTY; do
        a=$(num "${pair%%:*}" "$f") || return 1
        b=$(num "${pair##*:}" "$h") || return 1
        [ "$a" = "$b" ] || return 1
    done
}
w6() { # ui_mtp_probe.c smc_session.h
    in_fn "$1" "$AFT" 'now_ms - g_af_t >= 20) {' && in_fn "$1" "$AFT" 'now_ms - g_af_t >= 80) {' && in_fn "$1" "$AFT" 'now_ms - g_af_t > 3000 &&' \
        && has_def "$2" '#define SMC_SESS_T_STARTEP_US 20000u' && has_def "$2" '#define SMC_SESS_T_INIT_US 80000u' \
        && has_def "$2" '#define SMC_SESS_T_WINDOW_US 3000000u'
}
# strings of the array whose declaration line holds $2, up to the closing "};"
name_list() { awk -v pat="$2" 'index($0, pat) { on = 1 } on { print } on && /};/ { exit }' "$1" | grep -o '"[^"]*"' | tr '\n' ' '; }
w7() { # dbg_cpuperf.c smc_session.c
    local a b
    a=$(name_list "$1" 'step_names[]'); b=$(name_list "$2" 'why_names[]')
    [ -n "$a" ] && [ "$a" = "$b" ] && [ "$(echo $a | wc -w)" = 10 ]
}
# w8 FILES...: no bare `ui_mtp_probe.c:<digits>` (nor `ui_mtp_probe.c <digits>`) citation, and no "rtkit binding" in smc_engine.h; prints the offenders.
w8() {
    local bad=0
    if grep -nE 'ui_mtp_probe\.c[: ][0-9]' "$@" >&2; then bad=1; fi
    if grep -n 'rtkit binding' "$@" >&2; then bad=1; fi
    [ "$bad" = 0 ]
}
n2() { # smc_session.c smc.c
    local n
    n=$(grep -o 'smc_mbox_post(' "$1" | wc -l)
    [ "$n" = 3 ] || return 1
    [ "$(grep -c 'smc_mbox_post(' "$1")" = 3 ] || return 1
    line_with "$1" 'smc_mbox_post(' 'SMC_SESS_W_AP_PWR_ON' || return 1
    line_with "$1" 'smc_mbox_post(' 'SMC_SESS_W_START_EP20' || return 1
    line_with "$1" 'smc_mbox_post(' 'smc_with_id(s->init_word, 0)' || return 1
    ! grep -q 'smc_mbox_post' "$2"
}

# self-test: fixtures and mutants must be rejected, the real files accepted
for f in "$bad/planted_rtkit.c" "$bad/planted_startep.h"; do
    [ -f "$f" ] || die selftest "fixture missing: $f"
done
[ -f "$bad/planted_cite.h" ] || die selftest "fixture missing: $bad/planted_cite.h"
w8 "$bad/planted_cite.h" 2>/dev/null && die selftest "W8 accepted smc_session_bad/planted_cite.h"
sed 's/ui_mtp_probe\.c:1338/ui_mtp_probe.c 1338/' "$bad/planted_cite.h" >"$tmp/cite_space.h" # the space form (review task-FR2-S9L L-2)
cmp -s "$tmp/cite_space.h" "$bad/planted_cite.h" && die selftest "mutant cite_space changed nothing"
w8 "$tmp/cite_space.h" 2>/dev/null && die selftest "W8 accepted a bare 'ui_mtp_probe.c <digits>' citation"
n1 "$bad/planted_rtkit.c" >/dev/null || die selftest "N1 accepted smc_session_bad/planted_rtkit.c"
w2 "$probe_c" "$bad/planted_startep.h" && die selftest "W2 accepted smc_session_bad/planted_startep.h"
w2 "$probe_c" "$sess_h" || die W2 "the real pair fails W2 (checked before the mutants)"
cp "$sess_h" "$tmp/h_time.h"; sed -i 's/#define SMC_SESS_T_INIT_US 80000u/#define SMC_SESS_T_INIT_US 50000u/' "$tmp/h_time.h"
cmp -s "$tmp/h_time.h" "$sess_h" && die selftest "mutant h_time changed nothing"
w6 "$probe_c" "$tmp/h_time.h" && die selftest "W6 accepted a changed INITIALIZE gap"
cp "$sess_h" "$tmp/h_reg.h"; sed -i 's/#define SMC_SESS_REGION_SZ_T6050 0x140000ULL/#define SMC_SESS_REGION_SZ_T6050 0x150000ULL/' "$tmp/h_reg.h"
cmp -s "$tmp/h_reg.h" "$sess_h" && die selftest "mutant h_reg changed nothing"
w4 "$probe_c" "$tmp/h_reg.h" && die selftest "W4 accepted a changed region size"
cp "$mbox_h" "$tmp/m_a2i.h"; sed -i 's/#define SMC_MBOX_A2I_SEND0  0x800u/#define SMC_MBOX_A2I_SEND0  0x810u/' "$tmp/m_a2i.h"
cmp -s "$tmp/m_a2i.h" "$mbox_h" && die selftest "mutant m_a2i changed nothing"
w5 "$probe_c" "$tmp/m_a2i.h" && die selftest "W5 accepted a changed SEND0 offset"
cp "$sess_c" "$tmp/s_post.c"; printf '\nstatic void planted(struct smc_session *s) { smc_mbox_post(s->mx, 0, 1); }\n' >>"$tmp/s_post.c"
n2 "$tmp/s_post.c" "$smc_c" && die selftest "N2 accepted a fourth smc_mbox_post in smc_session.c"
cp "$sess_c" "$tmp/s_names.c"; sed -i 's/"timeout", "window"/"timeout", "windows"/' "$tmp/s_names.c"
cmp -s "$tmp/s_names.c" "$sess_c" && die selftest "mutant s_names changed nothing"
w7 "$dbgc" "$tmp/s_names.c" && die selftest "W7 accepted a changed name"

# drift mutants (review task-BS-5 M-1): each differs from the real file and makes its rule fail
dmut() { # NAME RULE SRC-FILE SEDPROGRAM: the sed mutant of SRC-FILE goes to the rule in place of the real file
    local name=$1 rule=$2 srcf=$3 prog=$4 m=$tmp/d_$1
    sed "$prog" "$srcf" >"$m"
    cmp -s "$m" "$srcf" && die selftest "mutant $name changed nothing"
    case $rule in
        w2) w2 "$m" "$sess_h" ;; w6a|w6b|w6c) w6 "$m" "$sess_h" ;; w4) w4 "$m" "$sess_h" ;; w3) w3 "$core_c" "$m" ;;
    esac && die selftest "mutant $name was accepted by $rule"
    return 0
}
dmut afe_startep_3 w2 "$probe_c" '/^UI_STATIC void afe_tick(u32 now_ms)$/,/^}$/s/(0x20ULL << 32) | 2))/(0x20ULL << 32) | 3))/'
grep -qF -- '(0x20ULL << 32) | 2) || !smc_send(0x20, smc_msg_initialize' "$probe_c" || die selftest "smc_ctl's START_EP line moved (the M1 mutant needs it)"
dmut gap_200 w6a "$probe_c" 's/now_ms - g_af_t >= 20) {/now_ms - g_af_t >= 200) {/'
dmut gap_800 w6b "$probe_c" 's/now_ms - g_af_t >= 80) {/now_ms - g_af_t >= 800) {/'
dmut bound_30000 w6c "$probe_c" 's/now_ms - g_af_t > 3000 \&\&/now_ms - g_af_t > 30000 \&\&/'
dmut win_40000 w4 "$probe_c" 's/((m \& 0x3fff) + 64) > 0x4000)/((m \& 0x3fff) + 64) > 0x40000)/'
dmut init_170 w3 "$smc_c" 's/^#define SMC_INITIALIZE       0x17$/#define SMC_INITIALIZE       0x170/'
w1 "$probe_c" "$sess_h" && w3 "$core_c" "$smc_c" && w4 "$probe_c" "$sess_h" && w6 "$probe_c" "$sess_h" || die selftest "a real pair fails after the drift mutants"

# O1, O2 on the real tree.
hit=$(o1 "$src")
[ -z "$hit" ] || die O1 "host register path called outside ui_mtp_probe.c/ui.h: $(echo $hit)"
hit=$(o2 "$src")
[ -z "$hit" ] || die O2 "SMC session peek/claim outside ui_mtp_probe.c/ui_mtp_smc.h/smc.c: $(echo $hit)"

# W/N rules on the real tree.
w1 "$probe_c" "$sess_h" || die W1 "AP_PWR_STATE ON word differs between ui_mtp_probe.c and smc_session.h"
w2 "$probe_c" "$sess_h" || die W2 "START_EP 0x20 word differs between ui_mtp_probe.c and smc_session.h"
w3 "$core_c" "$smc_c" || die W3 "INITIALIZE encoding: ui_mtp_core.c smc_msg_initialize or the smc.c SMC_INITIALIZE glue changed"
w4 "$probe_c" "$sess_h" || die W4 "iop-smc-nub region or the window check differs between ui_mtp_probe.c and smc_session.h"
w5 "$probe_c" "$mbox_h" || die W5 "mailbox PA or register offsets differ between ui_mtp_probe.c and smc_xport_mbox.h"
w6 "$probe_c" "$sess_h" || die W6 "gaps or the 3 s bound differ between ui_mtp_probe.c and smc_session.h"
w8 "$sess_h" "$sess_c" "$mbox_h" "$src/smc_xport_mbox.c" "$src/smc_engine.h" || die W8 "a bare ui_mtp_probe.c:<line> citation or the stale rtkit-binding comment (lines above): cite ui_mtp_probe.c@<rev>:<line> or a function name"
w7 "$dbgc" "$sess_c" || die W7 "dbg_cpuperf.c step_names differs from smc_sess_why_str's table (ten names, enum order)"
smc_block "$smc_c" >"$tmp/smc_block.c"
[ -s "$tmp/smc_block.c" ] || die N1 "no #ifdef SMC_INIT_PROBE block found in smc.c"
hit=$(n1 "$sess_h" "$sess_c" "$mbox_h" "$src/smc_xport_mbox.c" "$src/cpuperf_boot.c" "$tmp/smc_block.c") \
    && die N1 "banned token in the session code: $(echo "$hit" | head -n 3 | tr '\n' ' ')"
n2 "$sess_c" "$smc_c" || die N2 "smc_session.c does not hold exactly the three planned smc_mbox_post calls, or smc.c posts"

# O3: compile ui_mtp_probe.c with the Makefile's command into $tmp/$1.o; the remaining arguments are the make flags.
command -v clang >/dev/null 2>&1 || die O3 "no clang"
command -v "$nm" >/dev/null 2>&1 || die O3 "no $nm"
probe_obj() {
    local out=$1 line t skip=0 a args=()
    shift
    mkq "$@" build/dbg_cfg.h >/dev/null 2>&1 || return 1
    line=$(mkq -n -B "$@" build/ui_mtp_probe.o 2>/dev/null | grep -E '^[^ ]*clang[^ ]* .*src/ui_mtp_probe\.c' | head -n 1)
    [ -n "$line" ] || return 1
    eval "a=($line)"
    for t in "${a[@]}"; do
        if [ "$skip" = 1 ]; then skip=0; continue; fi
        case $t in
            -MMD|-MP) ;;
            -MF|-MQ|-o) skip=1 ;;
            *) args+=("$t") ;;
        esac
    done
    (cd "$ob" && "${args[@]}" -o "$tmp/$out.o") >"$tmp/$out.log" 2>&1
}
defs() { "$nm" --defined-only "$tmp/$1.o" 2>/dev/null | awk '$3 == "ui_mtp_smc_peek" || $3 == "ui_mtp_smc_claim" { print $3 }' | sort | tr '\n' ' '; }

probe_obj smc SMC_INIT_PROBE=1 || die O3 "SMC_INIT_PROBE=1 ui_mtp_probe.o does not compile: $(tail -n 3 "$tmp/smc.log" 2>/dev/null | tr '\n' ' ')"
probe_obj def || die O3 "default ui_mtp_probe.o does not compile: $(tail -n 3 "$tmp/def.log" 2>/dev/null | tr '\n' ' ')"
grep -q SMC_INIT_PROBE "$ob/build/dbg_cfg.h" && die O3 "default build/dbg_cfg.h still names SMC_INIT_PROBE"
"$nm" "$tmp/def.o" >/dev/null 2>&1 || die O3 "$nm cannot read the default object"
d=$(defs def)
[ -z "$d" ] || die O3 "the default ui_mtp_probe.o defines: $d"
s=$(defs smc)
[ "$s" = "ui_mtp_smc_claim ui_mtp_smc_peek " ] || die O3 "the SMC_INIT_PROBE=1 ui_mtp_probe.o defines '$s', want ui_mtp_smc_claim and ui_mtp_smc_peek"

echo "check_smc_session: PASS"
