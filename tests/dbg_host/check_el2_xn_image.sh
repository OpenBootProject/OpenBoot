#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# With EL2_DRAM_XN the only DRAM EL2 may execute is [_base, _rodata_end) of the running image (memory.c maps exactly that read-only
# executable and the rest of DRAM execute-never). Every section of the linked raw ELF that carries code (flag X) must therefore lie
# inside it, or the first instruction fetched from it after the MMU comes on is an instruction abort at EL2 and the machine does not
# boot. Also: no executable section may be writable-data-only placed above _rodata_end (.data, .bss, the stacks).
#  Self-test: a planted executable section above _rodata_end must fail, one inside must pass.
# Final line: `check_el2_xn_image: PASS exec=0x..-0x.. map=0x..-0x..`, `FAIL <reason>` or `SKIP <why>` (FAIL with EL2_XN_IMAGE_GATE=1).
# Usage: check_el2_xn_image.sh   (EL2_XN_IMAGE_ELF names another image). openboot/Makefile runs it after every link of
# build/openboot-raw.elf and deletes the bootable artifacts when it fails.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ELF=${EL2_XN_IMAGE_ELF:-$HERE/../../openboot/build/openboot-raw.elf}
NM=${NM:-llvm-nm}
READELF=${READELF:-llvm-readelf}

skip() { if [ -n "${EL2_XN_IMAGE_GATE:-}" ]; then echo "check_el2_xn_image: FAIL $1"; exit 1; fi; echo "check_el2_xn_image: SKIP $1"; exit 0; }

# stdin: first the two symbols as `base=0x.. end=0x..`, then `llvm-readelf -S -W` text. stdout: one verdict line. Exit 0 = PASS.
verdict() {
  awk '
    function hex(s,   i, c, v) { v = 0; s = tolower(s); sub(/^0x/, "", s); for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", substr(s, i, 1)); if (!c) return -1; v = v * 16 + c - 1 } return v }
    NR == 1 { split($1, b, "="); split($2, e, "="); base = hex(b[2]); end = hex(e[2]); next }
    # [Nr] Name Type Address Off Size ES Flg Lk Inf Al : the Flg column is a word of letters before the three numbers; the Nr may be "[ 1]"
    /^ *\[ *[0-9]+\]/ {
      line = $0; sub(/^ *\[ *[0-9]+\] */, "", line); n = split(line, f, " ")
      if (n < 10) next
      name = f[1]; addr = hex(f[3]); size = hex(f[5]); flg = f[7]
      if (flg ~ /X/ && size > 0) {
        nexec++
        if (addr < base || addr + size > end) { bad = sprintf("section %s 0x%x..0x%x is executable but outside the executable map 0x%x..0x%x", name, addr, addr + size, base, end); next }
        if (lo == "" || addr < lo) lo = addr
        if (addr + size > hi) hi = addr + size
      }
    }
    END {
      if (base < 0 || end <= base) { print "check_el2_xn_image: FAIL no _base/_rodata_end"; exit 1 }
      if (bad != "") { print "check_el2_xn_image: FAIL " bad; exit 1 }
      if (!nexec) { print "check_el2_xn_image: FAIL no executable section found"; exit 1 }
      printf "check_el2_xn_image: PASS exec=0x%x-0x%x map=0x%x-0x%x\n", lo, hi, base, end
    }'
}

command -v "$NM" > /dev/null 2>&1 || skip "$NM not found"
command -v "$READELF" > /dev/null 2>&1 || skip "$READELF not found"
[ -f "$ELF" ] || skip "no $ELF"

sec=$("$READELF" -S -W "$ELF") || skip "cannot read $ELF"
syms=$("$NM" "$ELF")
base=$(awk '$3 == "_base" { print $1 }' <<<"$syms")
end=$(awk '$3 == "_rodata_end" { print $1 }' <<<"$syms")
[ -n "$base" ] && [ -n "$end" ] || { echo "check_el2_xn_image: FAIL _base or _rodata_end not in the image"; exit 1; }

# self-test: the real sections with one executable section planted above the map, and one planted inside
bad_out=$( { echo "base=0x$base end=0x$end"; echo "$sec"; echo "  [99] .planted          PROGBITS        0000000000f00000 f00000 000100 00  AX  0   0  4"; } | verdict)
good_out=$( { echo "base=0x$base end=0x$end"; echo "$sec"; echo "  [99] .planted          PROGBITS        0000000000010000 010000 000100 00  AX  0   0  4"; } | verdict)
if grep -q 'FAIL section .planted' <<<"$bad_out" && grep -q PASS <<<"$good_out"; then :; else
    echo "check_el2_xn_image: FAIL self-test (bad: $bad_out; good: $good_out)"; exit 1
fi

out=$( { echo "base=0x$base end=0x$end"; echo "$sec"; } | verdict); rc=$?
echo "$out"
exit $rc
