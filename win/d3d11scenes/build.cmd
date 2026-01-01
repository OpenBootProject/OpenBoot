@echo off
if not defined AGX_BROOT set "AGX_BROOT=C:\build"
if not defined AGX_EWDKENV set "AGX_EWDKENV=C:\tools\ewdk-env.cmd"
rem d3d11scenes.exe for one architecture.  Usage: build.cmd arm64|x64   (on the build VM, in the directory with d3d11scenes.cpp and dxbc_shaders.h)
setlocal
if "%1"=="arm64" (call %AGX_EWDKENV% x86_arm64 >nul 2>&1) else (call %AGX_EWDKENV% amd64 >nul 2>&1)
@echo off
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
if "%1"=="arm64" (set LA=arm64) else (set LA=x64)
set LIB=%LIB%;%WDKLIBROOT%\ucrt\%LA%;%WDKLIBROOT%\um\%LA%
if not exist obj_%1 mkdir obj_%1
cl /nologo /EHsc /W3 /O2 /MT /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /I "%WDKINC%\winrt" /Fo:obj_%1\ /Fe:obj_%1\d3d11scenes.exe /Fd:obj_%1\d3d11scenes.pdb d3d11scenes.cpp /link d3d11.lib dxgi.lib kernel32.lib user32.lib || exit /b 1
echo d3d11scenes-%1: build ok
