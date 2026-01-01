#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Cross-check of the CPUS SSDT (stage 1) and the CPPC SSDT (stage 2: _CPC and _PSD) with Microsoft's own AML disassembler asl.exe 5.0
# on the Windows build VM. The host tests produce CPUS.aml and CPPC.aml (OPENBOOT_AML_OUT); both are copied to
# C:\build\cpuperf on build-vm and disassembled there with `asl.exe /nologo /u <file>`; the .ASL results come back and are checked:
# exit code 0, no "error" in the asl.exe output or the .ASL, ACPI0007 16 times in each, _CPC and _PSD 16 times each in the CPPC one
# (and none in the CPUS one), 16 `Package(0x17)` _CPC packages, 16 CoordType 0xfe lines.
# Never /loadtable and never /tab: both read or change the machine's own ACPI tables or registry. Only C:\build\cpuperf is touched
# (BUSY marker, the two .aml, the .ASL outputs). No install, no certificate, no system change.
# Environment: EDK2_DIR (see uefi/test.sh), UEFI_TEST_SKIP_FD, TMPDIR, CHECK_AML_KEEP=1 keeps the work directory (copies of the .aml, the
# .ASL and the asl.exe output). Last line: "check_aml_winbuild: PASS", "check_aml_winbuild: FAIL <reason>" or "check_aml_winbuild: SKIP no build-vm".
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
ASL='E:\Program Files\Windows Kits\10\Tools\10.0.28000.0\x64\ACPIVerify\asl.exe'
RDIR='C:\build\cpuperf'
WORK="$(mktemp -d "${TMPDIR:-/tmp}/check_aml_winbuild.XXXXXX")"
OWN_BUSY=0
rcmd() { ssh -o BatchMode=yes -o ConnectTimeout=20 build-vm "$1"; }
cleanup() {
  if [ "$OWN_BUSY" = 1 ]; then rcmd "del /q $RDIR\\BUSY" >/dev/null 2>&1 || true; fi
  if [ "${CHECK_AML_KEEP:-0}" = 1 ]; then echo "check_aml_winbuild: work directory kept: $WORK"; else rm -rf "$WORK"; fi
}
trap cleanup EXIT
fail() { echo "check_aml_winbuild: FAIL $*"; exit 1; }

# 1. The two tables, from the host tests (the whole UEFI host suite; the CPUS and CPPC dumps are written by test_cpu_ssdt and test_cppc_ssdt).
mkdir -p "$WORK/out"
OPENBOOT_AML_OUT="$WORK/out" bash "$ROOT/uefi/test.sh" >"$WORK/host-tests.log" 2>&1 || { tail -20 "$WORK/host-tests.log" >&2; fail "UEFI host tests failed"; }
for f in CPUS CPPC; do [ -s "$WORK/out/$f.aml" ] || fail "host tests did not write $f.aml"; done

# 2. Is there a build-vm at all?
if ! ssh -o BatchMode=yes -o ConnectTimeout=10 build-vm exit >/dev/null 2>&1; then
  echo "check_aml_winbuild: SKIP no build-vm"
  exit 0
fi

# 3. One use of C:\build\cpuperf at a time.
rcmd "if exist $RDIR\\BUSY (exit 1) else (exit 0)" || fail "C:\\build\\cpuperf\\BUSY exists (another run is using the directory)"
rcmd "if not exist $RDIR mkdir $RDIR" >/dev/null || fail "cannot create C:\\build\\cpuperf"
rcmd "echo check_aml_winbuild>$RDIR\\BUSY" >/dev/null || fail "cannot write C:\\build\\cpuperf\\BUSY"
OWN_BUSY=1
rcmd "del /q $RDIR\\*.aml $RDIR\\*.asl 2>nul & exit 0" >/dev/null
scp -q "$WORK/out/CPUS.aml" "$WORK/out/CPPC.aml" "build-vm:C:/build/cpuperf/" || fail "scp of the .aml files failed"

# 4. Disassemble with Microsoft's asl.exe and bring the .ASL back.
for f in CPUS CPPC; do
  rcmd "cd /d $RDIR && \"$ASL\" /nologo /u $f.aml" >"$WORK/$f.asl.out" 2>&1
  rc=$?
  [ "$rc" = 0 ] || fail "asl.exe exit code $rc on $f.aml: $(head -3 "$WORK/$f.asl.out" | tr '\n' ' ')"
  grep -qi 'error' "$WORK/$f.asl.out" && fail "asl.exe reported an error on $f.aml: $(grep -i error "$WORK/$f.asl.out" | head -2 | tr '\n' ' ')"
  scp -q "build-vm:C:/build/cpuperf/$f.ASL" "$WORK/$f.ASL" || fail "scp of $f.ASL failed (asl.exe wrote no output)"
  [ -s "$WORK/$f.ASL" ] || fail "$f.ASL is empty"
  sed -i 's/\r$//' "$WORK/$f.ASL"   # asl.exe writes CRLF
  grep -qi 'error' "$WORK/$f.ASL" && fail "error line in $f.ASL"
  n=$(grep -c 'ACPI0007' "$WORK/$f.ASL")
  [ "$n" = 16 ] || fail "$f.ASL has $n ACPI0007 (want 16)"
done

# 5. What the CPPC disassembly must contain, and what the CPUS one must not.
n=$(grep -c '_CPC' "$WORK/CPPC.ASL"); [ "$n" = 16 ] || fail "CPPC.ASL has $n _CPC (want 16)"
n=$(grep -c '_PSD' "$WORK/CPPC.ASL"); [ "$n" = 16 ] || fail "CPPC.ASL has $n _PSD (want 16)"
n=$(grep -c 'Package(0x17)' "$WORK/CPPC.ASL"); [ "$n" = 16 ] || fail "CPPC.ASL has $n 23-entry packages (want 16)"
n=$(grep -c '^ *0xfe,$' "$WORK/CPPC.ASL"); [ "$n" = 16 ] || fail "CPPC.ASL has $n CoordType 0xfe lines (want 16)"
grep -q '_CPC\|_PSD' "$WORK/CPUS.ASL" && fail "CPUS.ASL (stage 1) contains _CPC or _PSD"
echo "check_aml_winbuild: asl.exe disassembled CPUS.aml ($(wc -c <"$WORK/out/CPUS.aml") bytes) and CPPC.aml ($(wc -c <"$WORK/out/CPPC.aml") bytes): 16 ACPI0007 each, 16 _CPC and 16 _PSD in CPPC"
echo "check_aml_winbuild: PASS"
