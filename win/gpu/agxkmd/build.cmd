@echo off
rem agxkmd: build, package and test-sign agxkmd.sys (render-only WDDM miniport) with the EWDK ARM64 cross environment (call C:\tools\ewdk-env.cmd x86_arm64 on the build VM; vmbuild.cmd does that).
rem core\*.c and wddm\*.c are wildcards: a new core or glue file needs no edit here. /W4 /WX stays on; a warning in core is fixed in the code, #pragma warning is allowed only in wddm\.
rem Output: obj\agxkmd.sys, agxkmd.inf, agxkmd.cat, agxkmd-test.cer. Prints "agxkmd: build ok sys=<bytes> cat=ok" or "agxkmd: build FAILED".
rem Then dod\build-dod.cmd builds the display-only KMDOD agxdod into obj\dod\ (plan T12) and prints "agxdod: build ok ..." or "agxdod: build FAILED".
setlocal
pushd "%~dp0"
if not exist obj mkdir obj
if not defined WDKContentRoot goto :fail
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIB=%WDKContentRoot%Lib\%Version_Number%\km\arm64

cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /Zi /O2 /GS- /D_ARM64_ /DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_0 ^
   /I msvc /I core /I wddm /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /Fo:obj\ core\*.c wddm\*.c || goto :fail
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\agxkmd.sys /debug /nodefaultlib ^
   obj\*.obj /libpath:"%WDKLIB%" displib.lib ntoskrnl.lib hal.lib libcntpr.lib BufferOverflowFastFailK.lib || goto :fail

copy /y agxkmd.inf obj\agxkmd.inf >nul || goto :fail
rem stamp today's date: Inf2Cat refuses a DriverVer in the future (22.9.7)
stampinf -f obj\agxkmd.inf -d * -v 1.0.0.0 || goto :fail
rem Inf2Cat walks subdirectories: a leftover obj\dod\ (agxdod, rebuilt below from nothing) must not be catalogued here
if exist obj\dod rmdir /s /q obj\dod
Inf2Cat /driver:obj /os:10_NI_ARM64 || goto :fail
rem test certificate: made once by mktestcert.ps1 in memory (no certificate store is touched), written to agxkmd-test.pfx/.cer
if not exist agxkmd-test.pfx (
  powershell -NoProfile -ExecutionPolicy Bypass -File mktestcert.ps1 || goto :fail
)
powershell -NoProfile -ExecutionPolicy Bypass -File sign.ps1 agxkmd-test.pfx agxkmd obj\agxkmd.sys obj\agxkmd.cat || goto :fail
copy /y agxkmd-test.cer obj\agxkmd-test.cer >nul || goto :fail
for %%F in (obj\agxkmd.sys) do echo agxkmd: build ok sys=%%~zF cat=ok
call dod\build-dod.cmd || goto :dodfail
rem agxsys (M2): the plain WDM host of the same core, into obj\sys\ (no displib, see sys\build-sys.cmd)
call sys\build-sys.cmd || goto :dodfail
rem H2-INIT variant (S1-B2, owner init-test consent 2026-11-16): the same sources with /DAGX_INIT_PROBE=1, packaged as
rem agxkmd-init.* — a dedicated binary whose whole StartDevice is the bounded init sequence (agx_bringup_init_probe), never
rem RTKit/ASC. The INF is the normal one with agxkmd -> agxkmd-init (service, sections, catalog, device name); the same test
rem certificate signs it. The normal binary above is untouched by this block.
rem H2-INIT3 (2026-11-16): the WinPE target is 26100, whose DDI maximum is WDDM3_2 = 0x11007 (26100 headers); the
rem 28000 WDK's WDDM3_2 = 0x11008 is a DIFFERENT value and the 28000 displib's DxgkInitialize client check rejects
rem 0x11007 (both proven by disassembly; the H2-INIT2 run
rem failed DriverEntry with 0xC0000059 on a WDDM3_0 = 0xF003 claim while the inbox BasicRender.sys on the same 26100
rem boot.wim claims 0x11007). So the init variant is compiled against the matching 26100 headers and linked against
rem the 26100 displib, staged at C:\build\wdk26100 by tools/win/build-agxkmd.sh (tools/win/fetch-wdk26100.sh). Without
rem the staging the init build fails loudly instead of silently targeting 28000.
set WDK26100=C:\build\wdk26100\Include\10.0.26100.0
set WDK26100SDK=C:\build\wdk26100\SdkInclude\10.0.26100.0\shared
set WDK26100LIB=C:\build\wdk26100\Lib\10.0.26100.0\km\arm64
if not exist "%WDK26100%\shared\d3dkmddi.h" (echo agxkmd-init: 26100 headers missing at C:\build\wdk26100 - run tools/win/build-agxkmd.sh & goto :fail)
if not exist "%WDK26100SDK%\d3dukmdt.h" (echo agxkmd-init: 26100 SDK headers missing at C:\build\wdk26100 & goto :fail)
if not exist "%WDK26100LIB%\displib.lib" (echo agxkmd-init: 26100 libs missing at C:\build\wdk26100 & goto :fail)
if not exist obj\init mkdir obj\init
rem /wd5103: 26100 km\wdm.h token-pasting (READ_REGISTER_*) trips cl C5103; the 28000 headers do not, so the flag
rem stays on the init line only.
cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /wd5103 /Zi /O2 /GS- /D_ARM64_ /DAGX_INIT_PROBE=1 /DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_2 ^
   /I msvc /I core /I wddm /I "%WDK26100%\km" /I "%WDK26100%\km\crt" /I "%WDK26100%\shared" /I "%WDK26100SDK%" ^
   /Fo:obj\init\ core\*.c wddm\*.c || goto :fail
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\init\agxkmd-init.sys /debug /nodefaultlib ^
   obj\init\*.obj /libpath:"%WDK26100LIB%" displib.lib ntoskrnl.lib hal.lib libcntpr.lib bufferoverflowfastfailk.lib || goto :fail
powershell -NoProfile -ExecutionPolicy Bypass -Command "$c = [IO.File]::ReadAllText('agxkmd.inf'); [IO.File]::WriteAllText('obj\init\agxkmd-init.inf', ($c -replace 'agxkmd','agxkmd-init'))" || goto :fail
stampinf -f obj\init\agxkmd-init.inf -d * -v 1.0.0.0 || goto :fail
Inf2Cat /driver:obj\init /os:10_NI_ARM64 || goto :fail
powershell -NoProfile -ExecutionPolicy Bypass -File sign.ps1 agxkmd-test.pfx agxkmd obj\init\agxkmd-init.sys obj\init\agxkmd-init.cat || goto :fail
for %%F in (obj\init\agxkmd-init.sys) do echo agxkmd-init: build ok sys=%%~zF cat=ok
popd
exit /b 0
:dodfail
popd
exit /b 1
:fail
echo agxkmd: build FAILED
popd
exit /b 1
