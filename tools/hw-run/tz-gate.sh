#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tz-gate.sh: the per-boot gate of the SError fix (97faf88, condition C2 of the final review): the console of a boot of an image built from a
# head that contains the fix must show that both memory-controller regions (region-id-2 = the ANS region, region-id-4) left EL2's map and the
# guest's stage 2, and no line that says they did not. The strings are those of openboot/src/mcc.c (mcc_unmap_carveouts_adt) and
# openboot/src/el2_guest.c (tz_unmap) on the fix branch.
#   tz-gate.sh <console.log> [--no-launch] [--xn] [--xn-default]
#     --no-launch: the firmware was never launched (probe run), the `tz-s2:` lines are not required
#     --xn: the image has the EL2 XN merge: region-id-15 (the display DART's tz page) is unmapped too, in EL2's map and in stage 2
#     --xn-default: and the deny set is on (no bisect flag): the exec pool line, the three guard bands (EL2's map and stage 2) and the deny summary
# Prints one `  ok      <what>` / `  NOT OK  <what>` line per check (the format of install-run.sh's condition 4); exit 0 when all are ok.
# Callers decide WHETHER the gate applies (the image's build head contains 97faf88); this script does not look at the image.
con=${1:?usage: tz-gate.sh <console.log> [--no-launch] [--xn] [--xn-default]}; shift
nolaunch=; xn=; xnd=
for a in "$@"; do case "$a" in --no-launch) nolaunch=--no-launch ;; --xn) xn=1 ;; --xn-default) xnd=1 ;; *) echo "tz-gate.sh: unknown option $a" >&2; exit 2 ;; esac; done
bad=0
chk() { if eval "$2"; then echo "  ok      $1"; else echo "  NOT OK  $1"; bad=1; fi; }
if [ ! -s "$con" ]; then echo "  NOT OK  console log $con is missing or empty (the TZ unmap lines cannot be checked)"; exit 1; fi
REQ=('MMU: Unmapping TZ region-id-2 at 0x10bd9a60000..0x10bff260000'
     'MMU: Unmapping TZ region-id-4 at 0x10bc8aa8000..0x10bcaaf0000')
[ "$nolaunch" = --no-launch ] || REQ+=('tz-s2: unmap 0x10bd9a60000 size 0x25800000, 153600 pages'
                                       'tz-s2: unmap 0x10bc8aa8000 size 0x2048000, 8264 pages')
if [ -n "$xn" ]; then
  REQ+=('MMU: Unmapping TZ region-id-15 at 0x10bd15f0000..0x10bd15f4000')
  [ -n "$nolaunch" ] || REQ+=('tz-s2: unmap 0x10bd15f0000 size 0x4000, 4 pages')
fi
if [ -n "$xnd" ]; then
  REQ+=('MMU: EL2 exec pool 0x'
        'MMU: Unmapping the guard band of TZ region-id-2 at 0x10bd9a20000..0x10bd9a60000'
        'MMU: Unmapping the guard band of TZ region-id-4 at 0x10bc8a68000..0x10bc8aa8000'
        'MMU: Unmapping the guard band of TZ region-id-15 at 0x10bd15b0000..0x10bd15f0000'
        'MMU: EL2 deny: ')
  [ -n "$nolaunch" ] || REQ+=('tz-s2: unmap 0x10bd9a20000 size 0x40000, 64 pages (guard band)'
                              'tz-s2: unmap 0x10bc8a68000 size 0x40000, 64 pages (guard band)'
                              'tz-s2: unmap 0x10bd15b0000 size 0x40000, 64 pages (guard band)')
fi
for l in "${REQ[@]}"; do chk "TZ gate: console has '$l'" "grep -aqF '$l' '$con'"; done
for l in 'could NOT unmap' 'bad bounds' 'no region-id' 'no region known' 'no /chosen/carveout-memory-map'; do
  chk "TZ gate: no '$l' line" "! grep -aqF '$l' '$con'"
done
exit $bad
