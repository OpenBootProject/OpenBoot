@echo off
rem copysizes_gpuonly1x1.exe for one architecture.  Usage: build_gpuonly1x1.cmd arm64|x64   (on the build VM, in the directory with gpuonly1x1.c)
setlocal
if "%1"=="arm64" (call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1) else (call C:\tools\ewdk-env.cmd amd64 >nul 2>&1)
@echo off
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
if "%1"=="arm64" (set LA=arm64) else (set LA=x64)
set LIB=%LIB%;%WDKLIBROOT%\ucrt\%LA%;%WDKLIBROOT%\um\%LA%
if not exist obj_g1_%1 mkdir obj_g1_%1
cl /nologo /W3 /WX /O2 /MT /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /Fo:obj_g1_%1\ /Fe:obj_g1_%1\copysizes_gpuonly1x1.exe gpuonly1x1.c /link d3d11.lib dxgi.lib dxguid.lib d3dcompiler.lib user32.lib kernel32.lib || exit /b 1
echo gpuonly1x1-%1: build ok
