@echo off
rem Build gpubench_d3d12.exe for one architecture.  Usage: build-win.cmd x64|arm64
rem Run on build-vm (EWDK on E:, see C:\tools\ewdk-env.cmd).  Output: out\<arch>\gpubench_d3d12.exe + out\<arch>\dxil\*.dxil
setlocal
if "%1"=="arm64" (call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1) else (call C:\tools\ewdk-env.cmd amd64 >nul 2>&1)
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
if "%1"=="arm64" (set LA=arm64) else (set LA=x64)
set LIB=%LIB%;%WDKLIBROOT%\ucrt\%LA%;%WDKLIBROOT%\um\%LA%
if not exist out\%1\dxil mkdir out\%1\dxil
cl /nologo /D_CRT_SECURE_NO_WARNINGS /EHsc /W3 /O2 /MT /std:c++17 /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /I "%WDKINC%\winrt" /Fo:out\%1\ /Fe:out\%1\gpubench_d3d12.exe src\d3d12bench.cpp /link d3d12.lib dxgi.lib kernel32.lib user32.lib || exit /b 1
copy /y prebuilt\dxil\*.dxil out\%1\dxil\ >nul
echo gpubench_d3d12-%1: build ok
