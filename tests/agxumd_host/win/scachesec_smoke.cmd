@echo off
call %AGX_EWDKENV% amd64 >nul 2>&1
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
set LIB=%LIB%;%WDKLIBROOT%\ucrt\x64;%WDKLIBROOT%\um\x64
cl /nologo /std:c11 /W4 /WX /O2 /MT /D_AMD64_ /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" scachesec_smoke.c agxumd_dcache.c /Fe:scachesec_smoke.exe kernel32.lib advapi32.lib || exit /b 1
if exist "%~dp0run" rmdir /s /q "%~dp0run"
scachesec_smoke.exe "%~dp0run"
