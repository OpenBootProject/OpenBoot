@echo off
rem obans: build, package and test-sign obans.sys (boot-start Storport miniport) with the EWDK ARM64 cross environment (call C:\tools\ewdk-env.cmd x86_arm64 on the build VM; vmbuild.cmd does that).
rem build.cmd           read-only build: the driver is compiled with /DNVME_NO_WRITE=1.
rem build.cmd release   release build: the one published profile. The driver is compiled with /DOBANS_RELEASE=1, without NVME_NO_WRITE and with no gate id; obans.inf is
rem                     the read-only one (no WRITE text), obans.sys holds the text obans-profile=release. Whether it ever sends a write is decided only by the EL2
rem                     info page at run time (write flag and window); a machine without a window stays read-only. rdbench.exe is read-only.
rem build.cmd write ID  write build: the driver is compiled with /DOBANS_WRITE_GATE_ID=\"ID\" and without NVME_NO_WRITE, obans.inf carries "WRITE ID" in
rem                     the device description and the disk name, obans.sys holds the text obans-write-gate=ID. rdbench.exe is read-only in both modes.
rem Output: obj\obans.sys, obans.inf, obans.cat, obans-test.cer. Last line: "obans: build ok sys=<bytes> cat=ok" or "obans: build FAILED".
setlocal
pushd "%~dp0"
if not exist obj mkdir obj
set "OBANS_WGATE="
set "OBANS_REL="
if not "%~1"=="" if /i not "%~1"=="write" if /i not "%~1"=="release" goto :fail
if /i "%~1"=="release" if not "%~2"=="" goto :fail
if /i "%~1"=="release" set "OBANS_REL=1"
if /i "%~1"=="write" set "OBANS_WGATE=%~2"
if /i "%~1"=="write" if "%OBANS_WGATE%"=="" goto :fail
set "DRVDEF=/DNVME_NO_WRITE=1"
if defined OBANS_WGATE set "DRVDEF=/DOBANS_WRITE_GATE_ID=\"%OBANS_WGATE%\""
if defined OBANS_REL set "DRVDEF=/DOBANS_RELEASE=1"
set "BENCHDEF=/DNVME_NO_WRITE=1"
rem OBANS_NATIVE_BUILD set in the environment: the native transport (the real ANS, ACPI\OBNV0002) instead of the vANS one; the write rules above are the same
set "NATDEF="
if defined OBANS_NATIVE_BUILD set "NATDEF=/DOBANS_NATIVE=1"
echo obans: driver defines %DRVDEF%
if defined OBANS_NATIVE_BUILD echo obans: transport native %NATDEF%
echo obans: rdbench defines %BENCHDEF%
if not defined WDKContentRoot goto :fail
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIB=%WDKContentRoot%Lib\%Version_Number%\km\arm64
rem vans_regs.h: include\ next to this file on the build VM, ..\..\include in the repository
set VANS=..\..\include
if exist include set VANS=include

rem /arch:armv8.1: at armv8.0 the compiler turns _InterlockedIncrement (ObCount) into a call to a runtime helper that the kernel link does not have (LNK2019);
rem with LSE it is one inline ldadd. The target is Apple M-series (ARMv8.4 or newer), which has LSE.
cl /nologo /c /kernel /X /W4 /WX /wd4324 /Zi /O2 /GS- /arch:armv8.1 %NATDEF% /D_ARM64_ %DRVDEF% /FI obans_kernel.h ^
   /I storport /I core /I %VANS% /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /Fo:obj\ storport\obans_storport.c core\obans_core.c core\obans_scsi.c core\obans_prp.c core\obans_tags.c core\obans_guard.c core\obans_native.c core\ans_rtkit.c storport\obans_mode.c || goto :fail
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\obans.sys /debug /nodefaultlib ^
   obj\obans_storport.obj obj\obans_core.obj obj\obans_scsi.obj obj\obans_prp.obj obj\obans_tags.obj obj\obans_guard.obj obj\obans_native.obj obj\ans_rtkit.obj obj\obans_mode.obj ^
   /libpath:"%WDKLIB%" storport.lib ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib || goto :fail

rem rdbench.exe: user-mode ARM64 read-only raw-read bench for the guest. Static CRT (/MT): WinPE carries no VC runtime. The sources and headers of the
rem EL2 bench core travel as ob\src (nvme_bench_core.c/.h, nvme_tcb.c and the headers they include; ob\build\dbg_cfg.h is an empty stand-in for the Makefile-written switch header, the bench core uses none), vans_regs.h as include\.
if exist tools\rdbench.c (
  cl /nologo /W4 /WX /O2 /MT /Zi /D_ARM64_ %BENCHDEF% /DUNICODE /D_UNICODE /I tools /I ob\src /I %VANS% /I "%WDKINC%\um" /I "%WDKINC%\ucrt" /I "%WDKINC%\shared" /Fo:obj\ /Fd:obj\rdbench.pdb ^
     tools\rdbench.c tools\rdbench_core.c ob\src\nvme_bench_core.c ob\src\nvme_tcb.c ^
     /link /nologo /subsystem:console /debug /libpath:"%WDKContentRoot%Lib\%Version_Number%\um\arm64" /libpath:"%WDKContentRoot%Lib\%Version_Number%\ucrt\arm64" /out:obj\rdbench.exe || goto :fail
)

copy /y obans.inf obj\obans.inf >nul || goto :fail
if defined OBANS_WGATE powershell -NoProfile -ExecutionPolicy Bypass -File inf-mode.ps1 obans.inf obj\obans.inf %OBANS_WGATE% || goto :fail
rem stamp today's date: Inf2Cat refuses a DriverVer in the future (22.9.7)
stampinf -f obj\obans.inf -d * -v 1.0.0.0 || goto :fail
Inf2Cat /driver:obj /os:10_NI_ARM64 || goto :fail
rem test certificate: made once by mktestcert.ps1 in memory (no certificate store is touched), written to obans-test.pfx/.cer
if not exist obans-test.pfx (
  powershell -NoProfile -ExecutionPolicy Bypass -File mktestcert.ps1 || goto :fail
)
powershell -NoProfile -ExecutionPolicy Bypass -File sign.ps1 obans-test.pfx obans obj\obans.sys obj\obans.cat || goto :fail
copy /y obans-test.cer obj\obans-test.cer >nul || goto :fail
for %%F in (obj\obans.sys) do echo obans: build ok sys=%%~zF cat=ok
if defined OBANS_WGATE echo obans: WRITE build gate=%OBANS_WGATE%
if defined OBANS_REL echo obans: RELEASE build profile=release
if exist obj\rdbench.exe for %%F in (obj\rdbench.exe) do echo obans: rdbench ok exe=%%~zF
popd
exit /b 0
:fail
echo obans: build FAILED
popd
exit /b 1
