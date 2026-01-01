@echo off
if not defined AGX_BROOT set "AGX_BROOT=C:\build"
if not defined AGX_EWDKENV set "AGX_EWDKENV=C:\tools\ewdk-env.cmd"
rem umd_scenes.exe (x64): the scene gate of build-gate-vm.sh.  Run in the directory that holds umd_scenes.cpp, scenes_def.h, scene_shaders.h, agx_submit_abi.[ch], agx_user_block.h, agx_user_seen.h.
setlocal
call %AGX_EWDKENV% amd64 >nul 2>&1
@echo off
cd /d "%~dp0"
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
set LIB=%LIB%;%WDKLIBROOT%\ucrt\x64;%WDKLIBROOT%\um\x64
if not exist obj_gate mkdir obj_gate
cl /nologo /c /std:c11 /W4 /WX /O1 /MT /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /I . /Fo:obj_gate\ agx_submit_abi.c || goto :fail
cl /nologo /c /std:c++17 /EHsc /W3 /WX /O1 /MT /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" /I . /Fo:obj_gate\ umd_scenes.cpp || goto :fail
link /nologo /out:obj_gate\umd_scenes.exe obj_gate\umd_scenes.obj obj_gate\agx_submit_abi.obj kernel32.lib || goto :fail
echo scenes-gate: build ok
exit /b 0
:fail
echo scenes-gate: build FAILED
exit /b 1
