@echo off
rem agxsys: build, package and test-sign agxsys.sys (plain WDM function driver, milestone M2). Called by build.cmd after agxdod, with
rem WDKINC and WDKLIB already set; runs from the build root (the parent of sys\). Output goes to obj\sys\ so Inf2Cat and the other links
rem never see these files. Sources: sys\*.c, core\*.c and wddm\agx_os_wdm.c (the agx_os implementation, unchanged); NOT wddm\agx_wddm.c.
rem No displib: the driver imports only ntoskrnl/hal. Same compiler flags as agxkmd (/W4 /WX) and the same test certificate.
rem Last line: "agxsys: build ok sys=<bytes> cat=ok" or "agxsys: build FAILED".
setlocal
pushd "%~dp0.."
if not defined WDKINC goto :fail
if not defined WDKLIB goto :fail
if not exist obj\sys mkdir obj\sys

cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /Zi /O2 /GS- /D_ARM64_ ^
   /I msvc /I core /I wddm /I sys /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /Fo:obj\sys\ sys\*.c core\*.c wddm\agx_os_wdm.c || goto :fail
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\sys\agxsys.sys /map:obj\sys\agxsys.map /debug /nodefaultlib ^
   obj\sys\*.obj /libpath:"%WDKLIB%" ntoskrnl.lib hal.lib wdmsec.lib libcntpr.lib BufferOverflowFastFailK.lib || goto :fail

copy /y sys\agxsys.inf obj\sys\agxsys.inf >nul || goto :fail
stampinf -f obj\sys\agxsys.inf -d * -v 1.0.0.0 || goto :fail
Inf2Cat /driver:obj\sys /os:10_NI_ARM64 || goto :fail
if not exist agxkmd-test.pfx goto :fail
powershell -NoProfile -ExecutionPolicy Bypass -File sign.ps1 agxkmd-test.pfx agxkmd obj\sys\agxsys.sys obj\sys\agxsys.cat || goto :fail
for %%F in (obj\sys\agxsys.sys) do echo agxsys: build ok sys=%%~zF cat=ok
popd
exit /b 0
:fail
echo agxsys: build FAILED
popd
exit /b 1
