@echo off
rem Builds dxbc2dxil_probe.exe (x64 or arm64) with the EWDK.  Run on build-vm in a directory that holds dxbc2dxil_probe.c, agxumd_dxbc.c, agxumd_dxbc.h.
rem   build.cmd [x64|arm64]
set ARCH=%1
if "%ARCH%"=="" set ARCH=x64
if "%ARCH%"=="x64" ( call C:\tools\ewdk-env.cmd amd64 >nul 2>&1 ) else ( call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1 )
@echo off
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set LIB=%LIB%;%WDKContentRoot%Lib\%Version_Number%\ucrt\%ARCH%;%WDKContentRoot%Lib\%Version_Number%\um\%ARCH%
cl /nologo /W3 /MT /std:c11 /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" dxbc2dxil_probe.c agxumd_dxbc.c /Fe:dxbc2dxil_probe_%ARCH%.exe ole32.lib kernel32.lib
