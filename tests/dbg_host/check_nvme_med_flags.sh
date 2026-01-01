#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# nvme_med.c must see NVME_NO_WRITE the way the firmware does (from build/dbg_cfg.h through dbg/dbg_config.h, no -D on the command line):
# with the macro in the cfg the info flags are 0, and VANS_INFO_WRITE_ENABLED only with NVME_WRITE_GATE_ID and no NVME_NO_WRITE. Host tests inject -DNVME_NO_WRITE themselves
# and cannot see this. nvme_med_io.c is checked the same way: MED_WRITE_BUILD (WRITE and FLUSH reach the hardware) is 1 only on the same positive marker.
# Usage: check_nvme_med_flags.sh [nvme_med.c path]
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
src=${1:-$root/openboot/src/nvme_med.c}
iosrc=${src%/*}/nvme_med_io.c
cc=${CC:-cc}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
flags_for() { # $1 cfg content, $2 macro to print (default MED_INFO_FLAGS), $3 unit (default $src)
    local macro=${2:-MED_INFO_FLAGS} unit=${3:-$src}
    mkdir -p "$tmp/o/src/dbg" "$tmp/o/build"
    cp "$root/openboot/src/dbg/dbg_config.h" "$tmp/o/src/dbg/"
    cp "$root"/openboot/src/nvme_med.h "$tmp/o/src/" # a header that includes dbg/dbg_config.h must resolve it to the fake tree too
    printf '%s\n' "$1" > "$tmp/o/build/dbg_cfg.h"
    cp "$unit" "$tmp/o/src/unit.c" # a quote include resolves next to the includer first, so the unit sits in the fake tree
    "$cc" -E -dM -I"$tmp/o/src" -I"$root/openboot/src" -I"$root/include" "$tmp/o/src/unit.c" | sed -n "s/^#define $macro //p"
}
want() { # $1 case, $2 got, $3 expected
    [ "$2" = "$3" ] || { echo "check_nvme_med_flags: FAIL $1 gives flags '$2', not $3"; exit 1; }
}
want "NO_WRITE cfg" "$(flags_for '#define NVME_NO_WRITE 1')" 0u
want "cfg without any write switch (fail closed)" "$(flags_for '/* no write switch */')" 0u
want "gate id and NO_WRITE" "$(flags_for '#define NVME_NO_WRITE 1
#define NVME_WRITE_GATE_ID "G9"')" 0u
want "gate id without NO_WRITE" "$(flags_for '#define NVME_WRITE_GATE_ID "G9"')" VANS_INFO_WRITE_ENABLED
wb() { flags_for "$1" MED_WRITE_BUILD "$iosrc"; }
want "io: NO_WRITE cfg" "$(wb '#define NVME_NO_WRITE 1')" 0
want "io: cfg without any write switch (fail closed)" "$(wb '/* no write switch */')" 0
want "io: gate id and NO_WRITE" "$(wb '#define NVME_NO_WRITE 1
#define NVME_WRITE_GATE_ID "G9"')" 0
want "io: gate id without NO_WRITE" "$(wb '#define NVME_WRITE_GATE_ID "G9"')" 1
# the cfg the Makefile really writes, not a hand-written one
real=$(mktemp); make -s -C "$root/openboot" USE_CLANG=1 build/dbg_cfg.h >/dev/null 2>&1 && cat "$root/openboot/build/dbg_cfg.h" > "$real"
grep -q '^#define NVME_NO_WRITE 1$' "$real" || { echo "check_nvme_med_flags: FAIL the real default dbg_cfg.h lacks #define NVME_NO_WRITE 1"; exit 1; }
want "real default cfg" "$(flags_for "$(cat "$real")")" 0u
want "io: real default cfg" "$(wb "$(cat "$real")")" 0
rm -f "$real"
# the GPT validate policy exists only in a write build that names it: MED_GPT (nvme_med.h) as seen from nvme_med_io.c and nvme_med.c
gw() { flags_for "$1" MED_GPT "$iosrc"; }
gf() { flags_for "$1" MED_GPT; } # the same definition (nvme_med.h) seen from nvme_med.c: info flag and the med_gpt_abort stub
want "io: write build with the validate policy" "$(gw '#define NVME_WRITE_GATE_ID "G9"
#define NVME_GPT_VALIDATE')" 1
want "io: validate policy in a NO_WRITE build" "$(gw '#define NVME_NO_WRITE 1
#define NVME_GPT_VALIDATE')" 0
want "io: write build, refuse policy" "$(gw '#define NVME_WRITE_GATE_ID "G9"')" 0
want "GPT-forward flag: write build with the validate policy" "$(gf '#define NVME_WRITE_GATE_ID "G9"
#define NVME_GPT_VALIDATE')" 1
want "GPT-forward flag: validate policy in a NO_WRITE build" "$(gf '#define NVME_NO_WRITE 1
#define NVME_WRITE_GATE_ID "G9"
#define NVME_GPT_VALIDATE')" 0
want "GPT-forward flag: refuse policy" "$(gf '#define NVME_WRITE_GATE_ID "G9"')" 0
# NVME_GPT_POLICY: validate needs a write build (the default is NO_WRITE), anything else than refuse|validate is an error. Dry runs: nothing is built.
out=$(make -n -C "$root/openboot" USE_CLANG=1 NVME_GPT_POLICY=validate 2>&1); rc=$?
{ [ "$rc" != 0 ] && grep -q "NVME_GPT_POLICY=validate needs a write build (maintainer decision)" <<<"$out"; } || { echo "check_nvme_med_flags: FAIL NVME_GPT_POLICY=validate in a NO_WRITE build is not refused"; exit 1; }
out=$(make -n -C "$root/openboot" USE_CLANG=1 NVME_GPT_POLICY=bogus 2>&1); rc=$?
{ [ "$rc" != 0 ] && grep -q "NVME_GPT_POLICY must be refuse or validate" <<<"$out"; } || { echo "check_nvme_med_flags: FAIL NVME_GPT_POLICY=bogus is not refused"; exit 1; }
# NVME_REHEARSAL: a NO_WRITE image that needs the mediator. Dry runs; NVME_NO_WRITE=2 stands for "not the no-write default" so no write switch is ever named.
out=$(make -n -C "$root/openboot" USE_CLANG=1 NVME_REHEARSAL=1 NVME_NO_WRITE=2 NVME_MED=1 2>&1); rc=$?
{ [ "$rc" != 0 ] && grep -q 'NVME_REHEARSAL=1 is a NO_WRITE build' <<<"$out"; } || { echo "check_nvme_med_flags: FAIL NVME_REHEARSAL=1 with a build that is not NO_WRITE is not refused"; exit 1; }
out=$(make -n -C "$root/openboot" USE_CLANG=1 NVME_REHEARSAL=1 2>&1); rc=$?
{ [ "$rc" != 0 ] && grep -q 'NVME_REHEARSAL=1 needs NVME_MED=1' <<<"$out"; } || { echo "check_nvme_med_flags: FAIL NVME_REHEARSAL=1 without NVME_MED=1 is not refused"; exit 1; }
want "io: rehearsal cfg is no write build" "$(wb '#define NVME_NO_WRITE 1
#define NVME_REHEARSAL 1')" 0
# the policy line el2_nvme_med.c prints at prepare: exactly the one for the build's policy (preprocessed, so the build state of openboot/ does not matter;
# DBG_CONFIG_H keeps the firmware's build/dbg_cfg.h out so the command line alone says what the build is)
el2=${iosrc%/*}/el2_nvme_med.c
pol() { "$cc" -E -DDBG_CONFIG_H "$@" -I"$root/openboot/src" -I"$root/include" "$el2" 2>/dev/null | grep -o 'gpt-policy=[a-z]*' | sort | uniq -c | tr -s ' ' | tr '\n' ';'; }
want "policy line, default build" "$(pol -DNVME_NO_WRITE=1)" " 1 gpt-policy=refuse;"
want "policy line, validate write build" "$(pol -DNVME_WRITE_GATE_ID=\"G9\" -DNVME_GPT_VALIDATE)" " 1 gpt-policy=validate;"
# an NVME_MED image in openboot/build/ (whatever built it) names the refuse policy once and never the validate one
img=$root/openboot/build/openboot.bin
if [ -f "$img" ] && grep -aqF 'nvme-med: vans 0x' "$img"; then
    n=$(grep -aoF 'gpt-policy=refuse' "$img" | wc -l)
    [ "$n" = 1 ] || { echo "check_nvme_med_flags: FAIL the image has 'gpt-policy=refuse' $n times, not once"; exit 1; }
    ! grep -aqF 'gpt-policy=validate' "$img" || { echo "check_nvme_med_flags: FAIL the image names the validate policy"; exit 1; }
fi
echo "check_nvme_med_flags: PASS"
