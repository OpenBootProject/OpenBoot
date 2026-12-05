#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build-vm.sh / build-night.cmd stay inside their own VM directory and never sign, install or load anything.
set -u
cd "$(dirname "$0")/../../win/gpu/agxumd" || exit 2
fail=0
bash -n build-vm.sh || { echo "check_build_script: FAIL bash -n"; fail=1; }
# only one VM directory is ever deleted or created
bad=$(grep -hoE '(rmdir|rd|del|mkdir|rm) [^&|;]*' build-vm.sh build-night.cmd | grep -vE 'C:.build.agxumd-night|^(rmdir|mkdir) /s /q obj|^mkdir obj|^mkdir -p "\$out"|^rmdir /s /q obj' | grep -vE '^mkdir -p' || true)
[ -z "$bad" ] || { echo "check_build_script: FAIL unexpected delete/create:"; echo "$bad"; fail=1; }
grep -q 'C:\\build\\agxumd-night' build-vm.sh || { echo "check_build_script: FAIL own VM dir"; fail=1; }
# the only ssh/scp host is the variable defaulting to build-vm
grep -q 'host=${AGXUMD_VM:-build-vm}' build-vm.sh || { echo "check_build_script: FAIL host"; fail=1; }
if grep -nE '(signtool|certmgr|certutil -(add|import)|pnputil|bcdedit|devcon|Inf2Cat|sc (create|start)|New-SelfSigned|makecert|rundll32|regsvr32|set-vm)' build-vm.sh build-night.cmd | grep -v 'certutil -hashfile'; then
    echo "check_build_script: FAIL signing/install/load command in a build script"; fail=1
fi
grep -q '/W4 /WX' build-night.cmd || { echo "check_build_script: FAIL /W4 /WX"; fail=1; }
grep -qi 'arm64' build-night.cmd || { echo "check_build_script: FAIL arm64"; fail=1; }
grep -q 'dumpbin /nologo /exports' build-night.cmd || { echo "check_build_script: FAIL dumpbin exports step"; fail=1; }
[ $fail = 0 ] && echo "PASS check_build_script"
exit $fail
