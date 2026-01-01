@echo off
rem obhid package on the Windows build VM: INF check, catalog (Inf2Cat, Windows 11 ARM64), test signature of .sys and .cat.
rem usage: obhid-pkg.cmd debug|release [linux]
rem   default: packages out\<mode>\obhid.sys (the sys built here by obhid-build.cmd)
rem   linux  : packages in\<mode>\obhid.sys (a sys built on Linux, copied in by tools/win/build-obhid-vm.sh) and signs it again
rem The test certificate is the PFX cert\obhid-test.pfx (made on Linux, copied in); no certificate store is touched, the key is loaded ephemeral.
rem Output: pkg\<mode>\{obhid.sys,obhid.inf,obhid.cat,obhid-test.cer} and pkg\<mode>\verify.log (the real tool lines).
setlocal EnableExtensions
set "MODE=%~1"
set "SRC=%~dp0out\%MODE%\obhid.sys"
if /i "%~2"=="linux" set "SRC=%~dp0in\%MODE%\obhid.sys"
if /i not "%MODE%"=="debug" if /i not "%MODE%"=="release" (echo usage: obhid-pkg.cmd debug^|release [linux] & exit /b 1)
if not exist "%SRC%" (echo obhid-pkg: missing %SRC% & exit /b 1)
if not exist "%~dp0cert\obhid-test.pfx" (echo obhid-pkg: missing cert\obhid-test.pfx & exit /b 1)
call C:\tools\ewdk-env.cmd amd64 >nul 2>&1 || (echo obhid-pkg: EWDK environment failed & exit /b 1)

set "P=%~dp0pkg\%MODE%"
set "LOG=%P%\verify.log"
if exist "%P%" rd /s /q "%P%"
mkdir "%P%" || exit /b 1
copy /y "%SRC%" "%P%\obhid.sys" >nul || exit /b 1
copy /y "%~dp0src\obhid.inf" "%P%\obhid.inf" >nul || exit /b 1
copy /y "%~dp0cert\obhid-test.cer" "%P%\obhid-test.cer" >nul || exit /b 1
echo # obhid %MODE% package, input %SRC% > "%LOG%"

echo # stampinf -d * (VM date, so Inf2Cat never sees a future DriverVer) >> "%LOG%"
stampinf -f "%P%\obhid.inf" -d * -a arm64 -v 0.1.0.0 >> "%LOG%" 2>&1
if errorlevel 1 (echo obhid-pkg: stampinf failed, see %LOG% & exit /b 1)
echo # infverif /u /v (universal INF rules, the gate; warning 2084 is expected, see obhid.inf) >> "%LOG%"
infverif /u /v "%P%\obhid.inf" >> "%LOG%" 2>&1
echo # infverif exit %ERRORLEVEL% >> "%LOG%"
echo # infverif /w /v (Windows driver rules, informational: the self-contained INF fails only ERROR 2084 mshidkmdf.sys has no CopyFiles) >> "%LOG%"
infverif /w /v "%P%\obhid.inf" >> "%LOG%" 2>&1
echo # infverif /w exit %ERRORLEVEL% >> "%LOG%"

echo # Inf2Cat /os:10_NI_ARM64,10_GE_ARM64 >> "%LOG%"
Inf2Cat /driver:"%P%" /os:10_NI_ARM64,10_GE_ARM64 /uselocaltime >> "%LOG%" 2>&1
echo # Inf2Cat exit %ERRORLEVEL% >> "%LOG%"
if not exist "%P%\obhid.cat" (echo obhid-pkg: no obhid.cat, see %LOG% & exit /b 1)

echo # obhid-sign.ps1 obhid.sys obhid.cat (Set-AuthenticodeSignature, SHA256) >> "%LOG%"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0obhid-sign.ps1" "%~dp0cert\obhid-test.pfx" obhid-test "%P%\obhid.sys" "%P%\obhid.cat" >> "%LOG%" 2>&1
echo # sign exit %ERRORLEVEL% >> "%LOG%"
echo # signtool verify /pa /v obhid.sys >> "%LOG%"
signtool verify /pa /v "%P%\obhid.sys" >> "%LOG%" 2>&1
echo # exit %ERRORLEVEL% (untrusted test root expected) >> "%LOG%"
echo # signtool verify /kp /c obhid.cat obhid.sys (kernel policy, catalog) >> "%LOG%"
signtool verify /kp /c "%P%\obhid.cat" "%P%\obhid.sys" >> "%LOG%" 2>&1
echo # exit %ERRORLEVEL% (untrusted test root expected) >> "%LOG%"
echo # signtool verify /pa /v obhid.cat >> "%LOG%"
signtool verify /pa /v "%P%\obhid.cat" >> "%LOG%" 2>&1
echo # exit %ERRORLEVEL% >> "%LOG%"
echo obhid-pkg: %MODE% done, see %LOG%
exit /b 0
