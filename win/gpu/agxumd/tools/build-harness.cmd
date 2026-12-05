@echo off
rem umd_harness.exe (x64 or arm64) next to the DLL.  Usage: build-harness.cmd x64|arm64   (run in C:\build\agxumd-m2\tools-copy on the VM; see build-m2-vm.sh)
setlocal
if "%1"=="arm64" (call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1) else (call C:\tools\ewdk-env.cmd amd64 >nul 2>&1)
@echo off
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
if "%1"=="arm64" (set LA=arm64) else (set LA=x64)
set LIB=%LIB%;%WDKLIBROOT%\ucrt\%LA%;%WDKLIBROOT%\um\%LA%
if not exist obj_%1 mkdir obj_%1
cl /nologo /std:c11 /W4 /WX /O2 /MT /DAGX_M2_ABI_LOCAL /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /I . /Fo:obj_%1\ /Fe:obj_%1\umd_harness.exe umd_harness.c agx_m2.c /link kernel32.lib || exit /b 1
echo harness-%1: build ok
