#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# T24-fix1 guard: the README must not use design amendment ids (U-13..U-16) as README-local ids, and the GFX handoff row must
# keep the D 27.4 / 27.6 split (+0x00 written by SPTM, +0x08 writer UNRESOLVED). Fails on the pre-fix README.
# no pipefail: most checks end in `grep -q`, which exits at the first match and closes the pipe; with pipefail the upstream awk / grep then dies of SIGPIPE (141) on a large input and the whole
# pipeline reads as "no match" (the guard missed a stale phrase, or reported a missing row that is there): check_readme_ids_selftest failed about once in 40 runs. The status of the last command is the answer.
set -eu
f=${1:-$(cd "$(dirname "$0")/../.." && pwd)/win/gpu/agxkmd/README.md}
bad=0
if grep -n 'README-local' "$f" | grep -Eq 'U-1[3-6]'; then echo "check_readme_ids: README-local id collides with design U-13..U-16"; bad=1; fi
grep -q 'irq_roles\|role mapping' "$f" && ! grep -q 'R-1 (README-local' "$f" && { echo "check_readme_ids: R-1 row missing"; bad=1; }
grep -Fq 'its writer is UNRESOLVED (D 27.6)' "$f" || { echo "check_readme_ids: handoff +0x08 writer text missing"; bad=1; }
grep -Fq 'The writer of +0x08 and the slot count stay UNRESOLVED (D 27.6, RTB-FW:822)' "$f" || { echo "check_readme_ids: slot count text missing"; bad=1; }
grep -Fq "The magic's writer and the slot count" "$f" && { echo "check_readme_ids: stale handoff text"; bad=1; }
grep -Fq 'SPTM writes the magic there' "$f" && { echo "check_readme_ids: stale handoff text"; bad=1; }
grep -Eq 'design U-13 .*U-15 .*U-16' "$f" || { echo "check_readme_ids: open design ids sentence missing"; bad=1; }
# AU-README guard: the README and the bring-up header comments follow the branch after the AU1..AU3 amendment tasks.
core="$(cd "$(dirname "$f")" && pwd)/core"
shared="${AGX_SHARED:-$(cd "$(dirname "$0")/../.." && pwd)/shared/agx}"
for t in AU1-1 AU1-2 AU1-3 AU1-4 AU1-5 AU1-6 AU1-7 AU1-8 AU1-9 AU1-10 AU2-1 AU2-2 AU2-3 AU2-4 AU2-5 AU2-6 AU3-1 AU3-2 AU3-3 AU3-4 AU3-5 AU3-6; do
    grep -Fq "| $t |" "$f" || { echo "check_readme_ids: amendment task $t has no row in the run table"; bad=1; }
done
# phrases that were true only before the amendment tasks landed
for stale in 'are not in this tree' 'so the table is zero' 'stay zero (U-12)' 'not implemented in this tree' \
             'The endpoint identity of the buffer requests is UNRESOLVED' 'design-only except the AU tasks' \
             'when the AU1 tasks land' 'tree at 9a33bae plus this file:'; do
    if grep -Fq "$stale" "$f"; then
        # only the dated T24 history block ("## Stream A run 2026-11-11" up to the next "## " heading) may keep its own wording;
        # the AU sections and the unresolved-id table below it are checked like the rest of the file
        if awk '/^## /{skip = ($0 ~ /^## Stream A run 2026-11-11/)} !skip' "$f" | grep -Fq "$stale"; then echo "check_readme_ids: stale text: $stale"; bad=1; fi
    fi
done
grep -Fq '## Amendment run 2026-11-11 (AU1-AU3)' "$f" || { echo "check_readme_ids: amendment run section missing"; bad=1; }
grep -Fq '## UNRESOLVED ids after the amendment tasks' "$f" || { echo "check_readme_ids: UNRESOLVED id table missing"; bad=1; }
# every open id must sit on a table row that names the hw-queue entry (or says none exists)
for id in U-1a U-1b U-1c U-2r U-4b U-4c U-13 U-15 U-15a U-16 U-16f R-09 R-VR3-1 F-10a F-10b F-10c F-10a-D P-05 U-8; do
    awk '/^## UNRESOLVED ids after the amendment tasks/{on=1;next} /^## /{on=0} on' "$f" | grep -E "^\| $id " | grep -Eq 'HWQ-|Q-A|no hw-queue' \
        || { echo "check_readme_ids: id $id has no row naming its hw-queue entry"; bad=1; }
done
# fix1 M-1: the AU tasks changed the armed path after the ASC starts; the text must not claim otherwise
grep -Fq 'added to the armed path only what is PROVEN' "$f" && { echo "check_readme_ids: README claims no armed-path change beyond pre-ASC writes"; bad=1; }
grep -Fq 'none is called from an armed path' "$f" && { echo "check_readme_ids: Layout note says no AU addition is armed"; bad=1; }
grep -Fq 'none of them called from an armed path' "$shared/agx_bringup.h" && { echo "check_readme_ids: agx_bringup.h says no AU addition is armed"; bad=1; }
grep -Fq 'type-4 / type-7 event and fault-record decoders' "$shared/agx_bringup.h" && { echo "check_readme_ids: agx_bringup.h lists the type-4/7 handling as uncalled"; bad=1; }
for a in AU1-7 AU1-8 AU2-2 AU2-3 AU2-4; do
    grep -Fq "armed-path changes after the ASC starts" "$f" && awk '/armed-path changes after the ASC starts/{on=1} on&&n++<8' "$f" | grep -Fq "$a" \
        || { echo "check_readme_ids: README does not name armed-path change $a"; bad=1; }
done
# fix1 M-2: rows must not cite hw-queue entries that do not ask the question
awk '/^## UNRESOLVED ids after the amendment tasks/{on=1;next} /^## /{on=0} on' "$f" | grep -E '^\| R-09 ' | grep -Fq 'HWQ-A14 addendum 2' \
    && { echo "check_readme_ids: R-09 row cites HWQ-A14 addendum 2"; bad=1; }
awk '/^## UNRESOLVED ids after the amendment tasks/{on=1;next} /^## /{on=0} on' "$f" | grep -E '^\| F-10c ' | grep -Fq 'no hw-queue entry for accel+0x6b0' \
    || { echo "check_readme_ids: F-10c row does not say accel+0x6b0 has no hw-queue entry"; bad=1; }
awk '/^## UNRESOLVED ids after the amendment tasks/{on=1;next} /^## /{on=0} on' "$f" | grep -Fq 'HWQ-A19 names two entries' \
    || { echo "check_readme_ids: table preamble does not disclose the HWQ-A19 collision"; bad=1; }
grep -Fq 'agx_chan_auxtab' "$shared/agx_bringup.h" || { echo "check_readme_ids: agx_bringup.h does not name the agx_chan_auxtab step"; bad=1; }
grep -Fq 'fw-regwin' "$shared/agx_bringup.h" || { echo "check_readme_ids: agx_bringup.h lost fw-regwin"; bad=1; }
grep -Fq 'agx_fwring_poll' "$shared/agx_fwring.h" && { echo "check_readme_ids: agx_fwring.h names agx_fwring_poll, which does not exist"; bad=1; }
grep -Fq 'announced set UNRESOLVED' "$shared/agx_rtkit.c" && { echo "check_readme_ids: stale announced-set comment in agx_rtkit.c"; bad=1; }
grep -Fq 'never started.' "$shared/agx_rtkit.h" && { echo "check_readme_ids: agx_rtkit.h says never started"; bad=1; }
grep -Fq 'stale check' "$shared/agx_fwring.h" || { echo "check_readme_ids: agx_fwring.h lacks the recovery-packet stale-check note"; bad=1; }
for stale in 'No call site maps with it' 'is INFERRED (0x005' 'flags INFERRED]' 'descriptor direction of an' ; do
    grep -Fq "$stale" "$shared/agx_uat.h" && { echo "check_readme_ids: stale AU4-3 text in agx_uat.h: $stale"; bad=1; }
done
for stale in '(AGX_UAT_CLASS_FW)' 'FW_MMIO / 0x9 / 0xb' 'A buffer class change is not made on a guess'; do
    grep -Fq "$stale" "$shared/agx_bringup.h" && { echo "check_readme_ids: stale AU4-3 text in agx_bringup.h: $stale"; bad=1; }
done
grep -Fq 'agx_fwinit_res_kext, AU4-3' "$shared/agx_bringup.h" || { echo "check_readme_ids: agx_bringup.h lacks the per-resource class note"; bad=1; }
# FR3-LOWS L-B: the fix rounds and the AU4 round have rows, the build results are recorded, and the stated test count is the sum of its group counts
for t in FR2-M1 FR2-N2 FR2-R1 FR2-TEXT FR2-WB AU4-1 AU4-2 AU4-3 AU4-4 AU4-5 FR3-LOWS FR3-WB; do
    grep -Fq "| $t |" "$f" || { echo "check_readme_ids: round row $t is missing"; bad=1; }
done
grep -Fq '## AU4 round, FR2 and FR3 fix rounds' "$f" || { echo "check_readme_ids: AU4 / fix round section missing"; bad=1; }
grep -Fq '## Build results' "$f" || { echo "check_readme_ids: build results section missing"; bad=1; }
awk '/^## Build results/{on=1;next} /^## /{on=0} on' "$f" | grep -Fq 'SHA-256' || { echo "check_readme_ids: build results lack a SHA-256 record"; bad=1; }
para=$(awk '/^Host suite at the FR3-LOWS README commit/{on=1} on&&/^$/{exit} on' "$f" | tr '\n' ' ')
total=$(printf '%s' "$para" | sed -n 's/.*\*\*\([0-9][0-9]*\) tests in 16 groups\*\*.*/\1/p')
sum=$(printf '%s' "$para" | sed -n 's/.*(\([^)]*\)).*/\1/p' | grep -o '[0-9][0-9]*' | awk '{n += $1} END {print n}')
if [ -z "$total" ] || [ -z "$sum" ] || [ "$total" != "$sum" ]; then echo "check_readme_ids: stated total '$total' is not the sum of the group counts '$sum'"; bad=1; fi
for stale in '461 tests at the AU-README commit; ends with' 'class (a) kept for every firmware buffer' '`agx_bringup` map_fw and `agx_rtkit` still use it' \
             'Firmware buffers map with (a): 0x0080000000000c0b'; do
    grep -Fq "$stale" "$f" && { echo "check_readme_ids: stale text (L-B): $stale"; bad=1; }
done
# A9-TEXT (final-review-5 L-2, L-3): the final-head build is named by the newest WB task, not FR3-WB; every "HWQ-A18 add. 6" in the core names its
# item and the entry (item 3, unk-Q3-r4); the current host-suite paragraph states a total that is the sum of its group counts and is guarded too
grep -Fq 'FR3-WB' "$f" && awk '/^\| FR3-WB /{next} {print}' "$f" | grep -F 'FR3-WB' | grep -Fvq 'task-FR3-WB-report' && { echo "check_readme_ids: README names FR3-WB as the final-head build"; bad=1; }
grep -Fq 'A9-WB' "$f" || { echo "check_readme_ids: README does not name the newest WB task (A9-WB)"; bad=1; }
# every "HWQ-A18 add. 6" / "HWQ-A18 addendum 6" (also across a comment line break) must be followed by " item 3 (unk-Q3-r4" or " item 3, unk-Q3-r4"
if cat "$core"/*.c "$core"/*.h "$shared"/*.c "$shared"/*.h | tr '\n' ' ' | sed 's/ \+\* \+/ /g' | grep -oE 'HWQ-A18 (add\.|addendum) 6[^;]{0,24}' | grep -Ev '^HWQ-A18 (add\.|addendum) 6 item 3 \(unk-Q3-r4|^HWQ-A18 (add\.|addendum) 6 item 3, unk-Q3-r4' | grep -q .; then echo "check_readme_ids: HWQ-A18 add. 6 without item 3 and (unk-Q3-r4) in core/"; bad=1; fi
para9=$(awk '/^Host suite at the A9-TEXT README commit/{on=1} on&&/^$/{exit} on' "$f" | tr '\n' ' ')
total9=$(printf '%s' "$para9" | sed -n 's/.*\*\*\([0-9][0-9]*\) tests in 16 groups\*\*.*/\1/p')
sum9=$(printf '%s' "$para9" | sed -n 's/.*(\([^)]*\)).*/\1/p' | grep -o '[0-9][0-9]*' | awk '{n += $1} END {print n}') || true
if [ -z "$total9" ] || [ "$total9" != "$sum9" ]; then echo "check_readme_ids: A9-TEXT total '$total9' is not the sum of its group counts '$sum9'"; bad=1; fi
[ $bad = 0 ] && echo "check_readme_ids: ok"
exit $bad
