#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OPENBOOT_ACPI_TB refusals and placement: build.sh exits 1 before any build without OPENBOOT_ACPI_MADT; the dsc component and the fdf INF line
# of OpenBootTbAcpiDxe exist only inside `!if $(OPENBOOT_ACPI_TB) == TRUE` (default FALSE), the dsc carries the nested MADT !error, and
# OpenBootAcpiDxe does not carry the TB SSDT (only its deliberate -DOPENBOOT_ACPI_TB MCFG flag). With a built EDK II BaseTools the dsc !error is exercised by `build` itself; without, SKIP.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PKG="$ROOT/uefi/OpenBootPkg"
EDK2="${EDK2:-${EDK2_DIR:-$ROOT/uefi/edk2}}"
fail() { echo "test_tb_refusals: FAIL: $*" >&2; exit 1; }

# OPENBOOT_ACPI_MADT is removed from the environment: an exported 1 would turn this refusal check into a full FD build
err=$(env -u OPENBOOT_ACPI_MADT OPENBOOT_ACPI_TB=1 bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted TB without MADT"
[ "$err" = "OPENBOOT_ACPI_TB=1 needs OPENBOOT_ACPI_MADT=1" ] || fail "build.sh text: $err"
err=$(OPENBOOT_ACPI_TB=TRUE OPENBOOT_ACPI_MADT=0 bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted TRUE form"
[ "$err" = "OPENBOOT_ACPI_TB=1 needs OPENBOOT_ACPI_MADT=1" ] || fail "TRUE form text: $err"

# OPENBOOT_ACPI_TB_DP: build.sh exits 1 without OPENBOOT_ACPI_TB, the dsc default is FALSE, and the dsc !error for it exists
err=$(env -u OPENBOOT_ACPI_TB OPENBOOT_ACPI_TB_DP=1 bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted TB_DP without TB"
[ "$err" = "OPENBOOT_ACPI_TB_DP=1 needs OPENBOOT_ACPI_TB=1" ] || fail "TB_DP text: $err"
grep -q '^[[:space:]]*DEFINE OPENBOOT_ACPI_TB_DP = FALSE' "$PKG/OpenBootPkg.dsc" || fail "OPENBOOT_ACPI_TB_DP default is not FALSE"
grep -q '^!error "OPENBOOT_ACPI_TB_DP=TRUE needs OPENBOOT_ACPI_TB=TRUE"' "$PKG/OpenBootPkg.dsc" || fail "dsc lacks the OPENBOOT_ACPI_TB_DP !error"

# Every line naming the module lies between `!if $(OPENBOOT_ACPI_TB) == TRUE` and its `!endif` (nesting counted).
inside_tb_if() {
  awk -v want="$2" '
    /^[[:space:]]*#/ { next }
    /^[[:space:]]*!if/ { depth++; tb[depth] = ($0 ~ /\$\(OPENBOOT_ACPI_TB\) == TRUE/) }
    /^[[:space:]]*!endif/ { depth--; next }
    index($0, want) {
      n++; ok = 0
      for (d = 1; d <= depth; d++) if (tb[d]) ok = 1
      if (!ok) { print "outside: " FNR ": " $0; bad = 1 }
    }
    END { if (n == 0) { print "absent"; exit 1 } exit bad }' "$1"
}
inside_tb_if "$PKG/OpenBootPkg.dsc" "OpenBootTbAcpiDxe" || fail "dsc component outside the OPENBOOT_ACPI_TB block"
inside_tb_if "$PKG/OpenBootPkg.fdf" "OpenBootTbAcpiDxe" || fail "fdf INF outside the OPENBOOT_ACPI_TB block"
grep -q '^[[:space:]]*DEFINE OPENBOOT_ACPI_TB = FALSE' "$PKG/OpenBootPkg.dsc" || fail "OPENBOOT_ACPI_TB default is not FALSE"
awk '/\$\(OPENBOOT_ACPI_TB\) == TRUE/ { tb = 1 } tb && /\$\(OPENBOOT_ACPI_MADT\) != TRUE/ { m = 1 } m && /^!error/ { e = 1; exit } END { exit !e }' \
  "$PKG/OpenBootPkg.dsc" || fail "dsc lacks the nested OPENBOOT_ACPI_MADT !error"
# OpenBootAcpiDxe does not carry the TB SSDT (the SSDT is OpenBootTbAcpiDxe's): no mTbAcpiAml / OBTB0001 in its .c files (comments ignored, case
# sensitive) and no TbAcpi.asl / TbAcpiAml.c among the Sources of its .inf
acpi_dxe="$PKG/Drivers/OpenBootAcpiDxe"
code_hits() { # comment-stripped code of the .c files that names the TB SSDT
  sed -e 's,/\*.*\*/,,g' -e 's,//.*$,,' "$acpi_dxe"/*.c | awk '/^[[:space:]]*(\/\*|\*)/ { next } { print }' | grep -E 'mTbAcpiAml|OBTB0001' || true
}
[ -z "$(code_hits)" ] || fail "OpenBootAcpiDxe .c files carry the TB SSDT (mTbAcpiAml / OBTB0001)"
awk '/^\[Sources/ { s = 1; next } /^\[/ { s = 0 } s && /TbAcpi/ { bad = 1 } END { exit bad }' "$acpi_dxe/OpenBootAcpiDxe.inf" || fail "OpenBootAcpiDxe.inf lists TbAcpi.asl / TbAcpiAml.c"

# No TB build option leaks into another component. Every dsc line that names OPENBOOT_ACPI_TB (comments skipped) is one of:
#   - a DEFINE of the switch, the `!if / !elseif` of the switches, or an !error;
#   - the single deliberate `-DOPENBOOT_ACPI_TB` of the OpenBootAcpiDxe component (afe21f2: the one MCFG with segments 2 and 3 for the dock's PCIe);
#   - `-DOPENBOOT_ACPI_TB_DP`, which must lie inside `!if $(OPENBOOT_ACPI_TB) == TRUE`.
dsc_leaks() {
  awk '
    /^[[:space:]]*#/ { next }
    /^[[:space:]]*!if/ { depth++; tb[depth] = ($0 ~ /\$\(OPENBOOT_ACPI_TB\) == TRUE/) }
    /^[[:space:]]*!endif/ { depth--; next }
    /\.inf/ { comp = $0 }
    !/OPENBOOT_ACPI_TB/ { next }
    /^[[:space:]]*DEFINE OPENBOOT_ACPI_TB(_DP)? = (FALSE|TRUE)[[:space:]]*$/ { next }
    /^[[:space:]]*!if \$\(OPENBOOT_ACPI_TB\) == TRUE[[:space:]]*$/ { next }
    /^[[:space:]]*!(if|elseif) \$\(OPENBOOT_ACPI_TB_DP\) == TRUE[[:space:]]*$/ { next }
    /^!error "OPENBOOT_ACPI_TB(_DP)?=TRUE needs OPENBOOT_ACPI_/ { next }
    /-DOPENBOOT_ACPI_TB_DP[[:space:]]*$/ {
      ok = 0; for (d = 1; d <= depth; d++) if (tb[d]) ok = 1
      if (!ok) print "TB_DP flag outside the OPENBOOT_ACPI_TB block: " FNR ": " $0
      next
    }
    /-DOPENBOOT_ACPI_TB[[:space:]]*$/ && comp ~ /OpenBootAcpiDxe\/OpenBootAcpiDxe\.inf/ { allowed++; next }
    { print "leak: " FNR ": " $0 }
    END { if (allowed != 1) print "the OpenBootAcpiDxe -DOPENBOOT_ACPI_TB line count is " allowed + 0 " (want 1)" }
  ' "$1"
}
leaks=$(dsc_leaks "$PKG/OpenBootPkg.dsc")
[ -z "$leaks" ] || { echo "$leaks" >&2; fail "OPENBOOT_ACPI_TB used elsewhere in the dsc"; }
# the check itself: a planted leak (the flag on another component, TB_DP outside the block) is caught
plant=$(mktemp "${TMPDIR:-/tmp}/tb_plant.XXXXXX")
sed 's,^\(  MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf\)$,\1 {\n    <BuildOptions>\n      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_TB\n      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_TB_DP\n  },' "$PKG/OpenBootPkg.dsc" >"$plant"
cmp -s "$plant" "$PKG/OpenBootPkg.dsc" && { rm -f "$plant"; fail "leak plant did not apply"; }
[ -n "$(dsc_leaks "$plant")" ] || { rm -f "$plant"; fail "the dsc leak check missed a planted leak"; }
rm -f "$plant"

if [ -x "$EDK2/BaseTools/Source/C/bin/GenFw" ] && [ -f "$EDK2/edksetup.sh" ] && [ -f "$EDK2/Conf/target.txt" ]; then
  # a scratch WORKSPACE and log: the main tree's Build/ and a parallel uefi/build.sh or test run are not touched (the !error fires
  # while the dsc is parsed, before any output)
  ws=$(mktemp -d "${TMPDIR:-/tmp}/tb_refusal.XXXXXX")
  trap 'rm -rf "$ws"' EXIT
  log="$ws/build.log"
  (
    cd "$ws"
    export WORKSPACE="$ws" CONF_PATH="$EDK2/Conf" PACKAGES_PATH="$ROOT/uefi:$EDK2"
    set +eu
    # shellcheck disable=SC1091
    source "$EDK2/edksetup.sh" BaseTools >/dev/null 2>&1
    build -p OpenBootPkg/OpenBootPkg.dsc -a AARCH64 -t CLANGDWARF -b RELEASE -D OPENBOOT_ACPI_TB=TRUE -m OpenBootPkg/Drivers/OpenBootTbAcpiDxe/OpenBootTbAcpiDxe.inf
  ) >"$log" 2>&1 && fail "EDK II build accepted OPENBOOT_ACPI_TB without MADT"
  grep -q 'OPENBOOT_ACPI_TB=TRUE needs OPENBOOT_ACPI_MADT=TRUE' "$log" || { tail -20 "$log" >&2; fail "EDK II build failed for another reason"; }
else
  echo "SKIP test_tb_refusals: dsc !error not exercised (EDK II BaseTools not built; run uefi/build.sh once)"
fi
echo "test_tb_refusals: PASS"
