#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The default FD stays byte-identical with the OPENBOOT_ACPI_TB and OPENBOOT_ACPI_TB_DP switches in the tree: builds BASE and HEAD in ONE scratch
# worktree (same path, so paths embedded by the toolchain match) for four flag sets and compares sha256 of OPENBOOT.fd AND OpenBootHandoff.json:
#   1. no flags (the true default),   2. the gate set (MADT + GICD base),
#   3. the production set (MADT, GICD base, CPUS, PPTT, CPPC, Secure Boot),
#   4. set 3 + OPENBOOT_ACPI_TB=1 (the TB FD without OPENBOOT_ACPI_TB_DP: must not change when the DP switch is added).
# DETERMINISM=1 first builds BASE twice with set 3 and fails if the two differ (the identity check means nothing otherwise).
# Usage: check_fd_tbacpi_identity.sh <base-ref> [<head-ref>, default HEAD]
# Needs: OB_SECUREBOOT_CERT_DIR (public certs; build.sh runs the cert generator in every build), the EDK II toolchain (clang, lld, a built
# uefi/edk2 checkout). Without them: SKIP. FDID_WT names the worktree (default ${TMPDIR:-/tmp}/ob-fdid-wt); it is removed at the end.
# The worktree's uefi/edk2 is a symlink to this tree's checkout, or to EDK2_DIR when set (a full checkout at the pinned commit, for a tree whose
# submodule is not initialised): builds must not run in parallel with another uefi/build.sh.
# Last line: "check_fd_tbacpi_identity: PASS ..." / "FAIL ..." / "SKIP ...".
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BASE="${1:?usage: check_fd_tbacpi_identity.sh <base-ref> [<head-ref>]}"
HEADREF="${2:-HEAD}"
WT="${FDID_WT:-${TMPDIR:-/tmp}/ob-fdid-wt}"
LOG="${WT}.log"
skip() { echo "check_fd_tbacpi_identity: SKIP $*"; exit 0; }
fail() { echo "check_fd_tbacpi_identity: FAIL $*"; exit 1; }
[ -n "${OB_SECUREBOOT_CERT_DIR:-}" ] || skip "OB_SECUREBOOT_CERT_DIR not set"
EDK2_SRC="${EDK2_DIR:-$ROOT/uefi/edk2}"
[ -f "$EDK2_SRC/edksetup.sh" ] || skip "uefi/edk2 not checked out (set EDK2_DIR)"
command -v clang >/dev/null && command -v ld.lld >/dev/null || skip "clang / ld.lld not found"
B=$(git -C "$ROOT" rev-parse --verify "$BASE^{commit}") || fail "bad base ref $BASE"
H=$(git -C "$ROOT" rev-parse --verify "$HEADREF^{commit}") || fail "bad head ref $HEADREF"
[ ! -e "$WT" ] || fail "$WT exists (remove it or set FDID_WT)"
git -C "$ROOT" worktree add --detach "$WT" "$B" >"$LOG" 2>&1 || fail "worktree add (see $LOG)"
cleanup() { git -C "$ROOT" worktree remove --force "$WT" >/dev/null 2>&1 || rm -rf "$WT"; git -C "$ROOT" worktree prune >/dev/null 2>&1; }
trap cleanup EXIT
rmdir "$WT/uefi/edk2" 2>/dev/null; ln -s "$EDK2_SRC" "$WT/uefi/edk2" || fail "edk2 symlink"

OUT="$WT/Build/OpenBoot-AArch64/RELEASE_CLANGDWARF/FV"
SET1=""
SET2="OPENBOOT_ACPI_MADT=1 OPENBOOT_VGIC_GICD_BASE=0x1F000000000"
SET3="OPENBOOT_ACPI_MADT=1 OPENBOOT_VGIC_GICD_BASE=0x1F000000000 OPENBOOT_ACPI_CPUS=1 OPENBOOT_ACPI_PPTT=1 OPENBOOT_ACPI_CPPC=1 OPENBOOT_SECURE_BOOT=1"
SET4="$SET3 OPENBOOT_ACPI_TB=1"
# build <commit> <flags...>  -> prints "<fd sha256> <json sha256>"
build() {
  local c=$1; shift
  git -C "$WT" checkout -q --detach "$c" || return 1
  rm -rf "$WT/Build"
  (cd "$WT" && env -u OPENBOOT_ACPI_TB -u OPENBOOT_ACPI_TB_DP FD_BASE=0x10110000000 "$@" bash uefi/build.sh) >>"$LOG" 2>&1 || return 1
  echo "$(sha256sum <"$OUT/OPENBOOT.fd" | cut -c1-64) $(sha256sum <"$OUT/OpenBootHandoff.json" | cut -c1-64)"
}
if [ "${DETERMINISM:-0}" = 1 ]; then
  # shellcheck disable=SC2086
  d1=$(build "$B" $SET3) || fail "determinism build 1 (see $LOG)"
  # shellcheck disable=SC2086
  d2=$(build "$B" $SET3) || fail "determinism build 2 (see $LOG)"
  [ "$d1" = "$d2" ] || fail "BASE set 3 not deterministic: $d1 vs $d2"
  echo "check_fd_tbacpi_identity: determinism ok set3 fd=${d1%% *}"
fi
n=0
for i in 1 2 3 4; do
  eval "flags=\$SET$i"
  # shellcheck disable=SC2154,SC2086
  b=$(build "$B" $flags) || fail "set $i base build (see $LOG)"
  # shellcheck disable=SC2086
  h=$(build "$H" $flags) || fail "set $i head build (see $LOG)"
  echo "check_fd_tbacpi_identity: set $i base fd=${b%% *} json=${b##* }"
  echo "check_fd_tbacpi_identity: set $i head fd=${h%% *} json=${h##* }"
  [ "$b" = "$h" ] || fail "set $i differs between ${B:0:12} and ${H:0:12}"
  n=$((n + 1))
done
echo "check_fd_tbacpi_identity: PASS $n flag sets, FD and handoff json identical between ${B:0:12} and ${H:0:12}"
