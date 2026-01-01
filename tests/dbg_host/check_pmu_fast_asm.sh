#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The PMU fast path of the EL2 sync vector (el2_guest_asm.S, el2_guest_sync_fast) cannot run on the host. What a disassembly of the object can pin
# is pinned here: the sync vector of the lower-EL AArch64 slot enters the fast path and no other slot does; the register table that
# `br` indexes has 32 entries of 8 bytes, entry n writes guest register n (x0..x3 through the stack slots they were saved in), entry 31
# writes nothing, and every entry ends in the same return; the constants the decode compares against are the ones of el2_pmu_fast.h,
# the C reference model's header. The decode itself is tested in test_el2cfg.c (pmu_fast_decode_equals_the_slow_path_for_every_encoding).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
obj=$root/openboot/build/el2_guest_asm.o
hdr=$root/openboot/src/el2_pmu_fast.h
fail() { echo "check_pmu_fast_asm: FAIL $1"; exit 1; }

command -v llvm-objdump >/dev/null || fail "no llvm-objdump"
make -s --no-print-directory -C "$root/openboot" USE_CLANG=1 build/el2_guest_asm.o >/dev/null 2>&1 || fail "el2_guest_asm.o does not build"
dis=$(llvm-objdump -d --no-show-raw-insn "$obj") || fail "llvm-objdump failed"

# the vector slots: lower_el_sync_vec is `b el2_guest_sync_fast` at slot 8, the other lower-EL slots go to el2_guest_trap
fast=$(awk '/<el2_guest_sync_fast>:/ {print $1}' <<<"$dis" | sed 's/^0*//;s/:$//')
[ -n "$fast" ] || fail "no el2_guest_sync_fast"
nfast=$(grep -c "b[[:space:]]*0x$fast <el2_guest_sync_fast>" <<<"$dis")
[ "$nfast" = 1 ] || fail "the vector table has $nfast branches to el2_guest_sync_fast, want exactly 1 (the lower-EL AArch64 synchronous slot)"

# the table: from the first `str x3, [sp, #0x10]` after the `adr x1`, 32 entries of two instructions
body=$(awk '/<el2_guest_sync_fast>:/ {on=1; next} /<el2_guest_trap>:/ {on=0} on' <<<"$dis" | sed 's/^ *//')
adr=$(grep -m1 -E $'adr\tx1, ' <<<"$body" | sed -E 's/.*adr\tx1, (0x[0-9a-f]+).*/\1/')
[ -n "$adr" ] || fail "no adr of the register table"
tbl=$(awk -v t="${adr#0x}" '{a=$1; sub(/^0+/,"",a); sub(/:$/,"",a)} a==t {on=1} on' <<<"$body" | head -64)
[ "$(wc -l <<<"$tbl")" = 64 ] || fail "the register table is shorter than 64 instructions"
ret=$(sed -n 2p <<<"$tbl" | cut -f2- | sed -E 's/^b[[:space:]]+(0x[0-9a-f]+).*/\1/')
want_str=("[sp, #0x10]" "[sp, #0x18]" "[sp]" "[sp, #0x8]")
for n in $(seq 0 31); do
    first=$(sed -n "$((2 * n + 1))p" <<<"$tbl" | cut -f2-)
    second=$(sed -n "$((2 * n + 2))p" <<<"$tbl" | cut -f2-)
    case $n in
        0|1|2|3) want=$'str\tx3, '"${want_str[$n]}" ;;
        31) want=$'nop' ;;
        *) want=$'mov\tx'"$n, x3" ;;
    esac
    [ "$n" = 31 ] && { [ "$second" = nop ] && grep -qE '^b' <<<"$first" || fail "entry 31 is not a branch and a nop"; } || {
        [ "$first" = "$want" ] || fail "entry $n is '$first', want '$want'"
        grep -qE "^b[[:space:]]+$ret " <<<"$second" || fail "entry $n does not end in the common return ($ret): '$second'"
    }
done
ldp=$(awk '{a=$1; sub(/^0+/,"",a); sub(/:$/,"",a)} a==r {on=1} on' r="${ret#0x}" <<<"$body" | head -3 | cut -f2- | tr '\n' ';')
[ "$ldp" = $'ldp\tx2, x3, [sp], #0x10;ldp\tx0, x1, [sp], #0x10;eret;' ] || fail "the return is '$ldp'"

# the constants of the model's header are the ones the code compares and loads
for def in EL2_PMU_FAST_MOVE_HI12 EL2_PMU_FAST_KEY_PMU_EL0 EL2_PMU_FAST_KEY_PMU_EL1 EL2_PMU_FAST_KEY_PMEV; do
    v=$(awk -v d="$def" '$2 == d {print $3}' "$hdr") || fail "no $def"
    v=$(printf '0x%x' "$((v))")
    grep -qE "cmp[[:space:]]+w0, #$v\$" <<<"$body" || fail "$def ($v) is not compared against in the fast path"
done
v=$(printf '0x%x' "$(($(awk '$2 == "EL2_PMU_FAST_PMCR" {print $3}' "$hdr")))")
grep -qE "mov[[:space:]]+x3, #$v" <<<"$body" || fail "PMCR value $v is not loaded"
v=$(printf '0x%x' "$(($(awk '$2 == "EL2_PMU_FAST_HVC_BASE" {print $3}' "$hdr")))")
grep -qE "sub[[:space:]]+x1, x1, #$v\$" <<<"$body" || fail "HVC base $v is not subtracted"
grep -q $'mrs\tx3, CNTPCT_EL0' <<<"$body" || fail "PMCCNTR does not read CNTPCT_EL0"

# the bounce of a proxy HVC (el2_guest_sync_fast .Lbounce) and the time bound in front of every fast path, pinned instruction by instruction with the
# numbers of the headers: the branch targets are named MISS (pop x2, x3 and take the full path), RET (the common return), TBL (the register table)
gh=$root/openboot/src/el2_guest.h
def() { awk -v d="$2" '$2 == d {print $3}' "$1"; }
hex() { printf '0x%x' "$(($1))"; }
eret=$(hex "$(def "$hdr" EL2_FAST_EC_ERET)"); ef=$(hex "$(def "$gh" EL2_VCPU_ERET_FAST)")
brk=$(hex "$(def "$hdr" EL2_FAST_EC_BRK)"); base=$(hex "$(def "$hdr" EL2_PMU_FAST_HVC_BASE)")
vbar=$(hex "$(def "$hdr" EL2_FV_VBAR)"); slot=$(($(def "$hdr" EL2_FV_SLOT)))
spc=$(hex $((slot + $(def "$hdr" EL2_FV_SLOT_PC)))); skind=$(hex $((slot + $(def "$hdr" EL2_FV_SLOT_KIND)))); sarg=$(hex $((slot + $(def "$hdr" EL2_FV_SLOT_ARG))))
kmrs=$(hex "$(def "$hdr" EL2_FAST_KIND_MRS)"); ksub=$(hex "$(def "$hdr" EL2_FAST_KIND_SUB)")
dl=$(hex "$(def "$gh" EL2_VCPU_FAST_DEADLINE)"); irq=$(hex "$(def "$gh" EL2_VCPU_IRQ_STREAK)")
sf=$(hex "$(def "$gh" EL2_VCPU_SYNC_FAST)"); ff=$(hex "$(def "$gh" EL2_VCPU_FAST_FORCED)")
miss=$(awk '/ldp\tx2, x3, \[sp\], #0x10/ {getline n; if (n ~ /adrp\tx1/) {a=$1; sub(/:$/,"",a); print a; exit}}' <<<"$body")
miss0=$(awk '/ldp\tx2, x3, \[sp\], #0x10/ {getline n; if (n ~ /adrp\tx1/) {split(n, f, " "); a=f[1]; sub(/:$/,"",a); print a; exit}}' <<<"$body")
retl=$(awk '/ldp\tx2, x3, \[sp\], #0x10/ {getline n; if (n ~ /ldp\tx0, x1/) {a=$1; sub(/:$/,"",a); print a; exit}}' <<<"$body")
[ -n "$miss" ] && [ -n "$retl" ] || fail "no miss or return label"
body_n=$(sed -E "s/0x${miss} <[^>]*>/MISS/; s/0x${miss0} <[^>]*>/MISS0/; s/0x${retl} <[^>]*>/RET/; s/0x${adr#0x} <[^>]*>/TBL/; s/0x[0-9a-f]+ <[^>]*>/SYM/; s/[[:space:]]*\/\/.*//" <<<"$body" | cut -f2- | sed -E 's/\t+/ /')
pin() { # the exact run of instructions on stdin must occur in the body
    local want; want=$(cat)
    awk -v want="$want" 'BEGIN {n = split(want, e, "\n")} {l[NR] = $0} END {for (i = 1; i + n - 1 <= NR; i++) {ok = 1; for (j = 1; j <= n; j++) if (l[i + j - 1] != e[j]) {ok = 0; break} if (ok) exit 0} exit 1}' <<<"$body_n" || fail "$1 is not what the model says"
}
pin "the time bound" <<PIN
ldr x1, [x0, #$dl]
mrs x2, CNTPCT_EL0
cmp x2, x1
b.hs SYM
str wzr, [x0, #$irq]
PIN
pin "the forced slow path counter" <<PIN
ldr x1, [x0, #$ff]
add x1, x1, #0x1
str x1, [x0, #$ff]
ldp x2, x3, [sp], #0x10
PIN
pin "the bounce" <<PIN
cmp x0, #$brk
b.eq MISS
adrp x1, SYM
add x1, x1, #0x0
ldar x0, [x1]
cbz x0, MISS
mrs x0, ESR_EL2
and x0, x0, #0xff
sub x0, x0, #$base
ldr x2, [x1, #$vbar]
mrs x3, VBAR_EL12
cmp x3, x2
b.ne MISS
add x2, x2, x0, lsl #7
add x2, x2, #0x4
mrs x3, ELR_EL2
cmp x3, x2
b.ne MISS
add x1, x1, x0, lsl #2
mrs x2, TPIDR_EL2
adrp x3, SYM
add x3, x3, #0x0
ldr x2, [x3, x2, lsl #3]
ldr x3, [x2, #$sf]
add x3, x3, #0x1
str x3, [x2, #$sf]
ldr x0, [x1, #$spc]
ldr w2, [x1, #$skind]
ldr w3, [x1, #$sarg]
msr ELR_EL2, x0
cmp w2, #$kmrs
b.ne SYM
mov w2, w3
mrs x3, SP_EL0
adr x1, TBL
add x1, x1, x2, lsl #3
br x1
cmp w2, #$ksub
b.ne RET
mrs x1, SP_EL1
sub x1, x1, x3
msr SP_EL1, x1
PIN
pin "the ERET entry" <<PIN
mrs x0, ESR_EL2
lsr x1, x0, #26
cmp x1, #$eret
b.eq SYM
PIN
pin "the ERET completion" <<PIN
tbnz w0, #0x1, MISS0
adrp x1, SYM
ldrb w1, [x1]
cbz w1, MISS0
stp x2, x3, [sp, #-0x10]!
mrs x0, TPIDR_EL2
adrp x1, SYM
add x1, x1, #0x0
ldr x0, [x1, x0, lsl #3]
ldr x1, [x0, #$dl]
mrs x2, CNTPCT_EL0
cmp x2, x1
b.hs SYM
PIN
pin "the ERET return" <<PIN
str wzr, [x0, #$irq]
adrp x1, SYM
add x1, x1, #0x0
ldar x1, [x1]
cbz x1, MISS
ldr x1, [x0, #$ef]
add x1, x1, #0x1
str x1, [x0, #$ef]
mrs x0, ELR_EL12
msr ELR_EL2, x0
mrs x0, SPSR_EL12
msr SPSR_EL2, x0
b RET
PIN
echo "check_pmu_fast_asm: PASS"
