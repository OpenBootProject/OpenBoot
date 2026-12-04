#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The vANS mediator's guest-path entry points must be quiet (the pattern of check_mtp_quiet.sh step 3).
#  1. Reachability: src/el2_nvme_med.c is compiled once more into a scratch object with the Makefile's own command (NVME_MED=1, plus
#     -ffunction-sections); the relocations are walked from el2_nvme_med_handle_dabort, el2_nvme_med_exit_poll, el2_nvme_med_wfi_poll, el2_nvme_med_exit_begin, el2_nvme_med_serr and
#     el2_nvme_med_tick through every section they reference. The external symbols reached must all be on the allow-list below and none may be
#     a print symbol, nvme_init, nvme_read, nvme_identify_ns, nvme_shutdown, heapblock_alloc, malloc or memalign.
#  2. The pure objects (build/nvme_med.o, nvme_med_io.o) reference only memcpy, memset, memcmp, dbg_crc32, the pure nvme_tagpool_* free list (nvme_tcb.c) and their own med_/nvme_med_ symbols.
#  3. The hardware calls the mediator makes through its ops table (nvme_hw_submit, nvme_hw_reap, nvme_hw_rtkit_drain) are quiet by their source:
#     every printf of nvme.c's hw section is written `if (!nvme_hw_quiet) printf(`, the rtkit_printf macro tests rtk->quiet and rtkit.c's receive
#     path (rtkit_crashed .. rtkit_recv) prints only through it, and el2_nvme_med_prepare calls nvme_hw_set_quiet(true).
#  4. wfi: none of the objects of the guest path (el2_nvme_med.o, nvme_med.o, nvme_med_io.o, nvme.o, rtkit.o) holds a wfi instruction (the
#     waits there are wfe spin locks and the poll loops; _deep_wfi_helper is in another object and is not called from them).
#  4b. The same walk at object level: the objects defining the external symbols the entries reach (build/*.o) hold no wfi; source pins of the
#     glue (PSCI hook, guest_wfi busy branch, busy hint, system_off guards) in glue_check.
#  5. Self-test: a planted printf and a planted wfi in a scratch object of the four entry points, and a planted ungated printf in a scratch copy
#     of the nvme.c section, must each fail.
# Final line: `check_nvme_quiet: PASS`, or a message and exit 1; `SKIP <tool>` without clang/llvm tools (FAIL with NVME_GATE=1).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
bld=$root/openboot/build
nm=${LLVM_NM:-llvm-nm}
objdump=${LLVM_OBJDUMP:-llvm-objdump}
entries='el2_nvme_med_handle_dabort el2_nvme_med_exit_poll el2_nvme_med_wfi_poll el2_nvme_med_tick el2_nvme_med_exit_begin el2_nvme_med_serr'
deny='printf|debug_printf|puts|putchar|iodev_console_write|lifeline_log_write|nvme_init|nvme_read|nvme_identify_ns|nvme_shutdown|nvme_exec_command|heapblock_alloc|malloc|memalign'
allow='nvme_med_mmio_read|nvme_med_mmio_write|nvme_med_poll|nvme_med_busy|med_io_tick|nvme_med_dead|nvme_med_is_dead|nvme_med_serr|nvme_med_serr_late|nvme_med_stats|nvme_med_qcreate_line|nvme_hw_rtkit_drain|nvme_hw_crashed|nvme_hw_trace_get|nvme_serr_rec_build|nvme_hw_refused|nvme_s1_med_snap|el2_vgic_spi_line|el2_abort_ipa|el2_mmio_decode|el2_mmio_extend|el2_resume_elr|el2_guest_real_ans_touch|strncpy|memcpy|memset|memcmp'
pure_allow='memcpy|memset|memcmp|dbg_crc32|med_[a-z_0-9]+|wlog_[a-z_0-9]+|gpt_raw_index|nvme_med_[a-z_0-9]+|nvme_tagpool_(init|get|put|peek)'
for t in clang "$nm" "$objdump"; do
    command -v "$t" >/dev/null || { echo "check_nvme_quiet: SKIP $t"; [ "${NVME_GATE:-}" = 1 ] && exit 1; exit 0; }
done

# reach_walk OBJ ROOT-SECTIONS...: the external symbols reachable through relocations, sorted; 2 when a root is missing.
reach_walk() {
    local o=$1 t r; shift
    t=$("$objdump" -t "$o") || return 1
    r=$("$objdump" -r "$o") || return 1
    { sed 's/^/S /' <<<"$t"; sed 's/^/R /' <<<"$r"; } | awk -v roots="$*" '
        $1 == "S" && NF >= 4 { k = NF - 2; if ($(NF - 1) ~ /^\.(hidden|protected|internal)$/) k = NF - 3; sec[$NF] = $k; defd[$k] = 1 }
        $1 == "R" && $2 == "RELOCATION" { cur = $5; gsub(/[\[\]:]/, "", cur); known[cur] = 1; next }
        $1 == "R" && NF == 4 && $2 ~ /^[0-9a-f]+$/ { v = $4; sub(/[+-]0x[0-9a-f]+$/, "", v); rel[cur, ++nrel[cur]] = v }
        END {
            n = split(roots, rt, " ")
            for (j = 1; j <= n; j++) {
                if (!(rt[j] in known) && !(rt[j] in defd)) exit 2
                queue[++qn] = rt[j]; seen[rt[j]] = 1
            }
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
        }' | sort
    return "${PIPESTATUS[1]}"
}

# entries_check OBJ: reachability from the four entries against allow and deny; 1 on any violation or a missing root.
entries_check() {
    local o=$1 out s bad=0 roots=""
    for e in $entries; do roots+=".text.$e "; done
    out=$(reach_walk "$o" $roots) || { echo "quiet: cannot walk $(basename "$o") from the four entry points" >&2; return 1; }
    echo "check_nvme_quiet: the entry points reach $(tr '\n' ' ' <<<"$out" | sed 's/ $//; s/ /, /g')"
    for s in $out; do
        if grep -qxE "$deny" <<<"$s"; then echo "quiet: an entry point reaches $s" >&2; bad=1
        elif ! grep -qxE "$allow" <<<"$s"; then echo "quiet: an entry point reaches $s (not on the allow-list)" >&2; bad=1; fi
    done
    return $bad
}

# wfi_check OBJ...: no wfi instruction.
wfi_check() {
    local o d bad=0
    for o in "$@"; do
        [ -f "$o" ] || { echo "quiet: $(basename "$o") is missing" >&2; bad=1; continue; }
        d=$("$objdump" -d "$o") || { echo "quiet: $objdump failed on $o" >&2; bad=1; continue; }
        if grep -qE '[[:space:]]wfi[[:space:]]*$' <<<"$d"; then echo "quiet: $(basename "$o") holds a wfi" >&2; bad=1; fi
    done
    return $bad
}

# reach_wfi_check OBJ: the walk of step 4 at object level: every external symbol the entry points reach is looked up in build/*.o and the
# defining object must hold no wfi either (el2_vgic.o, asc.o, the lock helpers...). Object granularity, not section: a wfi anywhere in such
# an object fails, which is stricter than the brief's reachability and cannot miss a callee outside the five fixed objects.
reach_wfi_check() {
    local o=$1 roots="" e out s f bad=0 seen=" "
    local -a bobjs
    mapfile -t bobjs < <(ob_objs "$bld")
    printf '%s\n' "${bobjs[@]}" | ob_unique_basenames || return 1
    ob_scan_count check_nvme_quiet build-objs "${#bobjs[@]}"
    for e in $entries; do roots+=".text.$e "; done
    out=$(reach_walk "$o" $roots) || return 1
    for s in $out; do
        f=$("$nm" --defined-only -A "${bobjs[@]}" 2>/dev/null | awk -v s="$s" '$NF == s && $(NF - 1) ~ /^[TtWw]$/ { sub(/:.*/, "", $1); print $1; exit }')
        [ -n "$f" ] || continue
        case $seen in *" $f "*) continue ;; esac
        seen+="$f "
        wfi_check "$f" || bad=1
    done
    return $bad
}

# glue_check EL2_GUEST_C EL2_NVME_MED_C: source pins of the glue (a dropped hook, a spin with no exit path, a shutdown on a dead or busy ANS).
glue_check() {
    local g=$1 m=$2 bad=0 psci wfi
    psci=$(awk '/^static void guest_psci/ {on=1} on {print} on && /psci_dispatch\(/ {exit}' "$g")
    grep -q 'GUEST_RESET_SYSTEM_OFF' <<<"$psci" && grep -q 'GUEST_RESET_SYSTEM_RESET)' <<<"$psci" && grep -q 'el2_nvme_med_system_off()' <<<"$psci" ||
        { echo "quiet: guest_psci does not call el2_nvme_med_system_off for SYSTEM_OFF and SYSTEM_RESET before psci_dispatch" >&2; bad=1; }
    grep -q 'GUEST_RESET_SYSTEM_RESET2' <<<"$psci" && { echo "quiet: guest_psci calls system_off for RESET2, which psci_dispatch does not implement" >&2; bad=1; }
    wfi=$(awk '/el2_nvme_med_busy\(\)/ {on=1} on {print} on && /_deep_wfi_helper\(\)/ {exit}' "$g")
    grep -q 'el2_nvme_med_wfi_poll' <<<"$wfi" && grep -q 'else' <<<"$wfi" || { echo "quiet: guest_wfi: busy branch / _deep_wfi_helper fallback not found" >&2; bad=1; }
    grep -qE 'g_busy,[^;]*!g_crashed[^;]*!g_shut' "$m" || { echo "quiet: the busy hint does not drop for a crashed or shut ANS" >&2; bad=1; }
    grep -q 'g_crashed = true' "$m" || { echo "quiet: the tick does not latch a crash into the busy hint" >&2; bad=1; }
    awk '/^void el2_nvme_med_system_off/ {on=1} on && /nvme_shutdown\(\)/ {print prev; exit} {prev=$0}' "$m" | grep -q 'nvme_hw_crashed()' ||
        { echo "quiet: system_off calls nvme_shutdown without testing nvme_hw_crashed()" >&2; bad=1; }
    return $bad
}

# pure_check OBJ: undefined symbols against pure_allow.
pure_check() {
    local o=$1 out s bad=0
    [ -f "$o" ] || { echo "quiet: $(basename "$o") is missing" >&2; return 1; }
    out=$("$nm" --undefined-only "$o") || { echo "quiet: $nm failed on $o" >&2; return 1; }
    for s in $(awk '{print $2}' <<<"$out"); do
        grep -qxE "$pure_allow" <<<"$s" || { echo "quiet: $(basename "$o") references $s" >&2; bad=1; }
    done
    return $bad
}

# src_check NVME_C RTKIT_C: the source rules of step 3 on the two files.
src_check() {
    local nv=$1 rk=$2 bad=0 ln line a b
    a=$(grep -n 'static bool nvme_hw_down;' "$nv" | head -n 1 | cut -d: -f1)
    b=$(grep -n 'const struct nvme_med_hw \*nvme_hw_ops' "$nv" | head -n 1 | cut -d: -f1)
    [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] || { echo "quiet: nvme.c hw section not found" >&2; return 1; }
    while IFS=: read -r ln line; do
        grep -qE 'if \(!nvme_hw_quiet\)[[:space:]]*printf\(' <<<"$line" || { echo "quiet: nvme.c:$((a + ln - 1)): $line" >&2; bad=1; }
    done < <(sed -n "${a},${b}p" "$nv" | grep -nE '(^|[^_[:alnum:]])(debug_)?printf[[:space:]]*\(' || true)
    grep -qE 'if \(!rtk->quiet\)' "$rk" || { echo "quiet: the rtkit_printf macro does not test rtk->quiet" >&2; bad=1; }
    a=$(grep -n '^static void rtkit_crashed' "$rk" | head -n 1 | cut -d: -f1)
    b=$(grep -n '^bool rtkit_start_ep' "$rk" | head -n 1 | cut -d: -f1)
    [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] || { echo "quiet: rtkit.c receive path not found" >&2; return 1; }
    sed -n "${a},${b}p" "$rk" | awk -v a="$a" '
        { n = a + NR - 1 }
        /(^|[^_[:alnum:]])(debug_)?printf[[:space:]]*\(/ && !/rtkit_printf[[:space:]]*\(/ && prev !~ /!rtk->quiet/ { print "quiet: rtkit.c:" n ": " $0; bad = 1 }
        { prev = $0 }
        END { exit bad }' >&2 || bad=1
    return $bad
}

fail=0
[ -f "$root/openboot/Makefile" ] || { echo "check_nvme_quiet: no Makefile" >&2; exit 1; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
# the Makefile's own compile command for el2_nvme_med.c, plus -ffunction-sections
line=$(env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -B -C "$root/openboot" USE_CLANG=1 NVME_MED=1 build/el2_nvme_med.o 2>/dev/null |
    grep -E '^[^ ]*clang[^ ]* .*src/el2_nvme_med\.c' | head -n 1)
[ -n "$line" ] || { echo "check_nvme_quiet: no compile command for el2_nvme_med.c" >&2; exit 1; }
eval "a=($line)"; args=(); skip=0
for t in "${a[@]}"; do
    if [ "$skip" = 1 ]; then skip=0; continue; fi
    case $t in -MMD|-MP) ;; -MF|-MQ|-o) skip=1 ;; *) args+=("$t") ;; esac
done
(cd "$root/openboot" && "${args[@]}" -ffunction-sections -o "$tmp/med.o") >/dev/null 2>&1 || { echo "check_nvme_quiet: el2_nvme_med.c does not compile" >&2; exit 1; }

entries_check "$tmp/med.o" || fail=1
pure_check "$bld/nvme_med.o" || fail=1
pure_check "$bld/nvme_med_io.o" || fail=1
src_check "$root/openboot/src/nvme.c" "$root/openboot/src/rtkit.c" || fail=1
grep -q 'nvme_hw_set_quiet(true)' "$root/openboot/src/el2_nvme_med.c" || { echo "quiet: el2_nvme_med_prepare does not silence nvme.c and rtkit.c" >&2; fail=1; }
reach_wfi_check "$tmp/med.o" || fail=1
glue_check "$root/openboot/src/el2_guest.c" "$root/openboot/src/el2_nvme_med.c" || fail=1
wfi_check "$tmp/med.o" "$bld/nvme_med.o" "$bld/nvme_med_io.o" "$bld/nvme.o" "$bld/rtkit.o" "$bld/el2_vgic.o" || fail=1

# self-test
cc2() { clang --target=aarch64-linux-gnu -ffreestanding -O1 -ffunction-sections -c -o "$1.o" "$1.c" 2>/dev/null; }
cat > "$tmp/ok.c" <<'EOT'
int nvme_med_poll(void *, unsigned long);
void el2_nvme_med_handle_dabort(void) {}
void el2_nvme_med_exit_poll(void) { nvme_med_poll(0, 0); }
void el2_nvme_med_wfi_poll(void) {}
void el2_nvme_med_tick(void) {}
void el2_nvme_med_exit_begin(void) {}
void el2_nvme_med_serr(void) {}
EOT
sed 's/void el2_nvme_med_tick(void) {}/int printf(const char *, ...);\nvoid el2_nvme_med_tick(void) { printf("x"); }/' "$tmp/ok.c" > "$tmp/pp.c"
sed 's/void el2_nvme_med_tick(void) {}/void el2_nvme_med_tick(void) { __asm__ volatile("wfi"); }/' "$tmp/ok.c" > "$tmp/pw.c"
if cc2 "$tmp/ok" && cc2 "$tmp/pp" && cc2 "$tmp/pw"; then
    entries_check "$tmp/ok.o" >/dev/null 2>&1 || { echo "check_nvme_quiet: self-test: a clean scratch object was refused" >&2; fail=1; }
    entries_check "$tmp/pp.o" >/dev/null 2>&1 && { echo "check_nvme_quiet: self-test: a planted printf passed" >&2; fail=1; }
    wfi_check "$tmp/ok.o" >/dev/null 2>&1 || { echo "check_nvme_quiet: self-test: a clean scratch object has a wfi" >&2; fail=1; }
    wfi_check "$tmp/pw.o" >/dev/null 2>&1 && { echo "check_nvme_quiet: self-test: a planted wfi passed" >&2; fail=1; }
else
    echo "check_nvme_quiet: self-test objects did not compile" >&2; fail=1
fi
sed 's/if (!nvme_hw_quiet) printf("nvme: hw refused/printf("nvme: hw refused/' "$root/openboot/src/nvme.c" > "$tmp/nvme_bad.c"
src_check "$tmp/nvme_bad.c" "$root/openboot/src/rtkit.c" >/dev/null 2>&1 && { echo "check_nvme_quiet: self-test: a planted ungated nvme.c printf passed" >&2; fail=1; }
src_check "$root/openboot/src/nvme.c" "$root/openboot/src/rtkit.c" >/dev/null 2>&1 || { echo "check_nvme_quiet: self-test: the real sources were refused" >&2; fail=1; }

sed 's/ || guest_reset_classify(f->x\[0\]) == GUEST_RESET_SYSTEM_RESET//; s/GUEST_RESET_SYSTEM_OFF/GUEST_RESET_SYSTEM_RESET2/' "$root/openboot/src/el2_guest.c" > "$tmp/g_bad.c"
glue_check "$tmp/g_bad.c" "$root/openboot/src/el2_nvme_med.c" >/dev/null 2>&1 && { echo "check_nvme_quiet: self-test: a RESET2 hook passed" >&2; fail=1; }
sed 's/ && !g_shut, __ATOMIC/, __ATOMIC/' "$root/openboot/src/el2_nvme_med.c" > "$tmp/m_bad.c"
glue_check "$root/openboot/src/el2_guest.c" "$tmp/m_bad.c" >/dev/null 2>&1 && { echo "check_nvme_quiet: self-test: a busy hint without the shut term passed" >&2; fail=1; }
glue_check "$root/openboot/src/el2_guest.c" "$root/openboot/src/el2_nvme_med.c" || { echo "check_nvme_quiet: self-test: the real glue was refused" >&2; fail=1; }

if [ $fail = 0 ]; then echo "check_nvme_quiet: PASS (entry points quiet; planted printf, wfi and ungated print rejected)"; else echo "check_nvme_quiet: FAIL" >&2; exit 1; fi
