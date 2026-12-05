#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The obusbc INF names its hardware IDs and KMDF section; the KMDF glue holds no register offset, one read and one write wrapper,
# no power or DMA-translation name and calls only the three core entry points; build.cmd carries its ok line.
set -u
here=$(cd "$(dirname "$0")" && pwd)
ob=$here/../../win/usb/obusbc
inf=$ob/obusbc.inf
fail() { echo "check_obusbc_inf: FAIL: $*"; exit 1; }

for id in 'ACPI\\OBUC0001' 'ACPI\\OBUC0002'; do grep -Eq "^%DeviceName% *= *obusbc_Install, *$id\$" "$inf" || fail "hardware id $id"; done
grep -Eq '^Class *= *System$' "$inf" || fail "Class=System"
grep -Eq '^CatalogFile *= *obusbc\.cat$' "$inf" || fail "CatalogFile"
grep -Eq '^\[obusbc_Install\.NTarm64\.Wdf\]$' "$inf" && grep -Eq '^KmdfService *=' "$inf" || fail "KMDF section"
grep -Eq '^ServiceBinary *=' "$inf" || fail "ServiceBinary"

glue=$(ls "$ob"/kmdf/*.c)
grep -nE '\b0x[0-9a-fA-F]{4,}\b' $glue && fail "register offset in the glue"
[ "$(grep -hc 'READ_REGISTER_ULONG' $glue)" = 1 ] || fail "READ_REGISTER_ULONG must appear once"
[ "$(grep -hc 'WRITE_REGISTER_ULONG' $glue)" = 1 ] || fail "WRITE_REGISTER_ULONG must appear once"
grep -inE 'pmgr|dart' $glue && fail "PMGR or DART name in the glue"
bad=$(grep -hoE '\bobusbc_[a-z0-9_]+\(' $glue | grep -vE '^obusbc_(bringup|teardown|replug)\($' || true)
[ -z "$bad" ] || fail "core call outside bringup/teardown/replug: $bad"

# the public tree does not carry the maintainer's build.cmd (build helper), so its ok line is only checked where the file exists
if [ -e "$ob/build.cmd" ]; then grep -q 'obusbc: build ok' "$ob/build.cmd" || fail "build.cmd ok line"; else echo "SKIP obusbc: no build.cmd"; fi
echo "check_obusbc_inf: PASS"
