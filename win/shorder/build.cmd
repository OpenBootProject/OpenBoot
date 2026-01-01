@echo off
rem d2dtext_shorder.exe for one architecture.  Usage: build.cmd arm64|x64   (on the build VM, in the directory with shorder.cpp)
setlocal
if "%1"=="arm64" (call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1) else (call C:\tools\ewdk-env.cmd amd64 >nul 2>&1)
@echo off
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
if "%1"=="arm64" (set LA=arm64) else (set LA=x64)
set LIB=%LIB%;%WDKLIBROOT%\ucrt\%LA%;%WDKLIBROOT%\um\%LA%
if not exist obj_%1 mkdir obj_%1
cl /nologo /EHsc /W3 /O2 /MT /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /I "%WDKINC%\winrt" /Fo:obj_%1\ /Fe:obj_%1\d2dtext_shorder.exe shorder.cpp /link d3d11.lib dxgi.lib d2d1.lib dwrite.lib ole32.lib kernel32.lib user32.lib || exit /b 1
echo d2dtext_shorder-%1: build ok
