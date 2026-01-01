@echo off
rem agxdod: build, package and test-sign agxdod.sys (display-only KMDOD, design step 0). Called by build.cmd after agxkmd is built, with
rem WDKINC and WDKLIB already set; runs from the build root (the parent of dod\). Output goes to obj\dod\ so Inf2Cat and the agxkmd link
rem never see the other driver's files. The source is dod\*.c plus core\agx_fb.c (the only core module the KMDOD uses).
rem DxgkInitializeDisplayOnlyDriver comes from displib.lib as static code (agxdod.sys imports nothing from dxgkrnl.sys; displib reaches
rem \Device\DxgKrnl at run time), so vmbuild.cmd proves the link with obj\dod\agxdod.map, not with dumpbin /imports.
rem Same compiler flags as agxkmd (/W4 /WX; WDDM3_0 headers, the declared DDI version is set in agx_dod.c) and the same test certificate.
rem Last line: "agxdod: build ok sys=<bytes> cat=ok" or "agxdod: build FAILED".
setlocal
pushd "%~dp0.."
if not defined WDKINC goto :fail
if not defined WDKLIB goto :fail
if not exist obj\dod mkdir obj\dod

cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /Zi /O2 /GS- /D_ARM64_ /DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_0 ^
   /I msvc /I core /I dod /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /Fo:obj\dod\ dod\*.c core\agx_fb.c || goto :fail
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\dod\agxdod.sys /map:obj\dod\agxdod.map /debug /nodefaultlib ^
   obj\dod\*.obj /libpath:"%WDKLIB%" displib.lib ntoskrnl.lib hal.lib libcntpr.lib BufferOverflowFastFailK.lib || goto :fail

copy /y dod\agxdod.inf obj\dod\agxdod.inf >nul || goto :fail
stampinf -f obj\dod\agxdod.inf -d * -v 1.0.0.0 || goto :fail
Inf2Cat /driver:obj\dod /os:10_NI_ARM64 || goto :fail
if not exist agxkmd-test.pfx goto :fail
powershell -NoProfile -ExecutionPolicy Bypass -File sign.ps1 agxkmd-test.pfx agxkmd obj\dod\agxdod.sys obj\dod\agxdod.cat || goto :fail
for %%F in (obj\dod\agxdod.sys) do echo agxdod: build ok sys=%%~zF cat=ok
popd
exit /b 0
:fail
echo agxdod: build FAILED
popd
exit /b 1
