#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The release profile is positively marked (installer plan 3.6, M2). A write-capable image is the release profile and nothing else: the marker string
# `ob-release-marker: profile=release v1` (openboot/src/ob_profile.c, linked only with OB_PROFILE=release) occurs exactly once in the release image and not at all in a gate
# (compile-time proof) image, so no tool ever has to infer the profile from the absence of a gate id. Facts checked:
#   (1) the Makefile links ob_profile.o only with OB_PROFILE=release (make -n), and refuses NVME_WRITE_GATE, NVME_NO_WRITE=0 outside the release profile and an unknown profile;
#   (2) --release-elf <file>: the marker exactly once; --gate-elf <file>: zero times (a gate image: NVME_NO_WRITE=1, the string `nvme: build NO_WRITE=1`);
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
# (2) the images
if [ -n "$rel" ]; then
    n=$(count "$rel"); [ "$n" = 1 ] || bad "the release image holds the marker $n times, expected 1 ($rel)"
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
    [ "$(count "$t/upper")" = 0 ] || bad "selftest: a different-case text counts as the marker"
fi
[ $fail = 0 ] && echo "check_release_marker: PASS"
exit $fail
