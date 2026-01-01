#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The image layout, layout 2 ("big layout", 2026-11-20). Every number comes from the ELF's symbols (openboot-raw.ld, tools/tso-kc/openboot-nobx-kc.ld) and from
# openboot/src/fdpkg.h / sideload.h, read with sed, so the linker scripts, the C headers and this check cannot drift apart. The only constants here are the
# hardware's: the chainload hole and the installed-mode slide numbers.
#
# The chainload hole. m1n1's chainload stub copies openboot.bin over everything iBoot placed behind the first-stage loader (docs/chainload.md, "What the
# image lies on"). On the M5 Pro those are, as image offsets: BootArgs 0xbf8000 (one page) and three WFI pages 0xbfc000..0xc08000. An image whose debug core's
# reset stack reached into the first WFI page never brought the debug core up ("no KIS node", 7 of 7 boots). The hole is those pages plus one margin page:
# HOLE 0xbf8000..0xc0c000. It is a property of the first stage and the firmware, not of this image: a larger image does not move it.
#
# legacy mode (IMAGE_LAYOUT_MODE unset or `legacy`): the raw ELF (build/openboot-raw.elf), which openboot/Makefile checks after every link.
#  1. No sized symbol of the ELF overlaps HOLE (no exception: since layout 2 the hole holds only the .chainload_hole pad).
#  2. The pad covers HOLE: _chainload_hole_lo <= 0xbf8000 and _chainload_hole_hi >= 0xc0c000; everything file-backed ends below it (_low_end <=
#     _chainload_hole_lo) and .bss starts above it (_bss_start >= _chainload_hole_hi).
#  3. secondary_stacks (all 32 slots) lies inside [_bss_start, _bss_end): no stack of any CPU can be on the hole.
#  4. _end - _base is OB_IMAGE_SPAN (fdpkg.h) and .bss ends at or below _stack_top_el3.
#  5. Headroom: low-slack (_chainload_hole_lo - _low_end: room for text + rodata + rela + data) and bss-slack (_stack_top_el3 - _bss_end) are each at
#     least HEADROOM_MIN (64 KiB; IMAGE_LAYOUT_HEADROOM_MIN overrides). A build with less is refused with the numbers, so growth is a visible decision.
#  Final line: `check_image_layout: PASS span=0x.. hole=0x..-0x.. low-end=0x.. low-slack=N bss=0x..-0x.. bss-slack=N ss=0x..`.
#
# kc mode (IMAGE_LAYOUT_MODE=kc IMAGE_LAYOUT_ELF=<build/tso-kc/openboot-nobx-kc.elf> [IMAGE_LAYOUT_OBJ=<openboot-nobx-kc.macho>]): the kernel-collection object
# (tools/tso-kc/link-kc.sh runs it). No chainload hole applies: iBoot loads a KC itself and puts its blobs behind it.
#  1. __TEXT_EXEC starts at SL_KC_TEXT_EXEC_OFF and is SL_KC_TEXT_SIZE bytes (sideload.h: an installed KC and every image sideloaded into it share both).
#  2. The FD package lies at OB_KC_PAYLOAD_OFF and the file ends at OB_KC_OBJECT_SIZE (fdpkg.h); the object, when named, is OB_KC_OBJECT_SIZE bytes.
#  3. Headroom: rodata-slack (SL_KC_TEXT_EXEC_OFF - _hdr_end), text-slack (text end - _text_used_end), data-slack (OB_KC_PAYLOAD_OFF - _kc_stacks_end), each
#     at least HEADROOM_MIN.
#  Final line: `check_image_layout: PASS mode=kc object=0x.. rodata-slack=N text-slack=N data-slack=N`.
#
# installed mode (IMAGE_LAYOUT_MODE=installed IMAGE_LAYOUT_OBJ=<openboot-full.bin>): the raw boot object (openboot.bin + 16 KiB package header + 8 MiB FD).
# The objects are always one size, so a slide of one in place can never move the two fixed regions:
#  1. the file is OB_OBJECT_SIZE bytes and bytes OB_IMAGE_SPAN..+8 are OBFDPKG1.
#  2. _end - _base of the ELF is OB_IMAGE_SPAN.
#  3. LIMIT = ISLAND_LO + SLIDE_MAX + the larger of OB_OBJECT_SIZE and OB_KC_OBJECT_SIZE (either may be the installed object) + IBOOT_TAIL + HEAP_MAX is
#     at or below the base of the DBG region and of the lifeline region (bounce buffer, LIFELINE_LOG_BASE - LIFELINE_LOG_SIZE), read with sed from
#     dbg_region.h and lifeline.h, and both regions end at or below 0x10060000000 (the end of the legacy window, which the heap already skips).
#  Final line: `check_image_layout: PASS mode=installed object=0x.. kc=0x.. limit=0x.. dbg=0x.. margin=N`.
#
# Every mode: self-tests first (planted layouts that must fail, one good layout that must pass). `check_image_layout: FAIL <reason>` or, legacy mode only,
# `check_image_layout: SKIP <why>` (FAIL with IMAGE_LAYOUT_GATE=1; installed and kc mode never skip).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ELF=${IMAGE_LAYOUT_ELF:-$HERE/../../openboot/build/openboot-raw.elf}
NM=${NM:-llvm-nm}
SRC=$HERE/../../openboot/src
FDPKG_H=$SRC/fdpkg.h; SL_H=$SRC/sideload.h; DBG_H=$SRC/dbg/dbg_region.h; LL_H=$SRC/lifeline.h; M5_H=$HERE/j716s_layout.h
HOLE_LO=$((0xbf8000)); HOLE_HI=$((0xc0c000)); HEADROOM_MIN=${IMAGE_LAYOUT_HEADROOM_MIN:-65536}
OBJ_MAGIC=OBFDPKG1
ISLAND_LO=$((0x10004000000)); SLIDE_MAX=$((0x4000000)); IBOOT_TAIL=$((0x738000)); HEAP_MAX=$((0x10000000)); WINDOW_END=$((0x10060000000))

MODE=${IMAGE_LAYOUT_MODE:-legacy}
case "$MODE" in legacy | installed | kc) ;; *) echo "check_image_layout: FAIL unknown IMAGE_LAYOUT_MODE '$MODE' (legacy, installed or kc)"; exit 1 ;; esac

# installed and kc mode never skip: a missing tool or image would end with rc 0 and the rules never evaluated
skip() { if [ "$MODE" != legacy ]; then echo "check_image_layout: FAIL $1 ($MODE mode does not skip)"; exit 1; fi; if [ -n "${IMAGE_LAYOUT_GATE:-}" ]; then echo "check_image_layout: FAIL $1"; exit 1; fi; echo "check_image_layout: SKIP $1"; exit 0; }

# <header> <macro>: the value of `#define <macro> 0x...`, empty when absent
hdr_val() { sed -n "s/^#define $2[[:space:]][[:space:]]*\(0x[0-9a-fA-F]*\).*/\1/p" "$1" | head -1; }
need() { [ -n "$2" ] || { echo "check_image_layout: FAIL $1 not found in the headers"; exit 1; }; }
SPAN=$(hdr_val "$FDPKG_H" OB_IMAGE_SPAN); need OB_IMAGE_SPAN "$SPAN"
OBJ_SIZE=$(hdr_val "$FDPKG_H" OB_OBJECT_SIZE); need OB_OBJECT_SIZE "$OBJ_SIZE"
KC_SIZE=$(hdr_val "$FDPKG_H" OB_KC_OBJECT_SIZE); need OB_KC_OBJECT_SIZE "$KC_SIZE"
KC_PAYLOAD=$(hdr_val "$FDPKG_H" OB_KC_PAYLOAD_OFF); need OB_KC_PAYLOAD_OFF "$KC_PAYLOAD"
KC_TEXT_OFF=$(hdr_val "$SL_H" SL_KC_TEXT_EXEC_OFF); need SL_KC_TEXT_EXEC_OFF "$KC_TEXT_OFF"
KC_TEXT_SIZE=$(hdr_val "$SL_H" SL_KC_TEXT_SIZE); need SL_KC_TEXT_SIZE "$KC_TEXT_SIZE"
SPAN=$((SPAN)); OBJ_SIZE=$((OBJ_SIZE)); KC_SIZE=$((KC_SIZE)); KC_PAYLOAD=$((KC_PAYLOAD)); KC_TEXT_OFF=$((KC_TEXT_OFF)); KC_TEXT_SIZE=$((KC_TEXT_SIZE))
[ $OBJ_SIZE -eq $((SPAN + 0x844000)) ] || { echo "check_image_layout: FAIL OB_OBJECT_SIZE is not OB_IMAGE_SPAN + the 16 KiB header + the 256 KiB slot + the 8 MiB FD"; exit 1; }
[ $KC_PAYLOAD -eq $((KC_SIZE - 0x848000)) ] || { echo "check_image_layout: FAIL OB_KC_PAYLOAD_OFF does not end the package at the __LINKEDIT page"; exit 1; }

# stdin: `llvm-nm -n -S` text of a raw ELF. stdout: one verdict line. Exit status 0 = PASS.
verdict() {
  awk -v lo=$HOLE_LO -v hi=$HOLE_HI -v span=$SPAN -v hmin=$HEADROOM_MIN '
    function hex(s,   i, c, v) { v = 0; s = tolower(s); for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", substr(s, i, 1)); if (!c) return -1; v = v * 16 + c - 1 } return v }
    NF == 3 { v[$3] = hex($1); has[$3] = 1 }
    NF == 4 { a = hex($1); s = hex($2); n = $4; v[n] = a; has[n] = 1
      if (n == "secondary_stacks") sssz = s
      if (s > 0 && a < hi && a + s > lo && bad == "") bad = sprintf("%s (0x%x, 0x%x bytes) lies on the chainload hole 0x%x..0x%x", n, a, s, lo, hi) }
    END {
      split("_base _end _low_end _chainload_hole_lo _chainload_hole_hi _bss_start _bss_end _stack_top_el3 secondary_stacks", req, " ")
      for (i in req) if (!has[req[i]]) { print "check_image_layout: FAIL " req[i] " not in the image"; exit 1 }
      b = v["_base"]; ss = v["secondary_stacks"] - b; bs = v["_bss_start"] - b; be = v["_bss_end"] - b; le = v["_low_end"] - b
      hl = v["_chainload_hole_lo"] - b; hh = v["_chainload_hole_hi"] - b; st = v["_stack_top_el3"] - b
      if (bad != "") { print "check_image_layout: FAIL " bad; exit 1 }
      if (hl > lo || hh < hi) { printf "check_image_layout: FAIL the pad 0x%x..0x%x does not cover the chainload hole 0x%x..0x%x\n", hl, hh, lo, hi; exit 1 }
      if (le > hl) { printf "check_image_layout: FAIL the file-backed part ends at 0x%x, on the pad at 0x%x\n", le, hl; exit 1 }
      if (bs < hh) { printf "check_image_layout: FAIL .bss starts at 0x%x, below the end of the pad 0x%x\n", bs, hh; exit 1 }
      if (ss < bs || ss + sssz > be) { printf "check_image_layout: FAIL secondary_stacks 0x%x..0x%x is not inside .bss 0x%x..0x%x\n", ss, ss + sssz, bs, be; exit 1 }
      if (v["_end"] - b != span) { printf "check_image_layout: FAIL image span 0x%x, not 0x%x (OB_IMAGE_SPAN)\n", v["_end"] - b, span; exit 1 }
      if (be > st) { printf "check_image_layout: FAIL .bss ends at 0x%x, above the EL3 stack at 0x%x\n", be, st; exit 1 }
      if (hl - le < hmin || st - be < hmin) {
        printf "check_image_layout: FAIL headroom below %d bytes: low-slack=%d bss-slack=%d (low-end=0x%x _bss_end=0x%x)\n", hmin, hl - le, st - be, le, be; exit 1 }
      printf "check_image_layout: PASS span=0x%x hole=0x%x-0x%x low-end=0x%x low-slack=%d bss=0x%x-0x%x bss-slack=%d ss=0x%x\n", span, hl, hh, le, hl - le, bs, be, st - be, ss
    }'
}

# stdin: `llvm-nm -n -S` text of a KC ELF. stdout: one verdict line. Exit status 0 = PASS.
kc_verdict() {
  awk -v toff=$KC_TEXT_OFF -v tsz=$KC_TEXT_SIZE -v poff=$KC_PAYLOAD -v osz=$KC_SIZE -v hmin=$HEADROOM_MIN '
    function hex(s,   i, c, v) { v = 0; s = tolower(s); for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", substr(s, i, 1)); if (!c) return -1; v = v * 16 + c - 1 } return v }
    NF >= 3 { v[$NF] = hex($1); has[$NF] = 1 }
    END {
      split("_base _hdr_end _text_start _text_size _text_used_end _kc_stacks_end _payload_start _file_image_end", req, " ")
      for (i in req) if (!has[req[i]]) { print "check_image_layout: FAIL " req[i] " not in the KC image"; exit 1 }
      b = v["_base"]; to = v["_text_start"] - b; ts = v["_text_size"]; he = v["_hdr_end"] - b; tu = v["_text_used_end"] - b
      ke = v["_kc_stacks_end"] - b; ps = v["_payload_start"] - b; fe = v["_file_image_end"] - b
      if (to != toff) { printf "check_image_layout: FAIL __TEXT_EXEC at 0x%x, not 0x%x (SL_KC_TEXT_EXEC_OFF)\n", to, toff; exit 1 }
      if (ts != tsz) { printf "check_image_layout: FAIL __TEXT_EXEC is 0x%x bytes, not 0x%x (SL_KC_TEXT_SIZE)\n", ts, tsz; exit 1 }
      if (ps != poff) { printf "check_image_layout: FAIL the FD package at 0x%x, not 0x%x (OB_KC_PAYLOAD_OFF)\n", ps, poff; exit 1 }
      if (fe != osz) { printf "check_image_layout: FAIL the KC file ends at 0x%x, not 0x%x (OB_KC_OBJECT_SIZE)\n", fe, osz; exit 1 }
      if (he > toff || tu > toff + tsz || ke > poff) { printf "check_image_layout: FAIL a KC area overflows: _hdr_end=0x%x _text_used_end=0x%x _kc_stacks_end=0x%x\n", he, tu, ke; exit 1 }
      if (toff - he < hmin || toff + tsz - tu < hmin || poff - ke < hmin) {
        printf "check_image_layout: FAIL headroom below %d bytes: rodata-slack=%d text-slack=%d data-slack=%d\n", hmin, toff - he, toff + tsz - tu, poff - ke; exit 1 }
      printf "check_image_layout: PASS mode=kc object=0x%x rodata-slack=%d text-slack=%d data-slack=%d\n", osz, toff - he, toff + tsz - tu, poff - ke
    }'
}

# <object>: rule 1 of installed mode. Prints the FAIL line and returns 1, or returns 0 silently.
installed_object() {
  local size magic
  size=$(wc -c < "$1" 2> /dev/null) || { echo "check_image_layout: FAIL cannot read the object $1"; return 1; }
  size=$((size + 0))
  [ "$size" -eq "$OBJ_SIZE" ] || { printf 'check_image_layout: FAIL object is %d bytes (0x%x), not 0x%x\n' "$size" "$size" "$OBJ_SIZE"; return 1; }
  magic=$(tail -c +$((SPAN + 1)) "$1" | head -c 8 | tr -d "\\0")
  [ "$magic" = "$OBJ_MAGIC" ] || { echo "check_image_layout: FAIL no $OBJ_MAGIC at 0x$(printf '%x' $SPAN) of the object"; return 1; }
}

# <object> <dbg_region.h> <lifeline.h> <fdpkg.h> [j716s_layout.h: where the M5 Pro base values are read from]; stdin: `llvm-nm -n -S` text. Rules 1-3, one verdict line. Exit status 0 = PASS.
installed_verdict() {
  local obj=$1 dbgh=$2 llh=$3 fh=$4 m5h=${5:-$M5_H} base end dbg dbg_sz ll ll_sz limit omax kc
  installed_object "$obj" || return 1
  read -r base end < <(awk '$NF == "_base" { b = $1 } $NF == "_end" { e = $1 } END { print b, e }')
  [ -n "$base" ] && [ -n "$end" ] || { echo "check_image_layout: FAIL _base or _end not in the image"; return 1; }
  [ $((0x$end - 0x$base)) -eq "$SPAN" ] || { printf 'check_image_layout: FAIL image span 0x%x, not 0x%x\n' $((0x$end - 0x$base)) "$SPAN"; return 1; }
  dbg=$(hdr_val "$m5h" M5_DBG_REGION_BASE); dbg_sz=$(hdr_val "$dbgh" DBG_REGION_SIZE)
  ll=$(hdr_val "$m5h" M5_LIFELINE_LOG_BASE); ll_sz=$(hdr_val "$llh" LIFELINE_LOG_SIZE)
  kc=$(hdr_val "$fh" OB_KC_OBJECT_SIZE)
  [ -n "$dbg" ] && [ -n "$dbg_sz" ] && [ -n "$ll" ] && [ -n "$ll_sz" ] && [ -n "$kc" ] || { echo "check_image_layout: FAIL region constants not found in $dbgh, $m5h, $llh or $fh"; return 1; }
  omax=$OBJ_SIZE; [ $((kc)) -gt $omax ] && omax=$((kc))
  limit=$((ISLAND_LO + SLIDE_MAX + omax + IBOOT_TAIL + HEAP_MAX))
  [ $((dbg)) -ge $limit ] || { printf 'check_image_layout: FAIL M5_DBG_REGION_BASE 0x%x is below the slide limit 0x%x\n' $((dbg)) $limit; return 1; }
  [ $((ll - ll_sz)) -ge $limit ] || { printf 'check_image_layout: FAIL the lifeline region 0x%x is below the slide limit 0x%x\n' $((ll - ll_sz)) $limit; return 1; }
  [ $((dbg + dbg_sz)) -le "$WINDOW_END" ] && [ $((ll + ll_sz)) -le "$WINDOW_END" ] ||
    { printf 'check_image_layout: FAIL a fixed region ends above 0x%x\n' "$WINDOW_END"; return 1; }
  printf 'check_image_layout: PASS mode=installed object=0x%x kc=0x%x limit=0x%x dbg=0x%x margin=%d\n' "$OBJ_SIZE" $((kc)) $limit $((dbg)) $((dbg - limit))
}

command -v "$NM" > /dev/null 2>&1 || skip "$NM not found"

# self-test, legacy: the checker must refuse each planted layout (a layout-2 raw image with the GPU trunk's .bss, 2026-11-20)
h8() { printf '%016x' "$1"; }
good="$(h8 0) T _base
$(h8 0x2a0000) D _low_end
$(h8 0xbf8000) B _chainload_hole_lo
$(h8 0xc0c000) B _chainload_hole_hi
$(h8 0xc10000) B _bss_start
$(h8 0x1438000) $(h8 0x200000) B secondary_stacks
$(h8 0x1638000) $(h8 0x1000) B dummy_stack
$(h8 0x17ab5a8) B _bss_end
$(h8 0x1fd0000) D _stack_top_el3
$(h8 0x2000000) D _end"
USER_HEADROOM_MIN=$HEADROOM_MIN; HEADROOM_MIN=65536   # the planted layouts are built for the stated minimum, whatever the build asks for
USER_SPAN=$SPAN; SPAN=$((0x2000000))                 # and for the layout-2 span
echo "$good" | verdict > /dev/null || { echo "check_image_layout: FAIL self-test: the good layout is refused: $(echo "$good" | verdict)"; exit 1; }
plant() { # <name> <nm text>
  if echo "$2" | verdict > /dev/null; then echo "check_image_layout: FAIL self-test: planted $1 passes"; exit 1; fi
}
sub() { echo "$good" | sed "s/^$(h8 $1) \(.* \)$2\$/$(h8 $3) \1$2/"; }   # <old addr> <name> <new addr>: move one symbol
plant "symbol in the hole" "$(echo "$good"; echo "$(h8 0xbfc000) $(h8 0x40) b planted")"
plant "symbol straddling the hole's start" "$(echo "$good"; echo "$(h8 0xbf7000) $(h8 0x2000) d planted")"
plant "secondary_stacks on the hole (layout 1's place, the layout that did not start)" "$(sub 0x1438000 secondary_stacks 0xae0000)"
plant "secondary_stacks below .bss" "$(sub 0x1438000 secondary_stacks 0xc00000)"
plant "pad that misses the BootArgs page" "$(sub 0xbf8000 _chainload_hole_lo 0xbfc000)"
plant "pad that ends before the margin page" "$(sub 0xc0c000 _chainload_hole_hi 0xc08000)"
plant "file-backed part on the pad" "$(sub 0x2a0000 _low_end 0xbfc000)"
plant ".bss on the pad" "$(sub 0xc10000 _bss_start 0xc08000)"
plant "larger image" "$(sub 0x2000000 _end 0x2010000)"
plant "smaller image (layout 1's span)" "$(sub 0x2000000 _end 0xe00000)"
plant ".bss over the EL3 stack" "$(sub 0x17ab5a8 _bss_end 0x1fd0008)"
plant "low-slack 65535" "$(sub 0x2a0000 _low_end 0xbe8001)"
plant "bss-slack 65535" "$(sub 0x17ab5a8 _bss_end 0x1fc0001)"
plant "no _low_end" "$(echo "$good" | grep -v ' _low_end$')"
sub 0x17ab5a8 _bss_end 0x1fc0000 | verdict > /dev/null || { echo "check_image_layout: FAIL self-test: a bss slack of exactly the minimum is refused"; exit 1; }

# self-test, kc: a layout-3 KC with the GPU trunk's sizes
kgood="$(h8 0) R _base
$(h8 0x124000) R _hdr_end
$(h8 0x800000) R _text_start
$(h8 0x400000) A _text_size
$(h8 0x904000) T _text_used_end
$(h8 0x1490000) B _kc_stacks_end
$(h8 0x27b8000) B _payload_start
$(h8 0x3000000) R _file_image_end"
USER_KC="$KC_TEXT_OFF $KC_TEXT_SIZE $KC_PAYLOAD $KC_SIZE"; KC_TEXT_OFF=$((0x800000)); KC_TEXT_SIZE=$((0x400000)); KC_PAYLOAD=$((0x27b8000)); KC_SIZE=$((0x3000000))
echo "$kgood" | kc_verdict > /dev/null || { echo "check_image_layout: FAIL self-test: the good KC is refused: $(echo "$kgood" | kc_verdict)"; exit 1; }
kplant() { # <name> <old addr> <symbol> <new addr>
  if echo "$kgood" | sed "s/^$(h8 $2) \(.* \)$3\$/$(h8 $4) \1$3/" | kc_verdict > /dev/null; then echo "check_image_layout: FAIL self-test: planted KC $1 passes"; exit 1; fi
}
kplant "with layout 1's text offset" 0x800000 _text_start 0x200000
kplant "with a text of layout 1's minimum size" 0x400000 _text_size 0x100000
kplant "with rodata over the text offset" 0x124000 _hdr_end 0x804000
kplant "with code past KC_TEXT_SIZE" 0x904000 _text_used_end 0xc04000
kplant "with data into the payload" 0x1490000 _kc_stacks_end 0x27bc000
kplant "with the payload elsewhere" 0x27b8000 _payload_start 0x27f8000
kplant "of layout 1's size" 0x3000000 _file_image_end 0x1700000
kplant "with a data slack of 65535" 0x1490000 _kc_stacks_end 0x27a8001
read -r KC_TEXT_OFF KC_TEXT_SIZE KC_PAYLOAD KC_SIZE <<< "$USER_KC"
HEADROOM_MIN=$USER_HEADROOM_MIN; SPAN=$USER_SPAN

# self-test, installed: the same planted-input discipline, with a scratch object and header copies
st=$(mktemp -d) && [ -n "$st" ] && [ -d "$st" ] || { echo "check_image_layout: FAIL mktemp -d failed"; exit 1; }
trap 'rm -rf "$st"' EXIT
truncate -s $OBJ_SIZE "$st/good.obj" || { echo "check_image_layout: FAIL cannot create the scratch object"; exit 1; }
printf %s "$OBJ_MAGIC" | dd of="$st/good.obj" bs=1 seek=$SPAN conv=notrunc 2> /dev/null
ielf="$(h8 0) T _base
$(h8 $SPAN) D _end"
echo "$ielf" | installed_verdict "$st/good.obj" "$DBG_H" "$LL_H" "$FDPKG_H" > /dev/null || { echo "check_image_layout: FAIL self-test: the good installed object is refused: $(echo "$ielf" | installed_verdict "$st/good.obj" "$DBG_H" "$LL_H" "$FDPKG_H")"; exit 1; }
iplant() { # <name> <object> <dbg_region.h> <fdpkg.h> [j716s_layout.h]
  if echo "$ielf" | installed_verdict "$2" "$3" "$LL_H" "$4" "${5:-$M5_H}" > /dev/null; then echo "check_image_layout: FAIL self-test: planted $1 passes"; exit 1; fi
}
truncate -s $((OBJ_SIZE - 1)) "$st/short.obj"
truncate -s $OBJ_SIZE "$st/nomagic.obj"
truncate -s $((0x1604000)) "$st/layout1.obj"; printf %s "$OBJ_MAGIC" | dd of="$st/layout1.obj" bs=1 seek=$((0xe00000)) conv=notrunc 2> /dev/null
sed 's/^\(#define M5_DBG_REGION_BASE[[:space:]]*\)0x[0-9a-fA-F]*/\10x10007a00000/' "$M5_H" > "$st/old_j716s_layout.h"
sed 's/^\(#define OB_KC_OBJECT_SIZE[[:space:]]*\)0x[0-9a-fA-F]*/\10x10000000/' "$FDPKG_H" > "$st/huge_fdpkg.h"
iplant "short object" "$st/short.obj" "$DBG_H" "$FDPKG_H"
iplant "object without the package magic" "$st/nomagic.obj" "$DBG_H" "$FDPKG_H"
iplant "layout-1 object (0x1604000)" "$st/layout1.obj" "$DBG_H" "$FDPKG_H"
iplant "M5_DBG_REGION_BASE 0x10007a00000 (below the slide limit)" "$st/good.obj" "$DBG_H" "$FDPKG_H" "$st/old_j716s_layout.h"
iplant "a 256 MiB KC object (its slide limit passes the DBG region)" "$st/good.obj" "$DBG_H" "$st/huge_fdpkg.h"

if [ "$MODE" = installed ]; then
  obj=${IMAGE_LAYOUT_OBJ:-}
  [ -n "$obj" ] || { echo "check_image_layout: FAIL IMAGE_LAYOUT_MODE=installed needs IMAGE_LAYOUT_OBJ"; exit 1; }
  installed_object "$obj" || exit 1
  [ -f "$ELF" ] || skip "no image at $ELF"
  "$NM" -n -S "$ELF" | installed_verdict "$obj" "$DBG_H" "$LL_H" "$FDPKG_H"
  exit $?
fi

if [ "$MODE" = kc ]; then
  obj=${IMAGE_LAYOUT_OBJ:-}
  if [ -n "$obj" ]; then
    size=$(wc -c < "$obj" 2> /dev/null) || { echo "check_image_layout: FAIL cannot read the object $obj"; exit 1; }
    [ $((size + 0)) -eq "$KC_SIZE" ] || { printf 'check_image_layout: FAIL the KC object is 0x%x bytes, not 0x%x\n' $((size + 0)) "$KC_SIZE"; exit 1; }
  fi
  [ -f "$ELF" ] || skip "no KC image at $ELF"
  "$NM" -n -S "$ELF" | kc_verdict
  exit $?
fi

[ -f "$ELF" ] || skip "no image at $ELF"
"$NM" -n -S "$ELF" | verdict
