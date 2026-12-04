#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# No NVMe write path may exist in a gate image (NVME_NO_WRITE=1 is the default build).
#  1. The linked ELF defines or references none of nvme_write, nvme_flush, ll_part_write, ll_exfat_create_file, ll_gpt_set_name, med_guard_write, med_gpt_commit_next.
#  2. The string `nvme: build NO_WRITE=1` is in the image exactly once.
#  3. Every openboot/src object that includes nvme.h or vans_regs.h is rebuilt with the Makefile's own command plus -ffunction-sections;
#     from every global function the relocation walk must not reach a symbol of rule 1.
#  4. Opcode stores: nvme.c, nvme_med*.c, lifeline.c and OpenBootNvmeDxe.c store an SQE opcode only through nvme_sqe_set_opcode, never with
#     a literal 0x00/0x01, and NVME_OP_WRITE / NVME_OP_FLUSH appear only inside `#ifndef NVME_NO_WRITE` blocks (a small awk stands in for
#     `unifdef -DNVME_NO_WRITE`).
#     Opcode allowlist: every nvme_sqe_set_opcode call takes NVME_OP_READ or NVME_ADMIN_CMD_{CREATE_CQ,CREATE_SQ,DELETE_CQ,DELETE_SQ,IDENTIFY}
#     (so a literal such as 0x09, a variable or NVME_OP_WRITE is refused); nvme.c has exactly one nvme_exec_command call on the IO queue
#     (nvme_read); `#elif` inside an NVME_NO_WRITE block is refused.
#  4e. The rehearsal image (NVME_REHEARSAL=1, still an NVME_NO_WRITE build) decodes the guest's WRITE and FLUSH as REH_GUEST_OP_WRITE and
#     REH_GUEST_OP_FLUSH (nvme_med_io.c): those names appear only inside an `#ifdef NVME_REHEARSAL` block or a `#if MED_REH` / `#elif MED_REH`
#     region (MED_REH is 1 only in the first), never in code every build compiles. The hardware path still knows READ only (rules 4c, 4d).
#  4b. The decisive guard is at run time, not in this check: under NVME_NO_WRITE nvme_exec_command (the single submit point) refuses every
#     IO opcode but READ and every admin opcode outside the five of init/shutdown/identify (src/nvme_policy.h, host-tested). Whatever a
#     new function builds (CREATE_SQ on the IO queue = WRITE, a literal 0x09 DSM, a variable) the controller never sees it. Rule 2b
#     requires the guard's refusal string in the image exactly once.
#  4c. nvme_hw_submit (the second submit point, hardware tags 2..33) asks nvme_nowrite_allows in the NVME_NO_WRITE view before its first write32.
#  4d. nvme_hw_submit also calls nvme_hw_opcode_ok (nvme_tcb.c) and leaves before its first memcpy, nvme_tcb_fill or write32; that filter returns
#     `opcode == NVME_HW_OP_READ` in the NVME_NO_WRITE branch and names no other opcode (the host test hw_opcode_filter checks every opcode 0..255).
#  6. Doorbells: in nvme.c, write32 of NVME_DB_LINEAR_ASQ or NVME_DB_LINEAR_IOSQ appears only inside nvme_exec_command and nvme_hw_submit, at
#     most once per function and doorbell; both functions ask nvme_nowrite_allows before their first write32 (rule 4c). The CQ head doorbells
#     (NVME_DB_ACQ, NVME_DB_IOCQ) submit nothing and are not restricted.
#  7. The write latch (src/nvme_wlatch.c, compiled only in write builds, so rule 1 refuses its symbols in a gate image):
#  7a. nvme_wlatch_set has exactly one caller in openboot/src (.1), and it is obslot_boot_latch in obslot_boot.c; a second caller or none fails.
#  7b. In the write view (`#ifndef NVME_NO_WRITE` kept) nvme_exec_command and nvme_hw_submit call `if (!nvme_wlatch_allows(` before their first
#     write32, and the call is not disabled with `&& 0`, `0 &&` or `|| 1`. The no-write view keeps asking nvme_nowrite_allows (rule 4c).
#  7c. The latch storage nvme_wlatch_st is named in nvme_wlatch.c only, and there it is a static.
#  7d. Plants: a caller of nvme_wlatch_set outside obslot_boot_latch, two callers, a submit path without the latch call (or with it disabled)
#     and a store to the storage from another file each fail.
#  5. Self-test: a planted nvme_write object, a planted med_gpt_commit_next object, a planted NVME_OP_WRITE outside the guard or a planted DXE `Opcode = NVME_WRITE/0x01`, a planted
#     REH_GUEST_OP_WRITE outside the rehearsal blocks and a missing image must each fail.
# Final line: `check_nvme_nowrite: PASS (<n> objects, <m> sections walked)`, `... FAIL <reason>`, or `... SKIP <tool>` (FAIL with NVME_GATE=1).
# Usage: check_nvme_nowrite.sh   (NVME_NOWRITE_ELF names another image). openboot/Makefile runs it after every NVME_NO_WRITE=1 link of
# build/openboot-raw.elf and deletes the ELF when it fails; `make -C tests/dbg_host test` runs it on the default-built ELF.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
elf=${NVME_NOWRITE_ELF:-$root/openboot/build/openboot-raw.elf}
nm=${LLVM_NM:-llvm-nm}
objdump=${LLVM_OBJDUMP:-llvm-objdump}
denied='nvme_write|nvme_flush|ll_part_write|ll_exfat_create_file|ll_gpt_set_name|med_guard_write|med_gpt_commit_next|nvme_wlatch_set|nvme_wlatch_allows|nvme_wlatch_is_set|nvme_wlatch_rejects'
banner='nvme: build NO_WRITE=1'
guard='nvme: command refused (no-write build)'
dxe=$root/uefi/OpenBootPkg/Drivers/OpenBootNvmeDxe/OpenBootNvmeDxe.c

# rule1 ELF: no denied symbol, defined or referenced.
rule1() {
    local f=$1 out
    [ -f "$f" ] || { echo "nowrite: no image $f (build it first: make -C openboot USE_CLANG=1 build/openboot-raw.elf)" >&2; return 1; }
    out=$("$nm" --just-symbol-name "$f") || { echo "nowrite: llvm-nm failed on $f" >&2; return 1; }
    if grep -xE "$denied" <<<"$out" >&2; then echo "nowrite: rule 1: the image has a write symbol" >&2; return 1; fi
    return 0
}

# rule2 ELF: the banner string exactly once.
rule2() {
    local f=$1 n
    [ -f "$f" ] || { echo "nowrite: no image $f (build it first: make -C openboot USE_CLANG=1 build/openboot-raw.elf)" >&2; return 1; }
    n=$(grep -aoF "$banner" "$f" | wc -l)
    [ "$n" = 1 ] || { echo "nowrite: rule 2: '$banner' found $n times, not once" >&2; return 1; }
    n=$(grep -aoF "$guard" "$f" | wc -l)
    [ "$n" = 1 ] || { echo "nowrite: rule 2b: the run-time guard string '$guard' found $n times, not once" >&2; return 1; }
}

# walk OBJ: for every global function, the sections reachable through relocations. Prints `T <function>` for every reached function and
# `E <symbol>` for every external symbol, then `N <sections walked>`. Hidden/protected/internal sit between the size and the name.
walk() {
    local t r
    t=$("$objdump" -t "$1") || return 1
    r=$("$objdump" -r "$1") || return 1
    { sed 's/^/S /' <<<"$t"; sed 's/^/R /' <<<"$r"; } | awk '
        $1 == "S" && NF >= 4 {
            k = NF - 2; if ($(NF - 1) ~ /^\.(hidden|protected|internal)$/) k = NF - 3
            sec[$NF] = $k; defd[$k] = 1
            if ($3 ~ /[gw]/ && $4 == "F") root[$k] = 1
        }
        $1 == "R" && $2 == "RELOCATION" { cur = $5; gsub(/[\[\]:]/, "", cur); next }
        $1 == "R" && NF == 4 && $2 ~ /^[0-9a-f]+$/ { v = $4; sub(/[+-]0x[0-9a-f]+$/, "", v); rel[cur, ++nrel[cur]] = v }
        END {
            for (r0 in root) {
                delete seen; qn = 1; queue[1] = r0; seen[r0] = 1
                for (qi = 1; qi <= qn; qi++) {
                    s = queue[qi]; nsec++
                    if (s ~ /^\.text\./) fn[substr(s, 7)] = 1
                    for (i = 1; i <= nrel[s]; i++) {
                        v = rel[s, i]; tgt = ""
                        if (substr(v, 1, 1) == ".") tgt = v
                        else if ((v in sec) && sec[v] != "*UND*") tgt = sec[v]
                        else ext[v] = 1
                        if (tgt != "" && !(tgt in seen)) { seen[tgt] = 1; queue[++qn] = tgt }
                    }
                }
            }
            for (f in fn) print "T " f
            for (e in ext) print "E " e
            print "N " nsec + 0
        }'
    return "${PIPESTATUS[1]}"
}

# rule3 OBJ: no function reachable from a global of OBJ is a denied symbol. Adds the sections walked to $walked.
walked=0
rule3() {
    local o=$1 out names n
    [ -f "$o" ] || { echo "nowrite: no object $o" >&2; return 1; }
    out=$(walk "$o") || { echo "nowrite: cannot walk $o" >&2; return 1; }
    names=$(sed -n 's/^[TE] //p' <<<"$out")
    n=$(sed -n 's/^N //p' <<<"$out")
    walked=$((walked + n))
    if grep -xE "$denied" <<<"$names" >&2; then echo "nowrite: rule 3: $(basename "$o") reaches a write symbol" >&2; return 1; fi
    return 0
}

# live FILE [write]: FILE with the blocks `#ifndef NVME_NO_WRITE` .. `#else/#endif` dropped (and `#ifdef NVME_NO_WRITE` .. `#else` kept), line numbers
# in front. With a second argument it is the write view: `#ifndef NVME_NO_WRITE` blocks kept, `#ifdef NVME_NO_WRITE` blocks dropped. Any other #if keeps both sides.
live() {
    awk -v w="${2:-}" '
        /^[ \t]*#[ \t]*if/ { d++; kind[d] = "o"; keep[d] = 1
            if ($0 ~ /^[ \t]*#[ \t]*ifndef[ \t]+NVME_NO_WRITE/) { kind[d] = "n"; keep[d] = (w != "") }
            else if ($0 ~ /^[ \t]*#[ \t]*ifdef[ \t]+NVME_NO_WRITE/) { kind[d] = "n"; keep[d] = (w == "") } }
        /^[ \t]*#[ \t]*else/ { if (d > 0 && kind[d] == "n") keep[d] = !keep[d] }
        /^[ \t]*#[ \t]*elif/ { for (i = 1; i <= d; i++) if (kind[i] == "n") print NR ": NOWRITE-ELIF " $0 }
        { on = 1; for (i = 1; i <= d; i++) if (!keep[i]) on = 0; if (on) print NR ": " $0 }
        /^[ \t]*#[ \t]*endif/ { if (d > 0) d-- }
    ' "$1"
}

# rule4 FILE: opcode stores only through nvme_sqe_set_opcode, never with a literal 0/1; NVME_OP_WRITE/FLUSH only in guarded blocks.
rule4() {
    local f=$1 txt bad=0
    [ -f "$f" ] || { echo "nowrite: no source $f" >&2; return 1; }
    txt=$(live "$f")
    if grep -n 'NVME_OP_WRITE\|NVME_OP_FLUSH' <<<"$txt" >&2; then echo "nowrite: rule 4: $f uses NVME_OP_WRITE/FLUSH outside #ifndef NVME_NO_WRITE" >&2; bad=1; fi
    if grep -E '(\.|->)opcode[ \t]*=[^=]' <<<"$txt" | grep -v 'tcb->\|tcb\.\|nvme_sqe_set_opcode' >&2; then
        echo "nowrite: rule 4: $f stores an SQE opcode without nvme_sqe_set_opcode" >&2; bad=1; fi
    # EDK2 style: `Opcode =` may only take a named read/queue/identify opcode (a literal or NVME_WRITE/FLUSH is refused).
    if grep -E '[.>]Opcode[ \t]*[|&^+<>-]*=[^=]' <<<"$txt" | grep -vE '[.>]Opcode[ \t]*=[ \t]*(NVME_IDENTIFY|NVME_CREATE_CQ|NVME_CREATE_SQ|NVME_READ)[ \t]*;' >&2; then
        echo "nowrite: rule 4: $f stores an Opcode that is not NVME_IDENTIFY/CREATE_CQ/CREATE_SQ/READ" >&2; bad=1; fi
    # allowlist: the second argument of every nvme_sqe_set_opcode call is a named read/queue/identify opcode
    if grep 'nvme_sqe_set_opcode[ \t]*(' <<<"$txt" | grep -v 'static inline' \
        | grep -vE 'nvme_sqe_set_opcode[ \t]*\([^,]*,[ \t]*(NVME_OP_READ|NVME_ADMIN_CMD_(CREATE_CQ|CREATE_SQ|DELETE_CQ|DELETE_SQ|IDENTIFY))[ \t]*\)' >&2; then
        echo "nowrite: rule 4: $f sets an opcode that is not NVME_OP_READ or a named admin queue/identify command" >&2; bad=1; fi
    if grep -n 'NOWRITE-ELIF' <<<"$txt" >&2; then echo "nowrite: rule 4: $f has #elif inside an NVME_NO_WRITE block" >&2; bad=1; fi
    # nvme.c: the IO queue is written to only by nvme_read (CREATE_SQ is 0x01 = WRITE there)
    if [ "$(basename "$f")" = nvme.c ]; then
        local n
        n=$(grep -cE 'nvme_exec_command[ \t]*\([ \t]*&ioq' <<<"$txt")
        [ "$n" = 1 ] || { echo "nowrite: rule 4: $f submits to the IO queue at $n places, expected 1 (nvme_read)" >&2; bad=1; }
    fi
    return $bad
}

# rule4e FILE: REH_GUEST_OP_WRITE / REH_GUEST_OP_FLUSH only where the rehearsal build is the only one that compiles them.
rule4e() {
    local f=$1 bad
    [ -f "$f" ] || { echo "nowrite: no source $f" >&2; return 1; }
    bad=$(awk '
        /^[ \t]*#[ \t]*if/ { d++; r[d] = ($0 ~ /^[ \t]*#[ \t]*ifdef[ \t]+NVME_REHEARSAL([ \t]|$)/ || $0 ~ /^[ \t]*#[ \t]*if[ \t]+MED_REH([ \t]|$)/) }
        /^[ \t]*#[ \t]*elif/ { if (d > 0) r[d] = ($0 ~ /^[ \t]*#[ \t]*elif[ \t]+MED_REH([ \t]|$)/) }
        /^[ \t]*#[ \t]*else/ { if (d > 0) r[d] = 0 }
        { on = 0; for (i = 1; i <= d; i++) if (r[i]) on = 1 }
        /REH_GUEST_OP_(WRITE|FLUSH)/ && !on { print NR ": " $0 }
        /^[ \t]*#[ \t]*endif/ { if (d > 0) d-- }' "$f")
    if [ -n "$bad" ]; then echo "$bad" >&2; echo "nowrite: rule 4e: $f names a rehearsal guest opcode outside the NVME_REHEARSAL blocks" >&2; return 1; fi
}

# rule4c NVMEC FUNCTION: in the NVME_NO_WRITE view FUNCTION (nvme_hw_submit or nvme_exec_command) calls nvme_nowrite_allows before its first
# write32 (comments do not count).
rule4c() {
    local c=$1 fn=$2 body ask first
    [ -f "$c" ] || { echo "nowrite: rule 4c: no source $c" >&2; return 1; }
    body=$(live "$c" | awk -v fn="$fn" '$0 ~ "^[0-9]+: (static )?bool " fn "\\(" { on = 1 } on { print } on && /^[0-9]+: }/ { exit }' | sed -E 's@//.*$@@; s@/\*.*\*/@@')
    [ -n "$body" ] || { echo "nowrite: rule 4c: $fn not found in $c" >&2; return 1; }
    ask=$(grep -n 'nvme_nowrite_allows(' <<<"$body" | head -n 1 | cut -d: -f1)
    first=$(grep -n 'write32(' <<<"$body" | head -n 1 | cut -d: -f1)
    [ -n "$ask" ] && [ -n "$first" ] && [ "$ask" -lt "$first" ] ||
        { echo "nowrite: rule 4c: $fn does not call nvme_nowrite_allows before its first write32" >&2; return 1; }
}

# rule6 NVMEC: the submission doorbells (linear ASQ and IOSQ) are written only by nvme_exec_command and nvme_hw_submit, once per doorbell each.
rule6() {
    local c=$1 out
    [ -f "$c" ] || { echo "nowrite: rule 6: no source $c" >&2; return 1; }
    out=$(live "$c" | sed -E 's/^[0-9]+: //; s@//.*$@@; s@/\*.*\*/@@' | awk '
        /^[A-Za-z_].*\(/ && !/;[ \t]*$/ { fn = $0; sub(/\(.*/, "", fn); sub(/.*[ \t*]/, "", fn) }
        /^}/ { fn = "" }
        /write32[ \t]*\(.*NVME_DB_LINEAR_(ASQ|IOSQ)/ {
            db = ($0 ~ /NVME_DB_LINEAR_ASQ/) ? "ASQ" : "IOSQ"
            if (fn != "nvme_exec_command" && fn != "nvme_hw_submit") print "the " db " doorbell is written in " (fn == "" ? "no function" : fn)
            else if (++n[fn, db] > 1) print "the " db " doorbell is written twice in " fn
        }')
    [ -z "$out" ] || { echo "nowrite: rule 6: $out" >&2; return 1; }
}

# rule4d NVMEC TCBC: the NVME_NO_WRITE opcode refusal is present in nvme_hw_submit and the filter is READ only (review I2).
rule4d() {
    local c=$1 t=$2 body lines first guard first_act txt
    [ -f "$c" ] && [ -f "$t" ] || { echo "nowrite: rule 4d: no source $c or $t" >&2; return 1; }
    body=$(awk '/^bool nvme_hw_submit\(/ { on = 1 } on { print NR ": " $0 } on && /^}/ { exit }' "$c")
    # comments do not count (review M4): a commented-out or `&& 0`-disabled guard must not pass
    body=$(sed -E 's@//.*$@@; s@/\*.*\*/@@' <<<"$body")
    [ -n "$body" ] || { echo "nowrite: rule 4d: nvme_hw_submit not found in $c" >&2; return 1; }
    guard=$(grep -n 'if (!nvme_hw_opcode_ok(' <<<"$body" | grep -vE '&&[ \t]*0|0[ \t]*&&|\|\|[ \t]*1' | head -n 1 | cut -d: -f1)
    [ -n "$guard" ] || { echo "nowrite: rule 4d: nvme_hw_submit has no 'if (!nvme_hw_opcode_ok(' refusal" >&2; return 1; }
    first_act=$(grep -nE 'memcpy\(|nvme_tcb_fill\(|write32\(' <<<"$body" | head -n 1 | cut -d: -f1)
    [ -n "$first_act" ] && [ "$guard" -lt "$first_act" ] || { echo "nowrite: rule 4d: the refusal is not before the first memcpy/nvme_tcb_fill/write32" >&2; return 1; }
    # the refusal block leaves: a goto out or return before the first action
    sed -n "${guard},${first_act}p" <<<"$body" | grep -qE 'goto out;|return false;' ||
        { echo "nowrite: rule 4d: the refusal block does not leave nvme_hw_submit" >&2; return 1; }
    txt=$(live "$t" | awk '/nvme_hw_opcode_ok\(u32/ { on = 1 } on { print } on && /^[0-9]+: }/ { exit }')
    grep -q 'return opcode == NVME_HW_OP_READ;' <<<"$txt" || { echo "nowrite: rule 4d: nvme_hw_opcode_ok does not return opcode == NVME_HW_OP_READ in the NO_WRITE build" >&2; return 1; }
    if grep -qE '0x0*[01]u?[^0-9a-fx]|\|\|' <<<"$txt"; then echo "nowrite: rule 4d: nvme_hw_opcode_ok names another opcode in the NO_WRITE build" >&2; return 1; fi
    grep -qE 'define[ \t]+NVME_HW_OP_READ[ \t]+0x0*2u?\b' "$t" || { echo "nowrite: rule 4d: NVME_HW_OP_READ is not 0x02" >&2; return 1; }
    return 0
}

# rule7a DIR [exact]: nvme_wlatch_set is called in at most one place of DIR (exactly one with a second argument `exact`) (every *.c and *.h under DIR, subdirectories such as dbg/ and agxcore/ included; nvme_wlatch.c/.h excluded) and that place is the
# function obslot_boot_latch of obslot_boot.c. Comments do not count.
rule7a() {
    local d=$1 f out n bad
    [ -d "$d" ] || { echo "nowrite: rule 7a: no source dir $d" >&2; return 1; }
    out=$(find "$d" \( -name '*.c' -o -name '*.h' \) -type f | sort | while read -r f; do
        case $(basename "$f") in nvme_wlatch.c|nvme_wlatch.h) continue ;; esac
        sed -E 's@//.*$@@; s@/\*.*\*/@@; /^[ \t]*\*/d; /^[ \t]*\/\*/d' "$f" | awk -v F="$(basename "$f")" '
            /^[A-Za-z_].*\(/ && !/;[ \t]*$/ { fn = $0; sub(/\(.*/, "", fn); sub(/.*[ \t*]/, "", fn) }
            /^}/ { fn = "" }
            /nvme_wlatch_set[ \t]*\(/ { print F ":" (fn == "" ? "(file scope)" : fn) }'
    done)
    n=$(grep -c . <<<"$out")
    bad=$(grep -v '^obslot_boot\.c:obslot_boot_latch$' <<<"$out")
    if [ -n "$bad" ]; then echo "$bad" >&2; echo "nowrite: rule 7a: nvme_wlatch_set is called outside obslot_boot_latch" >&2; return 1; fi
    if [ "$n" -gt 1 ]; then echo "nowrite: rule 7a: nvme_wlatch_set has $n callers, at most 1 allowed" >&2; return 1; fi
    if [ "${2:-}" = exact ] && [ "$n" -ne 1 ]; then echo "nowrite: rule 7a: nvme_wlatch_set has $n callers, exactly 1 (obslot_boot_latch) required" >&2; return 1; fi
    return 0
}

# TODO(.1, before NVME_WLATCH defaults to 1): rule 7b is a source-text proof only. When the latch becomes the default, add a binary proof on the write-profile
# objects: a relocation to nvme_wlatch_allows must exist in the object code of both nvme_exec_command and nvme_hw_submit (llvm-objdump -dr on nvme.o), so that a
# macro or inlining change that silently drops the call is caught. Until then a default-off latch makes the source proof the only gate, and the no-write build has none.
# rule7b NVMEC FUNCTION: in the write view FUNCTION calls `if (!nvme_wlatch_allows(` before its first write32 (comments do not count; a disabled call does not count).
rule7b() {
    local c=$1 fn=$2 body ask first
    [ -f "$c" ] || { echo "nowrite: rule 7b: no source $c" >&2; return 1; }
    body=$(live "$c" w | awk -v fn="$fn" '$0 ~ "^[0-9]+: (static )?bool " fn "\\(" { on = 1 } on { print } on && /^[0-9]+: }/ { exit }' | sed -E 's@//.*$@@; s@/\*.*\*/@@')
    [ -n "$body" ] || { echo "nowrite: rule 7b: $fn not found in $c" >&2; return 1; }
    ask=$(grep -n 'if (!nvme_wlatch_allows(' <<<"$body" | grep -vE '&&[ \t]*0|0[ \t]*&&|\|\|[ \t]*1' | head -n 1 | cut -d: -f1)
    first=$(grep -n 'write32(' <<<"$body" | head -n 1 | cut -d: -f1)
    [ -n "$ask" ] && [ -n "$first" ] && [ "$ask" -lt "$first" ] ||
        { echo "nowrite: rule 7b: $fn does not call nvme_wlatch_allows before its first write32 in the write view" >&2; return 1; }
}

# rule7c DIR: the latch storage nvme_wlatch_st is named in nvme_wlatch.c only, and is a static there.
rule7c() {
    local d=$1 f hits
    [ -f "$d/nvme_wlatch.c" ] || { echo "nowrite: rule 7c: no $d/nvme_wlatch.c" >&2; return 1; }
    hits=$({ ob_files "$d" '*.c' '*.h'; ob_files "$d/dbg" '*.c' '*.h'; } | while IFS= read -r f; do
        [ "$(basename "$f")" = nvme_wlatch.c ] && continue
        grep -Hn 'nvme_wlatch_st' "$f"
    done)
    if [ -n "$hits" ]; then echo "$hits" >&2; echo "nowrite: rule 7c: the latch storage is named outside nvme_wlatch.c" >&2; return 1; fi
    grep -qE '^static struct \{' "$d/nvme_wlatch.c" && grep -qE '^\} nvme_wlatch_st;' "$d/nvme_wlatch.c" ||
        { echo "nowrite: rule 7c: nvme_wlatch_st is not a static in nvme_wlatch.c" >&2; return 1; }
}

# scratch_obj SRC OUT: openboot/src/SRC compiled with the Makefile's own command plus -ffunction-sections. 0 done, 1 failed, 2 no Makefile.
scratch_obj() {
    local name=$1 out=$2 line a args=() skip=0 t
    [ -f "$root/openboot/Makefile" ] || return 2
    line=$(env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -B -C "$root/openboot" USE_CLANG=1 "build/${name%.c}.o" 2>/dev/null |
        grep -E "^[^ ]*clang[^ ]* .*src/${name//./\\.}" | head -n 1)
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
    (cd "$root/openboot" && "${args[@]}" -ffunction-sections -o "$out") >/dev/null 2>&1
}

for tool in "$nm" "$objdump" clang; do
    command -v "$tool" >/dev/null 2>&1 || {
        if [ "${NVME_GATE:-0}" = 1 ]; then echo "check_nvme_nowrite: FAIL missing tool $tool (NVME_GATE=1)"; exit 1; fi
        echo "check_nvme_nowrite: SKIP $tool (manual run without NVME_GATE=1 only)"
        exit 0
    }
done

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail=0
reason=""
failed() { fail=1; reason+="${reason:+, }$1"; }

# self-test: each planted write must fail its rule
selftest() {
    local ok=0 cc="clang --target=aarch64-linux-gnu -ffreestanding -O2 -ffunction-sections -c"
    printf 'void nvme_write(void) {}\nvoid caller(void) { nvme_write(); }\n' >"$tmp/p.c"
    if $cc -o "$tmp/p.o" "$tmp/p.c" 2>/dev/null; then
        rule3 "$tmp/p.o" 2>/dev/null && echo "self-test: planted-symbol was not rejected" >&2 || ok=$((ok + 1))
    else echo "self-test: clang cannot build for aarch64" >&2; fi
    printf 'void med_gpt_commit_next(void) {}\n' >"$tmp/g.c" # planted-med-gpt: the GPT commit's step source in an image
    if $cc -o "$tmp/g.o" "$tmp/g.c" 2>/dev/null; then
        rule1 "$tmp/g.o" 2>/dev/null && echo "self-test: planted-med-gpt was not rejected" >&2 || ok=$((ok + 1))
    else echo "self-test: clang cannot build for aarch64" >&2; fi
    cp "$root/openboot/src/nvme.c" "$tmp/nvme.c"
    printf '\nstatic unsigned planted_op = NVME_OP_WRITE;\n' >>"$tmp/nvme.c"
    local planted=1
    rule4 "$tmp/nvme.c" 2>/dev/null && planted=0
    printf 'void f(void) { Command.Opcode = NVME_WRITE; }\n' >"$tmp/dxe1.c"
    printf 'void f(void) { Command.Opcode = 0x01; }\n' >"$tmp/dxe2.c"
    printf 'void f(void) { Command.Opcode = NVME_READ; }\n' >"$tmp/dxe3.c"
    rule4 "$tmp/dxe1.c" 2>/dev/null && planted=0
    rule4 "$tmp/dxe2.c" 2>/dev/null && planted=0
    rule4 "$tmp/dxe3.c" 2>/dev/null || planted=0
    [ "$planted" = 1 ] && ok=$((ok + 1)) || echo "self-test: planted-opcode was not rejected (or a named opcode was)" >&2
    rule1 "$tmp/no-such-image.elf" 2>/dev/null && echo "self-test: missing-image was not rejected" >&2 || ok=$((ok + 1))
    # the review's counter-examples and friends: a literal 0x09, a variable opcode, CREATE_SQ submitted on the IO queue, #elif
    local m=1 base=$root/openboot/src/nvme.c
    cp "$base" "$tmp/m1.c"; printf '\nvoid nvme_trim(struct nvme_command *c) { nvme_sqe_set_opcode(c, 0x09); }\n' >>"$tmp/m1.c"
    cp "$base" "$tmp/m2.c"; printf '\nvoid nvme_v(struct nvme_command *c, u8 op) { nvme_sqe_set_opcode(c, op); }\n' >>"$tmp/m2.c"
    cp "$base" "$tmp/nvme.c"; printf '\nbool nvme_sync_meta(struct nvme_command *c) { nvme_sqe_set_opcode(c, NVME_ADMIN_CMD_CREATE_SQ); return nvme_exec_command(&ioq, c, NULL); }\n' >"$tmp/m3.tail"; cat "$tmp/m3.tail" >>"$tmp/nvme.c"
    cp "$base" "$tmp/m4.c"; printf '\n#ifndef NVME_NO_WRITE\n#elif 1\nstatic unsigned x = 1;\n#endif\n' >>"$tmp/m4.c"
    rule4 "$tmp/m1.c" 2>/dev/null && { echo "self-test: literal 0x09 opcode was not rejected" >&2; m=0; }
    rule4 "$tmp/m2.c" 2>/dev/null && { echo "self-test: variable opcode was not rejected" >&2; m=0; }
    rule4 "$tmp/nvme.c" 2>/dev/null && { echo "self-test: CREATE_SQ on the IO queue was not rejected" >&2; m=0; }
    rule4 "$tmp/m4.c" 2>/dev/null && { echo "self-test: #elif in a NO_WRITE block was not rejected" >&2; m=0; }
    rule4 "$base" 2>/dev/null || { echo "self-test: the unmodified nvme.c was rejected" >&2; m=0; }
    [ "$m" = 1 ] && ok=$((ok + 1))
    # rule 2b: an image with the banner but without the guard string must fail, one with both must pass
    printf '%s\n' "$banner" >"$tmp/img1"; printf '%s\n%s\n' "$banner" "$guard" >"$tmp/img2"
    rule2 "$tmp/img1" 2>/dev/null && echo "self-test: image without the guard string was not rejected" >&2 || { rule2 "$tmp/img2" 2>/dev/null && ok=$((ok + 1)); }
    # the opcode filter removed from a copy of nvme.c (and, separately, moved after the doorbell) must fail rule 4d, the real pair must pass
    local g=1
    rule4d "$root/openboot/src/nvme.c" "$root/openboot/src/nvme_tcb.c" 2>/dev/null || g=0
    awk '/if \(!nvme_hw_opcode_ok\(/ { skip = 1 } skip { if ($0 ~ /^    }/) skip = 0; next } { print }' "$root/openboot/src/nvme.c" >"$tmp/nvme_noguard.c"
    rule4d "$tmp/nvme_noguard.c" "$root/openboot/src/nvme_tcb.c" 2>/dev/null && g=0
    sed 's/return opcode == NVME_HW_OP_READ;/return opcode == NVME_HW_OP_READ || opcode == 1u;/' "$root/openboot/src/nvme_tcb.c" >"$tmp/tcb_wide.c"
    rule4d "$root/openboot/src/nvme.c" "$tmp/tcb_wide.c" 2>/dev/null && g=0
    # a commented-out guard, and one disabled with `&& 0`, are not guards ()
    sed 's@^\([ \t]*\)if (!nvme_hw_opcode_ok(@\1// if (!nvme_hw_opcode_ok(@' "$root/openboot/src/nvme.c" >"$tmp/nvme_cmt.c"
    rule4d "$tmp/nvme_cmt.c" "$root/openboot/src/nvme_tcb.c" 2>/dev/null && g=0
    sed 's@if (!nvme_hw_opcode_ok(sqe->cdw0))@if (0 \&\& !nvme_hw_opcode_ok(sqe->cdw0))@' "$root/openboot/src/nvme.c" >"$tmp/nvme_and0.c"
    cmp -s "$tmp/nvme_and0.c" "$root/openboot/src/nvme.c" && g=0
    rule4d "$tmp/nvme_and0.c" "$root/openboot/src/nvme_tcb.c" 2>/dev/null && g=0
    [ "$g" = 1 ] && ok=$((ok + 1)) || echo "self-test: the real opcode filter was rejected or a removed/widened guard was not" >&2
    # the policy call removed from nvme_hw_submit (nvme_exec_command keeps its own) must fail rule 4c, the real file must pass
    local p4=1
    rule4c "$root/openboot/src/nvme.c" nvme_hw_submit 2>/dev/null || p4=0
    sed 's/nvme_nowrite_allows/nvme_allows_nothing/' "$root/openboot/src/nvme.c" >"$tmp/nvme_nopol.c"
    rule4c "$tmp/nvme_nopol.c" nvme_hw_submit 2>"$tmp/nopol.err" && p4=0
    grep -q 'rule 4c' "$tmp/nopol.err" || p4=0
    [ "$p4" = 1 ] && ok=$((ok + 1)) || echo "self-test: nvme_hw_submit without nvme_nowrite_allows was not rejected by rule 4c" >&2
    # rule 6: a third function that rings the IO doorbell, and a second ring inside nvme_hw_submit, must fail it; the real file must pass
    local d6=1
    rule6 "$root/openboot/src/nvme.c" 2>/dev/null || d6=0
    cp "$root/openboot/src/nvme.c" "$tmp/nvme_d1.c"
    printf '\nvoid nvme_kick(void)\n{\n    write32(nvme_base + NVME_DB_LINEAR_IOSQ, 2);\n}\n' >>"$tmp/nvme_d1.c"
    sed 's@^\( *\)write32(nvme_base + NVME_DB_LINEAR_IOSQ, hwtag);@&\n\1write32(nvme_base + NVME_DB_LINEAR_IOSQ, hwtag);@' "$root/openboot/src/nvme.c" >"$tmp/nvme_d2.c"
    cmp -s "$tmp/nvme_d2.c" "$root/openboot/src/nvme.c" && d6=0
    rule6 "$tmp/nvme_d1.c" 2>"$tmp/d1.err" && d6=0
    rule6 "$tmp/nvme_d2.c" 2>"$tmp/d2.err" && d6=0
    grep -q 'rule 6' "$tmp/d1.err" && grep -q 'rule 6' "$tmp/d2.err" || d6=0
    [ "$d6" = 1 ] && ok=$((ok + 1)) || echo "self-test: a third doorbell writer or a double doorbell was not rejected by rule 6" >&2
    # rule 4e: the rehearsal opcode names in code every build compiles (bare, and inside a write-build block) must fail; the real nvme_med_io.c must pass
    local r4=1 io=$root/openboot/src/nvme_med_io.c
    rule4e "$io" 2>/dev/null || r4=0
    cp "$io" "$tmp/r1.c"; printf '\nstatic unsigned planted_reh = REH_GUEST_OP_WRITE;\n' >>"$tmp/r1.c"
    cp "$io" "$tmp/r2.c"; printf '\n#if MED_WRITE_BUILD\nstatic unsigned planted_reh = REH_GUEST_OP_FLUSH;\n#endif\n' >>"$tmp/r2.c"
    rule4e "$tmp/r1.c" 2>/dev/null && r4=0
    rule4e "$tmp/r2.c" 2>/dev/null && r4=0
    [ "$r4" = 1 ] && ok=$((ok + 1)) || echo "self-test: a rehearsal opcode name outside its blocks was not rejected by rule 4e" >&2
    # rules 7a-7c: the real tree passes; planted callers, a submit path without the latch call and a foreign store each fail
    local l7=1 src=$root/openboot/src
    rule7a "$src" exact 2>/dev/null || l7=0
    rule7b "$src/nvme.c" nvme_exec_command 2>/dev/null || l7=0
    rule7b "$src/nvme.c" nvme_hw_submit 2>/dev/null || l7=0
    rule7c "$src" 2>/dev/null || l7=0
    mkdir -p "$tmp/s1" "$tmp/s2" "$tmp/s3" "$tmp/s4"
    cp "$src/nvme_wlatch.c" "$src/nvme_wlatch.h" "$tmp/s1/"; cp "$src/nvme_wlatch.c" "$src/nvme_wlatch.h" "$tmp/s2/"
    cp "$src/nvme_wlatch.c" "$src/nvme_wlatch.h" "$tmp/s3/"; cp "$src/nvme_wlatch.c" "$src/nvme_wlatch.h" "$tmp/s4/"
    printf 'void obslot_boot_latch(const struct med_window *w)\n{\n    nvme_wlatch_set(w, 0);\n}\n' >"$tmp/s1/obslot_boot.c"
    rule7a "$tmp/s1" 2>/dev/null || { echo "self-test: obslot_boot_latch as the one caller was rejected" >&2; l7=0; }
    printf 'void rogue(const struct med_window *w)\n{\n    nvme_wlatch_set(w, 0);\n}\n' >"$tmp/s2/other.c"
    rule7a "$tmp/s2" 2>/dev/null && { echo "self-test: a rogue nvme_wlatch_set caller was not rejected" >&2; l7=0; }
    mkdir -p "$tmp/s2/agxcore" && mv "$tmp/s2/other.c" "$tmp/s2/agxcore/other.c"
    rule7a "$tmp/s2" 2>/dev/null && { echo "self-test: a rogue nvme_wlatch_set caller under agxcore/ was not rejected" >&2; l7=0; }
    cp "$tmp/s1/obslot_boot.c" "$tmp/s3/obslot_boot.c"; printf 'void obslot_boot_latch2(const struct med_window *w)\n{\n    nvme_wlatch_set(w, 0);\n}\n' >>"$tmp/s3/obslot_boot.c"
    rule7a "$tmp/s3" 2>/dev/null && { echo "self-test: two nvme_wlatch_set callers were not rejected" >&2; l7=0; }
    mkdir -p "$tmp/s5" && cp "$src/nvme_wlatch.c" "$src/nvme_wlatch.h" "$tmp/s5/"
    rule7a "$tmp/s5" 2>/dev/null || { echo "self-test: zero callers without exact were rejected" >&2; l7=0; }
    rule7a "$tmp/s5" exact 2>/dev/null && { echo "self-test: zero nvme_wlatch_set callers passed the exact rule" >&2; l7=0; }
    rule7a "$tmp/s1" exact 2>/dev/null || { echo "self-test: obslot_boot_latch as the one caller was rejected by the exact rule" >&2; l7=0; }
    sed 's/if (!nvme_wlatch_allows(/if (!nvme_latch_nothing(/' "$src/nvme.c" >"$tmp/nvme_nolatch.c"
    rule7b "$tmp/nvme_nolatch.c" nvme_hw_submit 2>/dev/null && { echo "self-test: nvme_hw_submit without the latch call was not rejected" >&2; l7=0; }
    rule7b "$tmp/nvme_nolatch.c" nvme_exec_command 2>/dev/null && { echo "self-test: nvme_exec_command without the latch call was not rejected" >&2; l7=0; }
    sed 's/if (!nvme_wlatch_allows(/if (0 \&\& !nvme_wlatch_allows(/' "$src/nvme.c" >"$tmp/nvme_off.c"
    rule7b "$tmp/nvme_off.c" nvme_hw_submit 2>/dev/null && { echo "self-test: a disabled latch call was not rejected" >&2; l7=0; }
    printf 'void evil(void) { nvme_wlatch_st.state = 2; }\n' >"$tmp/s4/evil.c"
    rule7c "$tmp/s4" 2>/dev/null && { echo "self-test: a foreign store to the latch storage was not rejected" >&2; l7=0; }
    [ "$l7" = 1 ] && ok=$((ok + 1))
    echo "self-test: $ok/11 fail as expected"
    [ "$ok" = 11 ]
}
walked=0
selftest || failed "self-test"
walked=0

rule1 "$elf" || failed "rule 1"
rule2 "$elf" || failed "rule 2"

nobj=0
mapfile -t allc < <(ob_files "$root/openboot/src" '*.c')
printf '%s\n' "${allc[@]}" | ob_unique_basenames || failed "rule 3: a source file name occurs twice in openboot/src"
ob_scan_count check_nvme_nowrite src-c "${#allc[@]}"
mapfile -t srcs < <(grep -lE '#[ \t]*include[ \t]+"(nvme|vans_regs)\.h"' "${allc[@]}" 2>/dev/null)
[ "${#srcs[@]}" -gt 0 ] || failed "rule 3: no source includes nvme.h"
for c in "${srcs[@]}"; do
    n=$(basename "$c")
    # the make target of a file in a soc/<soc>/ directory carries that directory
    scratch_obj "${c#"$root"/openboot/src/}" "$tmp/${n%.c}.o"; rc=$?
    if [ "$rc" != 0 ]; then failed "rule 3: cannot build $n"; continue; fi
    nobj=$((nobj + 1))
    rule3 "$tmp/${n%.c}.o" || failed "rule 3 $n"
done

shopt -s nullglob
mapfile -t medc < <(ob_files "$root/openboot/src" 'nvme_med*.c')
for f in "$root"/openboot/src/nvme.c "${medc[@]}" "$root"/openboot/src/lifeline.c "$root"/openboot/src/lifeline_exfat.c "$dxe"; do
    [ -f "$f" ] || { failed "rule 4: no $f"; continue; }
    rule4 "$f" || failed "rule 4 $(basename "$f")"
    rule4e "$f" || failed "rule 4e $(basename "$f")"
done

rule4c "$root/openboot/src/nvme.c" nvme_hw_submit || failed "rule 4c nvme_hw_submit"
rule4c "$root/openboot/src/nvme.c" nvme_exec_command || failed "rule 4c nvme_exec_command"
rule6 "$root/openboot/src/nvme.c" || failed "rule 6"
rule4d "$root/openboot/src/nvme.c" "$root/openboot/src/nvme_tcb.c" || failed "rule 4d"
rule7a "$root/openboot/src" exact || failed "rule 7a"
rule7b "$root/openboot/src/nvme.c" nvme_exec_command || failed "rule 7b nvme_exec_command"
rule7b "$root/openboot/src/nvme.c" nvme_hw_submit || failed "rule 7b nvme_hw_submit"
rule7c "$root/openboot/src" || failed "rule 7c"

if [ "$fail" = 1 ]; then echo "check_nvme_nowrite: FAIL $reason"; exit 1; fi
echo "check_nvme_nowrite: PASS ($nobj objects, $walked sections walked)"
