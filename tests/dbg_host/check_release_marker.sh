#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The release profile is positively marked (installer plan 3.6, M2). A write-capable image is the release profile and nothing else: the marker string
# `ob-release-marker: profile=release v1` (openboot/src/ob_profile.c, linked only with OB_PROFILE=release) occurs exactly once in the release image and not at all in a gate
# (compile-time proof) image, so no tool ever has to infer the profile from the absence of a gate id. Facts checked:
#   (1) the Makefile links ob_profile.o only with OB_PROFILE=release (make -n), and refuses NVME_WRITE_GATE, NVME_NO_WRITE=0 outside the release profile and an unknown profile;
#   (2) --release-elf <file>: the marker exactly once; --gate-elf <file>: zero times (a gate image: NVME_NO_WRITE=1, the string `nvme: build NO_WRITE=1`);
#   (2b) the release image carries `ob-lab-hold: 0` once and never `ob-lab-hold: 1` (no unauthenticated USB hold in a published object)
#   (1c, 2c) OB_SIDELOAD_OWN_PIN=1 (owner decision 2026-12-06): the Makefile refuses it outside a release lab object (OB_PROFILE=release OB_LAB_HOLD=1 OB_HOLD=1) and with the shipping flags
#        (OB_HOLD=0, RELEASE=1); the release image never carries `ob-sideload-own-pin: 1`
#   (3) --selftest: the detector itself, on synthetic files (twice, none, mixed-case text).
# Usage: check_release_marker.sh [--release-elf <file>] [--gate-elf <file>] [--selftest]
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
marker='ob-release-marker: profile=release v1'
rel=; gate=; self=0
while [ $# -gt 0 ]; do
    case $1 in
    --release-elf) rel=$2; shift 2 ;;
    --gate-elf) gate=$2; shift 2 ;;
    --selftest) self=1; shift ;;
    *) echo "check_release_marker: unknown argument $1" >&2; exit 2 ;;
    esac
done
fail=0
bad() { echo "check_release_marker: FAIL: $*"; fail=1; }
hold_count() { grep -a -o -F "ob-lab-hold: $2" "$1" | wc -l; }
count() { grep -a -o -F "$marker" "$1" | wc -l; }

mk() { make -C "$root/openboot" -n USE_CLANG=1 "$@" build/openboot.bin 2>&1 || true; }
# (1) the build rules
grep -q "ob_profile.o" <<<"$(mk OB_PROFILE=release NVME_MED=1)" || bad "OB_PROFILE=release does not link ob_profile.o"
grep -q "ob_profile.o" <<<"$(mk NVME_MED=1)" && bad "a gate (default) build links ob_profile.o"
grep -q "NVME_WRITE_GATE is retired" <<<"$(mk NVME_WRITE_GATE=x)" || bad "NVME_WRITE_GATE is not refused with the migration pointer"
grep -q "docs-src/developers/nvme-write-gate-migration.md" <<<"$(mk NVME_WRITE_GATE=x)" || bad "the NVME_WRITE_GATE refusal does not name the migration note"
grep -q "retired (M2)" <<<"$(mk NVME_NO_WRITE=0)" || bad "NVME_NO_WRITE=0 outside the release profile is not refused"
grep -q "OB_PROFILE must be gate or release" <<<"$(mk OB_PROFILE=beta)" || bad "an unknown profile is not refused"
grep -q "cannot be NVME_NO_WRITE=1" <<<"$(mk OB_PROFILE=release NVME_NO_WRITE=1)" || bad "the release profile accepts NVME_NO_WRITE=1"
grep -q "enforces the write latch" <<<"$(mk OB_PROFILE=release NVME_WLATCH=0)" || bad "the release profile accepts a missing write latch"
# (1b) the hold stays out of the release profile (review 2, C1)
grep -q "OB_LAB_HOLD=1" <<<"$(mk OB_PROFILE=release OB_HOLD=1)" || bad "OB_PROFILE=release OB_HOLD=1 is not refused without OB_LAB_HOLD=1"
grep -q "OB_HOLD=1 OB_STANDALONE" <<<"$(mk OB_PROFILE=release)" && bad "the release profile defaults to OB_HOLD=1"
grep -q "OB_HOLD=0 OB_STANDALONE" <<<"$(mk OB_PROFILE=release)" || bad "the release profile does not default to OB_HOLD=0"
grep -q "OB_HOLD=1 OB_STANDALONE" <<<"$(mk OB_PROFILE=release OB_HOLD=1 OB_LAB_HOLD=1)" || bad "a lab object (OB_LAB_HOLD=1) does not build with the hold"
# (1c) the own N1 pin of a sideloaded development image stays out of every shipping build
grep -q "OB_SIDELOAD_OWN_PIN must be 0 or 1" <<<"$(mk OB_SIDELOAD_OWN_PIN=2)" || bad "OB_SIDELOAD_OWN_PIN=2 is not refused"
grep -q "it needs OB_PROFILE=release" <<<"$(mk OB_SIDELOAD_OWN_PIN=1)" || bad "OB_SIDELOAD_OWN_PIN=1 in a gate build is not refused"
grep -q "is a lab object, never sealed or published" <<<"$(mk OB_PROFILE=release OB_SIDELOAD_OWN_PIN=1)" || bad "OB_SIDELOAD_OWN_PIN=1 without the lab hold (build_release_image.sh's flags) is not refused"
grep -q "is a lab object, never sealed or published" <<<"$(mk OB_PROFILE=release OB_HOLD=0 OB_SIDELOAD_OWN_PIN=1)" || bad "OB_SIDELOAD_OWN_PIN=1 with OB_HOLD=0 (ci-build.sh's flags) is not refused"
grep -q "is a lab object, never sealed or published" <<<"$(mk OB_PROFILE=release OB_LAB_HOLD=1 OB_HOLD=0 OB_SIDELOAD_OWN_PIN=1)" || bad "OB_SIDELOAD_OWN_PIN=1 with OB_HOLD=0 is not refused"
grep -q "not allowed in a RELEASE image" <<<"$(mk OB_PROFILE=release OB_LAB_HOLD=1 RELEASE=1 OB_SIDELOAD_OWN_PIN=1)" || bad "OB_SIDELOAD_OWN_PIN=1 with RELEASE=1 is not refused"
grep -q '\*\*\*' <<<"$(mk OB_PROFILE=release OB_LAB_HOLD=1 OB_SIDELOAD_OWN_PIN=1)" && bad "a release lab object with OB_SIDELOAD_OWN_PIN=1 does not build"
# (2) the images
if [ -n "$rel" ]; then
    n=$(count "$rel"); [ "$n" = 1 ] || bad "the release image holds the marker $n times, expected 1 ($rel)"
    n=$(hold_count "$rel" 0); [ "$n" = 1 ] || bad "the release image holds 'ob-lab-hold: 0' $n times, expected 1 ($rel)"
    n=$(hold_count "$rel" 1); [ "$n" = 0 ] || bad "the release image carries the USB hold ('ob-lab-hold: 1'): a lab object is not publishable ($rel)"
    n=$(grep -a -o -F "ob-sideload-own-pin: 1" "$rel" | wc -l); [ "$n" = 0 ] || bad "the release image carries the own-pin marker ('ob-sideload-own-pin: 1'): a development image is not publishable ($rel)"
fi
if [ -n "$gate" ]; then
    n=$(count "$gate"); [ "$n" = 0 ] || bad "the gate image holds the marker $n times, expected 0 ($gate)"
fi
# (3) the detector
if [ $self = 1 ]; then
    t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
    printf 'MZ\0%s\0tail' "$marker" > "$t/one"
    printf '%s\0%s\0' "$marker" "$marker" > "$t/two"
    printf 'nvme: build NO_WRITE=1\0' > "$t/none"
    printf 'OB-RELEASE-MARKER: PROFILE=RELEASE V1\0' > "$t/upper"
    [ "$(count "$t/one")" = 1 ] || bad "selftest: one marker is not counted as 1"
    [ "$(count "$t/two")" = 2 ] || bad "selftest: two markers are not counted as 2"
    [ "$(count "$t/none")" = 0 ] || bad "selftest: no marker is not counted as 0"
    printf '%s\0ob-lab-hold: 1\0' "$marker" > "$t/lab"
    printf '%s\0ob-lab-hold: 0\0' "$marker" > "$t/pub"
    [ "$(hold_count "$t/lab" 1)" = 1 ] || bad "selftest: a lab-hold marker is not detected"
    [ "$(hold_count "$t/pub" 1)" = 0 ] && [ "$(hold_count "$t/pub" 0)" = 1 ] || bad "selftest: a published object is misjudged"
    bash "$here/check_release_marker.sh" --release-elf "$t/lab" >/dev/null 2>&1 && bad "selftest: a lab-hold release image passes the check (a release build with the hold must fail CI)"
    bash "$here/check_release_marker.sh" --release-elf "$t/pub" >/dev/null 2>&1 || bad "selftest: a published-shaped release image fails the check"
    printf '%s\0ob-lab-hold: 0\0ob-sideload-own-pin: 1\0' "$marker" > "$t/ownpin"
    bash "$here/check_release_marker.sh" --release-elf "$t/ownpin" >/dev/null 2>&1 && bad "selftest: a release image with the own-pin marker passes the check"
    [ "$(count "$t/upper")" = 0 ] || bad "selftest: a different-case text counts as the marker"
fi
[ $fail = 0 ] && echo "check_release_marker: PASS"
exit $fail
