@echo off
rem d3d12tri.exe for one architecture.  Usage: build.cmd arm64|x64   (run on the build VM, in the directory that holds d3d12tri.cpp and m2_shaders.h)
setlocal
if "%1"=="arm64" (call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1) else (call C:\tools\ewdk-env.cmd amd64 >nul 2>&1)
@echo off
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
if "%1"=="arm64" (set LA=arm64) else (set LA=x64)
set LIB=%LIB%;%WDKLIBROOT%\ucrt\%LA%;%WDKLIBROOT%\um\%LA%
if not exist obj_%1 mkdir obj_%1
cl /nologo /EHsc /W4 /WX /O2 /MT /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /Fo:obj_%1\ /Fe:obj_%1\d3d12tri.exe /Fd:obj_%1\d3d12tri.pdb d3d12tri.cpp /link d3d12.lib dxgi.lib kernel32.lib user32.lib || exit /b 1
echo d3d12tri-%1: build ok
