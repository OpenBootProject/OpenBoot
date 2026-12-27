#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Smoke test of win/network/obwlan-n1/ihv/obwlanihv.c on the Windows build VM: the same source built for the VM's own architecture (amd64; the product is ARM64) and driven
# by tests/obwlan_host/ihv_harness.c, which fakes wlanext.exe's API table and the driver; the harness runs as LocalSystem (a scheduled task). The DLL's log (C:\Windows\Temp\obwlanihv.log) is printed at the end.
set -euo pipefail
here=$(cd "$(dirname "$0")/../.." && pwd)
host=${OBWLAN_VM:-build-vm}
dst='C:/build/obwlan-ihv-test'
ssh "$host" '(if exist C:\build\obwlan-ihv-test rmdir /s /q C:\build\obwlan-ihv-test) & mkdir C:\build\obwlan-ihv-test\t & del /q C:\Windows\Temp\obwlanihv.log 2>nul & echo ok' >/dev/null
scp -rq "$here/win/network/obwlan-n1/core" "$here/win/network/obwlan-n1/ihv" "$host:$dst/"
scp -q "$here/tests/obwlan_host/ihv_harness.c" "$host:$dst/t/"
cat > ${TMPDIR:-/tmp}/obwlanihv-test.$$.cmd <<'CMD'
@echo off
call C:\tools\ewdk-env.cmd amd64 >nul 2>&1
@echo off
cd /d C:\build\obwlan-ihv-test
set W=%WDKContentRoot%Include\%Version_Number%
set L=%WDKContentRoot%Lib\%Version_Number%
cl /nologo /W4 /WX /O2 /MT /LD /DUNICODE /D_UNICODE /I core /I "%W%\um" /I "%W%\shared" /I "%W%\ucrt" /Fe:obwlanihv.dll ihv\obwlanihv.c /link /dll /def:ihv\obwlanihv.def /libpath:"%L%\um\x64" /libpath:"%L%\ucrt\x64" wlanapi.lib bcrypt.lib crypt32.lib advapi32.lib iphlpapi.lib kernel32.lib || exit /b 1
cl /nologo /W3 /O1 /MT /I core /I "%W%\um" /I "%W%\shared" /I "%W%\ucrt" /Fe:harness.exe t\ihv_harness.c /link /libpath:"%L%\um\x64" /libpath:"%L%\ucrt\x64" kernel32.lib advapi32.lib || exit /b 1
rem as LocalSystem, the account wlanext.exe runs under: DPAPI has no user key in an ssh logon session. The task's last line is the event waited for.
del /q out.txt 2>nul
schtasks /create /f /tn obwlanihv-harness /ru SYSTEM /sc once /st 00:00 /tr "cmd /c cd /d C:\build\obwlan-ihv-test && (harness.exe & echo ---- harness done) > out.txt 2>&1" >nul || exit /b 1
schtasks /run /tn obwlanihv-harness >nul
:wait
findstr /c:"---- harness done" out.txt >nul 2>&1 || (ping -n 2 127.0.0.1 >nul & goto :wait)
schtasks /delete /f /tn obwlanihv-harness >nul
type out.txt
echo ---- obwlanihv.log
type C:\Windows\Temp\obwlanihv.log
CMD
scp -q ${TMPDIR:-/tmp}/obwlanihv-test.$$.cmd "$host:$dst/run.cmd"; rm -f ${TMPDIR:-/tmp}/obwlanihv-test.$$.cmd
ssh "$host" 'C:\build\obwlan-ihv-test\run.cmd'
