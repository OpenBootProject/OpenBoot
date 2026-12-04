#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The release profile's marker (installer plan 3.6): check_release_marker.sh on its own build-rule checks and its detector selftest, plus the retired-gate refusals of check_gate_flag.sh.
# With RELEASE_ELF=<release ELF> and GATE_ELF=<gate ELF> in the environment it also judges those two images (the marker once / not at all).
set -u
here=$(cd "$(dirname "$0")" && pwd)
args=(--selftest)
[ -z "${RELEASE_ELF:-}" ] || args+=(--release-elf "$RELEASE_ELF")
[ -z "${GATE_ELF:-}" ] || args+=(--gate-elf "$GATE_ELF")
bash "$here/check_release_marker.sh" "${args[@]}" || { echo "test_release_marker: FAIL"; exit 1; }
bash "$here/check_gate_flag.sh" || { echo "test_release_marker: FAIL (gate flag)"; exit 1; }
echo "test_release_marker: PASS"
