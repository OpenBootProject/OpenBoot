@echo off
rem vidprobe.exe for one architecture.  Usage: build.cmd arm64|x64   (on the build VM, in the directory with vidprobe.cpp)
setlocal
set SRC=%2
if "%SRC%"=="" set SRC=vidprobe
if "%1"=="arm64" (call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1) else (call C:\tools\ewdk-env.cmd amd64 >nul 2>&1)
@echo off
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
if "%1"=="arm64" (set LA=arm64) else (set LA=x64)
set LIB=%LIB%;%WDKLIBROOT%\ucrt\%LA%;%WDKLIBROOT%\um\%LA%
if not exist obj_%1 mkdir obj_%1
cl /nologo /EHsc /W4 /WX /O2 /MT /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /I "%WDKINC%\winrt" /Fo:obj_%1\%SRC%_ /Fe:obj_%1\%SRC%.exe /Fd:obj_%1\%SRC%.pdb %SRC%.cpp /link d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib kernel32.lib || exit /b 1
echo %SRC%-%1: build ok
