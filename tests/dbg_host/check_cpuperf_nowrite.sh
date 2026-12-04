#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# No p-state write and no SMC write path may exist in a default image (design D§5.4).
# Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver.
#  1. cpuperf_psc_hw.o of a SMC_INIT_PROBE=1 CPUPERF_GUARD=1 build neither defines nor references psc_hw_wr64 or write64.
#  1b. write64 is a static inline (no symbol), so rule 1 alone cannot see it: in cpuperf_psc_hw.c every `write64` token lies inside an
#      `#ifdef CPUPERF_PSC_WRITE` block.
#  2. Positive control: with CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=hosttest psc_hw_wr64 is defined and the object carries the banner string
#     `cpuperf: build PSC_WRITE=1 gate=hosttest`; the default object carries `cpuperf: build PSC_WRITE=0`.
#  3. Source grep over the cpuperf, SMC, CPPC and pure sensor-decoder (tsens_t6050, tsens_gts, ptd_decode) sources: no 440f8, no 40f8, no SMC_WRITE_KEY, no smc_write_u32, no `0x11` or `0x17` literal;
#     plan BU4-5: no literal of m1n1's SError cpm list seen from the cluster base (0x...48000, 0x...48008, 0x...44008-0x...440b8) and no PMGR
#     cluster power word 0x280620000-0x28062000b (design 24.2 G5).
#  4. smc_op_allowed in smc_proto.c names exactly the literals 0x10, 0x12, 0x13 (as macros SMC_OP_*; the macros carry those values).
#  5. Flag refusals (exact Makefile error texts), including SMC_INIT_PROBE=1 accepted again (BS-6) and the SMC_SESSION_OWN=1 image goals refused, and the default build/dbg_cfg.h carries none of the cpuperf switches.
#     CPUPERF_TSENS (plan BU4-3): needs CPUPERF_GUARD=1, reaches dbg_cfg.h with it, links tsens_gts.o only with it.
#     CPUPERF_HOST (B8-TICK): svc or tick only, INPUT_SVC=tick CPUPERF_HOST=svc refused, tick (or INPUT_SVC=tick) reaches dbg_cfg.h only with CPUPERF_GUARD=1.
#     SMC_SESSION_OWN=1 (the cpuperf session's own recipe, design.md section 21.2 SS-2) needs SMC_INIT_PROBE=1 and is refused for every
#     goal that is not a single object or build/dbg_cfg.h, a dry run included (U-B25); the default build/dbg_cfg.h has no SMC_SESSION_OWN.
#  1c. Every other file of the rule-3 list (tsens_t6050.[ch], tsens_gts.[ch] (plan BU4-2) and ptd_decode.[ch] included, final-review-2 L-4) holds no store token at all (utils.h helpers, volatile, asm).
#  7. CPUPERF_FANS (the EL2 fan controller, the only SMC writer): refused without the guard, objects empty in a default build, FAN_OP_WRITE only in fanctl.[ch], smc_eng_allow_op only used by fanctl.c
#     (plus the engine's own definition), and the keys fanctl.c can write are exactly F0md F1md F0Tg F1Tg (key_of builds only the F<n>md and F<n>Tg suffixes for a write).
#  8. CPUPERF_SMC_POKE (the read-only `cpuperf smc read` diagnostic): refused without the guard, objects empty in a default build, and smcpoke.[ch] / smcpoke_hw.c hold no write path at all:
#     no write opcode (0x11, WRITE_KEY, a *_OP_WRITE macro), no smc_eng_allow_op, no store token, no window store. The zETM/SMB feed (CPUPERF_SMC_FEED_*) was disproved and is refused by the Makefile.
#  9. SMC_RESTART (the platform restart, maintainer approval 2026-11-18: PMU boot_stage := 0, SMC MBSE := rest then phra, watchdog fallback): refused without the guard and for a value other
#     than 0 or 1, off by default and with SMC_RESTART=0 (nothing in dbg_cfg.h, no object linked), on by default with CPUPERF_FANS=1, the objects define platform_restart and
#     platform_restart_hosted only when on. The write opcode is spelled only in smc_restart_core.[ch] and fanctl.[ch], smc_eng_allow_op is opted in only by smc_restart_core.c (rule 7's list), the
#     only key is MBSE and the only values are rest and phra (SMC_RESTART_KEY_* / SMC_RESTART_VAL_* are exactly those three names and smc_restart_run's two writes are exactly those lines), and the one
#     PMU byte is boot_stage (PMU_BS_REG_OFF is used once, in pmu_errcount.c's clear function, which no file other than smc_restart.c calls).
#  10. SMC_TELEM: see the block at rule 8's end (no write path in smc_telem.[ch] / el2_smctelem.[ch]; the glue's object is empty in a default build).
#  6. Self-test: rules 3, 1b and 1c must fail on each planted fixture on its own.
# Final line: `check_cpuperf_nowrite: PASS` or `check_cpuperf_nowrite: FAIL <rule> <reason>`.
# Usage: check_cpuperf_nowrite.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
ob=$root/openboot
nm=${LLVM_NM:-llvm-nm}
src=$ob/src
# every C and header file of openboot/src and of its soc/<soc>/ directories; F NAME is the path of the one file of that name
mapfile -t allsrc < <(ob_files "$src" '*.c' '*.h')
printf '%s\n' "${allsrc[@]}" | ob_unique_basenames || { echo "check_cpuperf_nowrite: FAIL 1c a file name occurs twice in the scanned set"; exit 1; }
F() { printf '%s\n' "${allsrc[@]}" | ob_find_base "$1"; }
cfgh=$ob/build/dbg_cfg.h

# SMC_INIT_PROBE=1 is accepted again for images (BS-6: the SMC session replaces the RTKit bring-up); the object compiles and dbg_cfg.h
# writes below never link an image. SMC_SESSION_OWN=1 image goals stay refused (rule 5).
mk() { make -s --no-print-directory -C "$ob" USE_CLANG=1 "$@"; }
restore() { rm -f "$ob/build/cpuperf_psc_hw.o" "$ob/build/cpuperf_psc.o"; mk build/dbg_cfg.h >/dev/null 2>&1; }
trap restore EXIT
die() { echo "check_cpuperf_nowrite: FAIL $1 $2"; exit 1; }

# rule 3 over a list of files; prints the offending lines and returns 1 on any hit.
rule3() {
    local bad=1
    [ "$#" -gt 0 ] || { echo "rule 3: no files" >&2; return 1; }
    if grep -niE '440f8|40f8|SMC_WRITE_KEY|smc_write_u32|\b0x0*(11|17)[ul]*\b' "$@" >&2; then bad=0; fi
    # plan BU4-5 (design 24.2 G5, ruling R4-1): m1n1's SError cpm offsets seen from the cluster base (cpm-impl-reg 0x21Xe40000 + 0x8000,
    # + 0x8008, + 0x4008 + 0x10*n = base + 0x48000, 0x48008, 0x44008..0x440b8; M1N1 src/hv/hv_cpu_power.c:17-30, :115-126) and the PMGR
    # cluster power words 0x280620000..0x28062000b (ApplePMGR enableCluster, design 24.1 Y2), with their 0x prefix (cpuperf_t6050.c
    # holds the decimal kHz 3648000). 0x280650054 (PMGR_VOLMAN_STATUS) is a read-only witness and is not banned here (verdict r4).
    if grep -niE '0x[0-9a-f]*(4800[08]|440[0-9a-b]8)[ul]*\b|0x0*2?8062000[0-9a-f][ul]*\b' "$@" >&2; then bad=0; fi
    [ "$bad" = 1 ]
}

# Store tokens: every store helper of utils.h (write/set/clear/mask/writeread x 8/16/32/64, write64_lo_hi), a volatile access, inline asm.
STORE_RE='(^|[^A-Za-z0-9_])((write|set|clear|mask|writeread)(8|16|32|64)|write64_lo_hi|volatile|__asm__|asm)([^A-Za-z0-9_]|$)'

# rule 1b over one file: every store token lies inside an #ifdef CPUPERF_PSC_WRITE ... #endif (flat nesting count).
rule1b() {
    awk -v re="$STORE_RE" '
        /^[ \t]*#[ \t]*ifdef[ \t]+CPUPERF_PSC_WRITE([ \t]|$)/ { if (depth == 0) { depth = 1; next } }
        /^[ \t]*#[ \t]*if/ { if (depth > 0) depth++ ; next }
        /^[ \t]*#[ \t]*(else|elif)/ { if (depth == 1) depth = 0; next }
        /^[ \t]*#[ \t]*endif/ { if (depth > 0) depth--; next }
        $0 ~ re { if (depth == 0) { printf "%s:%d: store token outside #ifdef CPUPERF_PSC_WRITE: %s\n", FILENAME, FNR, $0; bad = 1 } }
        END { exit bad }' "$1" >&2
}

# rule 1c over files: no store token at all (only cpuperf_psc_hw.c may store); returns 1 on any hit.
rule1c() {
    [ "$#" -gt 0 ] || { echo "rule 1c: no files" >&2; return 1; }
    if grep -nE "$STORE_RE" "$@" >&2; then return 1; fi
    return 0
}

mapfile -t files < <(ob_files "$src" 'cpuperf_*.[ch]' 'smc_proto.[ch]' 'smc_engine.[ch]' 'smc_value.[ch]' 'smc_probe.[ch]' \
    'smc_xport_mbox.[ch]' 'smc_session.[ch]' 'cppc_*.[ch]' 'tsens_t6050.[ch]' 'tsens_gts.[ch]' 'ptd_decode.[ch]')
ob_scan_count check_cpuperf_nowrite rule3-files "${#files[@]}"

# The list names the pure sensor decoders too (final-review-2 L-4); a missing file is not skipped for them, it fails. The same holds for every other
# file the rules below name.
printf '%s\n' "${allsrc[@]}" | ob_must_exist check_cpuperf_nowrite cpuperf_t6050.c cpuperf_t6050.h tsens_t6050.c tsens_t6050.h tsens_gts.c tsens_gts.h ptd_decode.c ptd_decode.h \
    cpuperf_psc_hw.c smc_proto.c smc_proto.h smc_engine.c smc_engine.h smc_value.c smc_value.h smc_probe.c smc_probe.h smc_xport_mbox.c smc_xport_mbox.h \
    smc_session.c smc_session.h el2_smctelem.c el2_smctelem.h fanctl.c pmu_errcount.c smc_restart.c smc_restart_core.c smc_telem.c smc_telem.h \
    smcpoke.c smcpoke.h smcpoke_hw.c || die 1c "a named source file is missing from the scanned set"
for f in tsens_t6050.c tsens_t6050.h tsens_gts.c tsens_gts.h ptd_decode.c ptd_decode.h; do
    case " ${files[*]} " in *" $(F "$f") "*) ;; *) die 1c "$f is not in the rule 3 / 1c file list" ;; esac
done

# ---- rule 6 first: the self-test of the greps, so a broken grep cannot pass the rest
rule3 "$here/cpuperf_nowrite_bad/planted.c" 2>/dev/null && die 6 "rule 3 accepted the planted 0x210e440f8"
rule1b "$here/cpuperf_nowrite_bad/planted_write64.c" 2>/dev/null && die 6 "rule 1b accepted a planted unguarded write64"
for f in planted_mask64 planted_volatile planted_gate_x; do
    rule1b "$here/cpuperf_nowrite_bad/$f.c" 2>/dev/null && die 6 "rule 1b accepted the planted $f.c"
done
rule1c "$here/cpuperf_nowrite_bad/planted_nonhw.c" 2>/dev/null && die 6 "rule 1c accepted a planted write64 in a non-hw file"
for f in planted_lit_11u planted_lit_0X17 planted_lit_011 planted_lit_440F8 planted_lit_48008 planted_lit_44038 planted_lit_clst; do
    rule3 "$here/cpuperf_nowrite_bad/$f.c" 2>/dev/null && die 6 "rule 3 accepted the planted $f.c"
done

# ---- rule 1
[ -f "$(F cpuperf_psc_hw.c)" ] || die 1 "openboot/src/cpuperf_psc_hw.c is missing"
rm -f "$ob/build/cpuperf_psc_hw.o" "$ob/build/cpuperf_psc.o"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 build/cpuperf_psc_hw.o build/cpuperf_psc.o >/dev/null 2>&1 || die 1 "default-flag object build failed"
syms=$("$nm" --just-symbol-name "$ob/build/cpuperf_psc_hw.o") || die 1 "llvm-nm failed"
if grep -xE 'psc_hw_wr64|write64' <<<"$syms"; then die 1 "psc_hw_wr64 or write64 in the default cpuperf_psc_hw.o"; fi
strs_default=$(strings -a "$ob/build/cpuperf_psc_hw.o")
grep -qF 'cpuperf: build PSC_WRITE=0' <<<"$strs_default" || die 2 "default banner string missing"
if grep -qF 'PSC_WRITE=1' <<<"$strs_default"; then die 2 "default object carries a PSC_WRITE=1 banner"; fi

# ---- rule 1b
rule1b "$(F cpuperf_psc_hw.c)" || die 1b "store token outside the PSC_WRITE block"
nonhw=()
for f in "${files[@]}"; do [ "$f" = "$(F cpuperf_psc_hw.c)" ] || nonhw+=("$f"); done
rule1c "${nonhw[@]}" || die 1b "store token in a cpuperf/SMC/CPPC file other than cpuperf_psc_hw.c (lines above)"

# ---- rule 2
rm -f "$ob/build/cpuperf_psc_hw.o"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=hosttest build/cpuperf_psc_hw.o >/dev/null 2>&1 || die 2 "write-flag object build failed"
syms=$("$nm" --just-symbol-name "$ob/build/cpuperf_psc_hw.o") || die 2 "llvm-nm failed"
grep -qx 'psc_hw_wr64' <<<"$syms" || die 2 "positive control: psc_hw_wr64 not defined with CPUPERF_PSC_WRITE=1"
strings -a "$ob/build/cpuperf_psc_hw.o" | grep -qF 'cpuperf: build PSC_WRITE=1 gate=hosttest' || die 2 "positive control: write banner missing"

# ---- rule 3
rule3 "${files[@]}" || die 3 "forbidden literal in the cpuperf/SMC sources (lines above)"

# ---- rule 4
body=$(awk '/^bool smc_op_allowed\(/ {on = 1} on {print} on && /^}/ {exit}' "$(F smc_proto.c)")
[ -n "$body" ] || die 4 "smc_op_allowed not found in smc_proto.c"
grep -qE 'SMC_OP_READ_KEY' <<<"$body" && grep -qE 'SMC_OP_GET_KEY_BY_INDEX' <<<"$body" && grep -qE 'SMC_OP_GET_KEY_INFO' <<<"$body" || die 4 "smc_op_allowed misses a read opcode"
if grep -E '0x[0-9a-fA-F]+|[^A-Z_]SMC_OP_(WRITE|RW|INIT)' <<<"$body" >&2; then die 4 "literal or non-read opcode in smc_op_allowed"; fi
other=$(grep -oE 'SMC_OP_[A-Z_]+' <<<"$body" | sort -u | tr '\n' ' ')
[ "$other" = "SMC_OP_GET_KEY_BY_INDEX SMC_OP_GET_KEY_INFO SMC_OP_READ_KEY " ] || die 4 "smc_op_allowed names: $other"
d=$(grep -E '^#define SMC_OP_(READ_KEY|GET_KEY_BY_INDEX|GET_KEY_INFO)[[:space:]]' "$(F smc_proto.h)" | awk '{print $3}' | tr '\n' ' ')
[ "$d" = "0x10 0x12 0x13 " ] || die 4 "SMC_OP_* values are '$d', not 0x10 0x12 0x13"

# ---- rule 5
refuse() { # <expected text> <make flags...>
    local want=$1 out; shift
    out=$(mk "$@" build/dbg_cfg.h 2>&1) && die 5 "no refusal for: $*"
    grep -qF "$want" <<<"$out" || die 5 "refusal for '$*' lacks '$want' (got: $out)"
}
# SMC_INIT_PROBE=1 is accepted (with and without the flags that need it) for build/dbg_cfg.h; the FR-S12 refusal and its override are gone
# (BS-6). The image goals are only listed with make -n, never built.
for flags in "SMC_INIT_PROBE=1" "SMC_INIT_PROBE=1 SMC_KEY_PROBE=1" "SMC_INIT_PROBE=1 CPUPERF_GUARD=1" "SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 CPUPERF_GUARD=1"; do
    out=$(mk $flags build/dbg_cfg.h 2>&1) || die 5 "SMC session image flags refused for: $flags ($out)"
    grep -q '^#define SMC_INIT_PROBE$' "$cfgh" || die 5 "$flags did not reach dbg_cfg.h"
done
if /usr/bin/grep -n 'R-U1\|R-U2\|SMC_INIT_PROBE_COMPILE_ONLY' "$ob/Makefile" >&2; then die 5 "the FR-S12 refusal or its override is still in the Makefile"; fi
for flags in "SMC_INIT_PROBE=1" "SMC_INIT_PROBE=1 SMC_KEY_PROBE=1" "SMC_INIT_PROBE=1 CPUPERF_GUARD=1"; do
    plan=$(make -n --no-print-directory -C "$ob" USE_CLANG=1 $flags build/openboot.bin 2>&1) || die 5 "dry run of the image refused for: $flags"
    grep -qE 'smc_session' <<<"$plan" || die 5 "$flags image does not list smc_session"
    grep -qE 'smc_xport_mbox' <<<"$plan" || die 5 "$flags image does not list smc_xport_mbox"
    grep -qE 'smc_xport_rtkit' <<<"$plan" && die 5 "$flags image lists smc_xport_rtkit"
done
out=$(make -q --no-print-directory -C "$ob" USE_CLANG=1 CPUPERF_GUARD=1 build/dbg_cfg.h 2>&1) && die 5 "CPUPERF_GUARD=1 alone not refused"
grep -qF 'CPUPERF_GUARD=1 needs SMC_INIT_PROBE=1' <<<"$out" || die 5 "CPUPERF_GUARD=1 alone: wrong refusal ($out)"
refuse 'SMC_KEY_PROBE=1 needs SMC_INIT_PROBE=1' SMC_KEY_PROBE=1
refuse 'CPUPERF_GUARD=1 needs SMC_INIT_PROBE=1' CPUPERF_GUARD=1
refuse 'SMC_PROBE_UI=1 needs SMC_KEY_PROBE=1' SMC_INIT_PROBE=1 SMC_PROBE_UI=1
mk SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 build/dbg_cfg.h >/dev/null 2>&1 || die 5 "SMC_PROBE_UI=1 with SMC_KEY_PROBE=1 refused"
grep -q '^#define SMC_PROBE_UI$' "$cfgh" || die 5 "SMC_PROBE_UI=1 did not reach dbg_cfg.h"
refuse 'CPUPERF_PSC_WRITE=1 needs CPUPERF_GUARD=1' SMC_INIT_PROBE=1 CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=hosttest
refuse 'CPUPERF_PSC_WRITE=1 needs CPUPERF_PSC_GATE=<gate name>' SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_PSC_WRITE=1
refuse 'CPUPERF_LAUNCH=1 needs CPUPERF_PSC_WRITE=1' SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_LAUNCH=1
refuse 'CPUPERF_TSENS=1 needs CPUPERF_GUARD=1' SMC_INIT_PROBE=1 CPUPERF_TSENS=1
refuse 'CPUPERF_TSENS=1 needs CPUPERF_GUARD=1' CPUPERF_TSENS=1
# CPUPERF_RAISE (the `cpuperf raise` / `cpuperf bias` commands): needs the guard, G-TS and the probe-stage tick; it IS a PSC_WRITE image (gate defaults to cpu-raise)
refuse 'CPUPERF_RAISE=1 needs CPUPERF_GUARD=1' SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 CPUPERF_RAISE=1
refuse 'CPUPERF_RAISE=1 needs CPUPERF_TSENS=1' SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 CPUPERF_GUARD=1 CPUPERF_RAISE=1
refuse 'CPUPERF_RAISE=1 needs SMC_PROBE_UI=1' SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_RAISE=1
refuse 'CPUPERF_GTS_AUTO=1 needs CPUPERF_TSENS=1' SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_GTS_AUTO=1
refuse 'SMC_PROBE_UI_AUTO=1 needs SMC_PROBE_UI=1' SMC_INIT_PROBE=1 SMC_PROBE_UI_AUTO=1
refuse 'CPUPERF_LAUNCH=2 waits for U-B13 and U-B14 (design.md section 13 A3-A4)' SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=hosttest CPUPERF_LAUNCH=2
refuse 'CPUPERF_LAUNCH must be 0, 1 or 2' CPUPERF_LAUNCH=3
refuse 'CPUPERF_PSC_GATE must be one word without quotes' SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_PSC_WRITE=1 'CPUPERF_PSC_GATE=a b'
# CPUPERF_HOST (design.md 26.6, B8-TICK): svc or tick; INPUT_SVC=tick has no service core for the svc host
refuse 'CPUPERF_HOST must be svc or tick' CPUPERF_HOST=core
refuse 'CPUPERF_HOST=svc needs a service core (INPUT_SVC=tick has none)' INPUT_SVC=tick CPUPERF_HOST=svc
# each accepted flag reaches build/dbg_cfg.h, and the allowed write combination carries the gate id
mk HWPROBE=1 build/dbg_cfg.h >/dev/null 2>&1 || die 5 "HWPROBE=1 refused"
grep -q '^#define HWPROBE$' "$cfgh" || die 5 "HWPROBE=1 did not reach dbg_cfg.h"
mk SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 CPUPERF_GUARD=1 CPUPERF_EXT=1 build/dbg_cfg.h >/dev/null 2>&1 || die 5 "probe/guard/ext combination refused"
for k in SMC_INIT_PROBE SMC_KEY_PROBE CPUPERF_GUARD CPUPERF_EXT; do
    grep -q "^#define $k\$" "$cfgh" || die 5 "$k=1 did not reach dbg_cfg.h"
done
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=hosttest CPUPERF_LAUNCH=1 build/dbg_cfg.h >/dev/null 2>&1 || die 5 "write+launch combination refused"
grep -q '^#define CPUPERF_PSC_WRITE$' "$cfgh" || die 5 "CPUPERF_PSC_WRITE did not reach dbg_cfg.h"
grep -q '^#define CPUPERF_PSC_GATE_ID "hosttest"$' "$cfgh" || die 5 "CPUPERF_PSC_GATE_ID missing"
grep -q '^#define CPUPERF_LAUNCH 1u$' "$cfgh" || die 5 "CPUPERF_LAUNCH=1u missing"
grep -q 'CPUPERF_TICK_HOST' "$cfgh" && die 5 "the svc host (CPUPERF_HOST default) put CPUPERF_TICK_HOST into dbg_cfg.h"
grep -q 'CPUPERF_TSENS' "$cfgh" && die 5 "CPUPERF_TSENS reached dbg_cfg.h without CPUPERF_TSENS=1"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 build/dbg_cfg.h >/dev/null 2>&1 || die 5 "CPUPERF_TSENS=1 with the guard refused"
grep -q '^#define CPUPERF_TSENS$' "$cfgh" || die 5 "CPUPERF_TSENS=1 did not reach dbg_cfg.h"
mk SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_RAISE=1 build/dbg_cfg.h >/dev/null 2>&1 || die 5 "CPUPERF_RAISE=1 refused"
for k in CPUPERF_RAISE CPUPERF_PSC_WRITE CPUPERF_TSENS SMC_PROBE_UI; do
    grep -q "^#define $k\$" "$cfgh" || die 5 "CPUPERF_RAISE=1 did not put $k into dbg_cfg.h"
done
grep -q '^#define CPUPERF_PSC_GATE_ID "cpu-raise"$' "$cfgh" || die 5 "CPUPERF_RAISE=1: the gate id did not default to cpu-raise"
grep -qE 'CPUPERF_GTS_AUTO|SMC_PROBE_UI_AUTO' "$cfgh" && die 5 "CPUPERF_RAISE=1 turned on an automatic start (CPUPERF_GTS_AUTO or SMC_PROBE_UI_AUTO)"
mk SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_GTS_AUTO=1 SMC_PROBE_UI_AUTO=1 build/dbg_cfg.h >/dev/null 2>&1 || die 5 "the AUTO switches refused"
grep -q '^#define CPUPERF_GTS_AUTO$' "$cfgh" && grep -q '^#define SMC_PROBE_UI_AUTO$' "$cfgh" || die 5 "the AUTO switches did not reach dbg_cfg.h"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_HOST=tick build/dbg_cfg.h >/dev/null 2>&1 || die 5 "CPUPERF_HOST=tick refused"
grep -q '^#define CPUPERF_TICK_HOST$' "$cfgh" || die 5 "CPUPERF_HOST=tick did not reach dbg_cfg.h"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 INPUT_SVC=tick build/dbg_cfg.h >/dev/null 2>&1 || die 5 "INPUT_SVC=tick with the guard refused"
grep -q '^#define CPUPERF_TICK_HOST$' "$cfgh" || die 5 "INPUT_SVC=tick did not select the tick host"
mk CPUPERF_HOST=tick build/dbg_cfg.h >/dev/null 2>&1 || die 5 "CPUPERF_HOST=tick without the guard refused"
grep -q 'CPUPERF_TICK_HOST' "$cfgh" && die 5 "CPUPERF_HOST=tick without CPUPERF_GUARD=1 reached dbg_cfg.h"
# SMC_SESSION_OWN=1 (design.md section 21.2 SS-2, U-B25): needs SMC_INIT_PROBE=1; reaches dbg_cfg.h for object compiles; refused for
# every image goal, also in a dry run (make -n, which lists without building).
refuse 'SMC_SESSION_OWN=1 needs SMC_INIT_PROBE=1' SMC_SESSION_OWN=1
own_img='SMC_SESSION_OWN=1 has no hardware entry yet (design.md section 21, U-B25)'
for goal in build/openboot.bin build/openboot-raw.elf build/openboot.o build/openboot-raw.o all ""; do
    out=$(make -n --no-print-directory -C "$ob" USE_CLANG=1 SMC_INIT_PROBE=1 SMC_SESSION_OWN=1 $goal 2>&1) && die 5 "SMC_SESSION_OWN=1 accepted for the goal '$goal'"
    grep -qF "$own_img" <<<"$out" || die 5 "SMC_SESSION_OWN=1 goal '$goal': wrong refusal ($out)"
done
mk SMC_INIT_PROBE=1 SMC_SESSION_OWN=1 build/dbg_cfg.h >/dev/null 2>&1 || die 5 "SMC_SESSION_OWN=1 refused for build/dbg_cfg.h"
grep -q '^#define SMC_SESSION_OWN$' "$cfgh" || die 5 "SMC_SESSION_OWN=1 did not reach dbg_cfg.h"
# CPUPERF_FANS (the EL2 fan controller, openboot/src/fanctl.c): the one SMC write in an image. Needs CPUPERF_GUARD=1; reaches dbg_cfg.h only with
# it; its objects are empty in a default build; the write opcode is spelled only in fanctl.[ch] and only fanctl.c opts it into the engine
# (smc_eng_allow_op), while smc_op_allowed keeps naming the three reads (rule 4).
refuse 'CPUPERF_FANS=1 needs CPUPERF_GUARD=1' CPUPERF_FANS=1
refuse 'CPUPERF_FANS=1 needs CPUPERF_GUARD=1' SMC_INIT_PROBE=1 CPUPERF_FANS=1
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 build/dbg_cfg.h >/dev/null 2>&1 || die 7 "CPUPERF_FANS=1 with the guard refused"
grep -q '^#define CPUPERF_FANS$' "$cfgh" || die 7 "CPUPERF_FANS=1 did not reach dbg_cfg.h"
rm -f "$ob/build/fanctl.o" "$ob/build/fanctl_hw.o"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 build/fanctl.o build/fanctl_hw.o >/dev/null 2>&1 || die 7 "fanctl objects of a CPUPERF_FANS=1 build failed"
"$nm" --just-symbol-name "$ob/build/fanctl.o" | grep -qx 'fanctl_poll' || die 7 "positive control: fanctl_poll not defined with CPUPERF_FANS=1"
"$nm" --just-symbol-name "$ob/build/fanctl_hw.o" | grep -qx 'fanctl_hw_put' || die 7 "positive control: fanctl_hw_put not defined with CPUPERF_FANS=1"
# the host really calls the controller: cpuperf_svc.o of a CPUPERF_FANS=1 build references fanctl_poll (it once did not: the macro was invisible there)
rm -f "$ob/build/cpuperf_svc.o"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 build/cpuperf_svc.o >/dev/null 2>&1 || die 7 "cpuperf_svc.o of a CPUPERF_FANS=1 build failed"
"$nm" "$ob/build/cpuperf_svc.o" | grep -qE ' U fanctl_poll$' || die 7 "cpuperf_svc.o of a CPUPERF_FANS=1 build never calls fanctl_poll"
rm -f "$ob/build/cpuperf_svc.o"
mk build/dbg_cfg.h >/dev/null 2>&1; rm -f "$ob/build/fanctl.o" "$ob/build/fanctl_hw.o"
mk build/fanctl.o build/fanctl_hw.o >/dev/null 2>&1 || die 7 "fanctl objects of a default build failed"
if "$nm" --just-symbol-name "$ob/build/fanctl.o" "$ob/build/fanctl_hw.o" | grep -vE ':$|^$' | grep -q .; then die 7 "a default fanctl object defines a symbol"; fi
rm -f "$ob/build/fanctl.o" "$ob/build/fanctl_hw.o"
fan_op=$(grep -rlE 'FAN_OP_WRITE' "$src" | xargs -n1 basename | sort | tr '\n' ' ')
[ "$fan_op" = "fanctl.c fanctl.h " ] || die 7 "FAN_OP_WRITE is named outside fanctl.[ch]: $fan_op"
fan_allow=$(grep -rlE 'smc_eng_allow_op' "$src" | xargs -n1 basename | sort | tr '\n' ' ')
# the N1 module's power write (gP13 WRITE_KEY 0x00800001, apcie_smc_gp13.c) opts the same opcode in: the WLAN_UP probe and the WLAN_BOOT launch
# and the platform restart's one write, MBSE rest/phra (smc_restart_core.c, rule 9)
[ "$fan_allow" = "fanctl.c smc_engine.c smc_engine.h smc_restart_core.c wlan_boot.c wlan_up.c " ] || die 7 "smc_eng_allow_op is used outside fanctl.c, smc_restart_core.c, wlan_boot.c, wlan_up.c (and the engine itself): $fan_allow"
# the keys fanctl.c writes: key_of() spells the F<n> prefix and the suffix table; a write op (OP_WR_MD, OP_WR_TG) maps to the md / Tg suffixes only
wsuf=$(awk '/^static u32 key_of\(/ {on = 1} on {print} on && /^}/ {exit}' "$(F fanctl.c)" | grep -oE "\{'[A-Za-z]', '[A-Za-z]'\}" | tr -d "{}' ," | tr '\n' ' ')
[ "$wsuf" = "Mn Mx Ac Tg md Tg md " ] || die 7 "fanctl.c key_of suffix table is '$wsuf', not Mn Mx Ac Tg md Tg md"
fan_wr=$(grep -nE 'OP_WR_[A-Z]+' "$(F fanctl.c)" | grep -oE 'OP_WR_[A-Z]+' | sort -u | tr '\n' ' ')
[ "$fan_wr" = "OP_WR_MD OP_WR_TG " ] || die 7 "fanctl.c names write ops other than OP_WR_MD and OP_WR_TG: $fan_wr"
if grep -nE 'smc_fourcc\(|"F[0-9][A-Za-z]{2}"' "$(F fanctl.c)" | grep -vE 'key_of|const char k\[4\]|smc_fourcc\(k\)' >&2; then die 7 "fanctl.c spells a key outside key_of"; fi
# ---- rule 8: CPUPERF_SMC_POKE, the read-only `cpuperf smc read` diagnostic; no second SMC writer
refuse "CPUPERF_SMC_POKE=1 needs CPUPERF_GUARD=1" SMC_INIT_PROBE=1 CPUPERF_SMC_POKE=1
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_SMC_POKE=1 build/dbg_cfg.h >/dev/null 2>&1 || die 8 "CPUPERF_SMC_POKE=1 with the guard refused"
grep -q '^#define CPUPERF_SMC_POKE$' "$cfgh" || die 8 "CPUPERF_SMC_POKE=1 did not reach dbg_cfg.h"
rm -f "$ob/build/smcpoke.o" "$ob/build/smcpoke_hw.o" "$ob/build/cpuperf_svc.o"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_SMC_POKE=1 build/smcpoke.o build/smcpoke_hw.o build/cpuperf_svc.o >/dev/null 2>&1 || die 8 "smcpoke objects of a CPUPERF_SMC_POKE=1 build failed"
"$nm" --just-symbol-name "$ob/build/smcpoke.o" | grep -qx 'smcpoke_poll' || die 8 "positive control: smcpoke_poll not defined with CPUPERF_SMC_POKE=1"
"$nm" --just-symbol-name "$ob/build/smcpoke_hw.o" | grep -qx 'smcpoke_hw_get' || die 8 "positive control: smcpoke_hw_get not defined with CPUPERF_SMC_POKE=1"
if "$nm" --just-symbol-name "$ob/build/smcpoke_hw.o" | grep -qx 'smcpoke_hw_put'; then die 8 "smcpoke_hw.o defines a window store (smcpoke_hw_put)"; fi
"$nm" "$ob/build/cpuperf_svc.o" | grep -qE ' U smcpoke_poll$' || die 8 "cpuperf_svc.o of a CPUPERF_SMC_POKE=1 build never calls smcpoke_poll"
rm -f "$ob/build/smcpoke.o" "$ob/build/smcpoke_hw.o" "$ob/build/cpuperf_svc.o"
mk build/smcpoke.o build/smcpoke_hw.o >/dev/null 2>&1 || die 8 "smcpoke objects of a default build failed"
if "$nm" --just-symbol-name "$ob/build/smcpoke.o" "$ob/build/smcpoke_hw.o" | grep -vE ':$|^$' | grep -q .; then die 8 "a default smcpoke object defines a symbol"; fi
rm -f "$ob/build/smcpoke.o" "$ob/build/smcpoke_hw.o"
# no write path in the diagnostic: no write opcode, no allow_op, no store token (the one hw file reads with read8 only)
if grep -nEi 'OP_WRITE|WRITE_KEY|allow_op|\b0x0*11[ul]*\b|\b(write|set|clear|mask|writeread)(8|16|32|64)\b|volatile|\bput\b|_put\b' "$(F smcpoke.c)" "$(F smcpoke.h)" "$(F smcpoke_hw.c)" >&2; then die 8 "a write path in the SMC diagnostic (lines above)"; fi
poke_get=$(grep -rlE 'smcpoke_hw_get' "$src" | xargs -n1 basename | sort | tr '\n' ' ')
[ "$poke_get" = "cpuperf_boot.c smcpoke.h smcpoke_hw.c " ] || die 8 "the diagnostic's window read is named outside the poke files and its one init site: $poke_get"
# the zETM/SMB feed was disproved and removed: no key of it anywhere in the sources, and the Makefile refuses its flags
if grep -rnE '"zETM"|"SMB[0-5]"|SMCPOKE_F_|smcpoke_feed|CPUPERF_SMC_FEED_' "$src" --include=*.c --include=*.h | grep -v 'Makefile' >&2; then die 8 "the removed zETM/SMB feed is still named in the sources (lines above)"; fi
# 10. SMC_TELEM (the read-only telemetry sampler and window, smc_telem.[ch] / el2_smctelem.[ch]): no write path at all (no write opcode, no allow_op, no store token), and the el2 glue's object is empty in a default build.
if grep -nEi 'OP_WRITE|WRITE_KEY|allow_op|\b0x0*11[ul]*\b|\b(write|set|clear|mask|writeread)(8|16|32|64)\b|volatile|\bput\b|_put\b' "$(F smc_telem.c)" "$(F smc_telem.h)" "$(F el2_smctelem.c)" "$(F el2_smctelem.h)" >&2; then die 10 "a write path in the SMC telemetry (lines above)"; fi
rm -f "$ob/build/el2_smctelem.o"
mk build/el2_smctelem.o >/dev/null 2>&1 || die 10 "el2_smctelem.o of a default build failed"
if "$nm" --just-symbol-name "$ob/build/el2_smctelem.o" | grep -vE ':$|^$' | grep -q .; then die 10 "a default el2_smctelem object defines a symbol"; fi
rm -f "$ob/build/el2_smctelem.o"

for fl in CPUPERF_SMC_FEED_AUTO=60 CPUPERF_SMC_FEED_KEY=zetm CPUPERF_SMC_FEED_FILL=all; do
    refuse "CPUPERF_SMC_FEED_* was removed" SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_SMC_POKE=1 $fl
done
mk build/dbg_cfg.h >/dev/null 2>&1
# ---- rule 9: SMC_RESTART, the platform restart (src/smc_restart.c, smc_restart_core.c)
refuse "SMC_RESTART=1 needs CPUPERF_GUARD=1" SMC_RESTART=1
refuse "SMC_RESTART=1 needs CPUPERF_GUARD=1" SMC_INIT_PROBE=1 SMC_RESTART=1
refuse "SMC_RESTART must be 0 or 1" SMC_INIT_PROBE=1 CPUPERF_GUARD=1 SMC_RESTART=2
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 build/dbg_cfg.h >/dev/null 2>&1 || die 9 "a guard image without CPUPERF_FANS refused"
grep -q 'SMC_RESTART' "$cfgh" && die 9 "SMC_RESTART reached dbg_cfg.h without CPUPERF_FANS=1 or SMC_RESTART=1"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 build/dbg_cfg.h >/dev/null 2>&1 || die 9 "CPUPERF_FANS=1 refused"
grep -q '^#define SMC_RESTART$' "$cfgh" || die 9 "SMC_RESTART is not on by default with CPUPERF_FANS=1"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 SMC_RESTART=0 build/dbg_cfg.h >/dev/null 2>&1 || die 9 "SMC_RESTART=0 with CPUPERF_FANS=1 refused"
grep -q 'SMC_RESTART' "$cfgh" && die 9 "SMC_RESTART=0 (the off switch) still put SMC_RESTART into dbg_cfg.h"
plan_off=$(make -n --no-print-directory -C "$ob" USE_CLANG=1 SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 SMC_RESTART=0 build/openboot.bin 2>/dev/null | grep -c 'smc_restart')
[ "$plan_off" = 0 ] || die 9 "SMC_RESTART=0 still links smc_restart objects ($plan_off lines)"
plan_on=$(make -n --no-print-directory -C "$ob" USE_CLANG=1 SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 build/openboot.bin 2>/dev/null | grep -c 'smc_restart')
[ "$plan_on" -gt 0 ] || die 9 "a CPUPERF_FANS=1 image does not link the smc_restart objects"
rm -f "$ob/build/smc_restart.o" "$ob/build/smc_restart_core.o"
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 build/dbg_cfg.h >/dev/null 2>&1
mk SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_FANS=1 build/smc_restart.o build/smc_restart_core.o >/dev/null 2>&1 || die 9 "smc_restart objects of an SMC_RESTART build failed"
syms=$("$nm" --just-symbol-name "$ob/build/smc_restart.o")
grep -qx 'platform_restart' <<<"$syms" && grep -qx 'platform_restart_hosted' <<<"$syms" || die 9 "positive control: platform_restart / platform_restart_hosted not defined with SMC_RESTART"
"$nm" --just-symbol-name "$ob/build/smc_restart_core.o" | grep -qx 'smc_restart_run' || die 9 "positive control: smc_restart_run not defined"
rm -f "$ob/build/smc_restart.o" "$ob/build/smc_restart_core.o"
mk build/dbg_cfg.h >/dev/null 2>&1
mk build/smc_restart.o >/dev/null 2>&1 || die 9 "smc_restart.o of a default build failed"
if "$nm" --just-symbol-name "$ob/build/smc_restart.o" | grep -vE ':$|^$' | grep -q .; then die 9 "a default smc_restart.o defines a symbol"; fi
rm -f "$ob/build/smc_restart.o"
rop=$(grep -rlE 'SMC_RESTART_OP_WRITE|FAN_OP_WRITE' "$src" | xargs -n1 basename | sort | tr '\n' ' ')
[ "$rop" = "fanctl.c fanctl.h smc_restart_core.c smc_restart_core.h " ] || die 9 "the SMC write opcode macros are named outside fanctl.[ch] and smc_restart_core.[ch]: $rop"
kv=$(grep -rhoE 'SMC_RESTART_(KEY|VAL)_[A-Z]+' "$src" | sort -u | tr '\n' ' ')
[ "$kv" = "SMC_RESTART_KEY_MBSE SMC_RESTART_VAL_PHRA SMC_RESTART_VAL_REST " ] || die 9 "the restart names keys or values other than MBSE, rest, phra: $kv"
[ "$(grep -c 'smc_write(o->ctx' "$(F smc_restart_core.c)")" = 2 ] || die 9 "smc_restart_run does not call smc_write exactly twice"
grep -qxF '    rest = o->smc_write(o->ctx, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_REST);' "$(F smc_restart_core.c)" || die 9 "smc_restart_run's first write is not exactly MBSE=rest"
grep -qxF '    phra = o->smc_write(o->ctx, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_PHRA);' "$(F smc_restart_core.c)" || die 9 "smc_restart_run's second write is not exactly MBSE=phra"
if grep -nE 'smc_fourcc\(|"[A-Za-z0-9]{4}"' "$(F smc_restart_core.c)" "$(F smc_restart.c)" >&2; then die 9 "a key or value spelled as a literal in the restart sources (lines above)"; fi
bs=$(grep -rlE 'PMU_BS_REG_OFF' "$src" | xargs -n1 basename | sort | tr '\n' ' ')
[ "$bs" = "pmu_errcount.c pmu_errcount.h " ] || die 9 "PMU_BS_REG_OFF is used outside pmu_errcount.[ch]: $bs"
[ "$(grep -c 'PMU_BS_REG_OFF' "$(F pmu_errcount.c)")" = 1 ] || die 9 "pmu_errcount.c uses PMU_BS_REG_OFF other than once (the one boot_stage write)"
clr=$(grep -rlE 'pmu_errcount_clear_boot_stage' "$src" | xargs -n1 basename | sort | tr '\n' ' ')
[ "$clr" = "pmu_errcount.c pmu_errcount.h smc_restart.c " ] || die 9 "pmu_errcount_clear_boot_stage is named outside pmu_errcount.[ch] and smc_restart.c: $clr"
mk build/dbg_cfg.h >/dev/null 2>&1
# default: none of the switches
mk build/dbg_cfg.h >/dev/null 2>&1 || die 5 "default dbg_cfg.h build failed"
if grep -E 'HWPROBE|SMC_INIT_PROBE|SMC_KEY_PROBE|SMC_PROBE_UI|SMC_SESSION_OWN|CPUPERF_GUARD|CPUPERF_PSC_WRITE|CPUPERF_PSC_GATE|CPUPERF_LAUNCH|CPUPERF_EXT|CPUPERF_TICK_HOST|CPUPERF_TSENS|CPUPERF_RAISE|CPUPERF_GTS_AUTO|SMC_PROBE_UI_AUTO|CPUPERF_FANS|CPUPERF_SMC_POKE|CPUPERF_SMC_FEED|SMC_RESTART' "$cfgh" >&2; then
    die 5 "the default build/dbg_cfg.h carries a cpuperf switch"
fi
# the default object list links nothing new
plan=$(make -n --no-print-directory -C "$ob" USE_CLANG=1 build/openboot.bin 2>/dev/null | grep -cE 'cpuperf_psc_hw|smc_proto|smc_engine|smc_value|smc_session|smc_xport_mbox|cpuperf_guard|cpuperf_psc\.|tsens_gts')
[ "$plan" = 0 ] || die 5 "the default image links a cpuperf object ($plan lines)"
withp=$(make -n --no-print-directory -C "$ob" USE_CLANG=1 SMC_INIT_PROBE=1 build/openboot.bin 2>/dev/null | grep -c 'cpuperf_psc_hw')
[ "$withp" -gt 0 ] || die 5 "SMC_INIT_PROBE=1 does not link cpuperf_psc_hw.o"
gts_no=$(make -n --no-print-directory -C "$ob" USE_CLANG=1 SMC_INIT_PROBE=1 CPUPERF_GUARD=1 build/openboot.bin 2>/dev/null | grep -c 'tsens_gts')
[ "$gts_no" = 0 ] || die 5 "a guard image without CPUPERF_TSENS=1 links tsens_gts.o"
gts_yes=$(make -n --no-print-directory -C "$ob" USE_CLANG=1 SMC_INIT_PROBE=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 build/openboot.bin 2>/dev/null | grep -c 'tsens_gts')
[ "$gts_yes" -gt 0 ] || die 5 "CPUPERF_TSENS=1 does not link tsens_gts.o"

echo "check_cpuperf_nowrite: PASS"
