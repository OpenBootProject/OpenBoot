@echo off
if not defined AGX_BROOT set "AGX_BROOT=C:\build"
if not defined AGX_EWDKENV set "AGX_EWDKENV=C:\tools\ewdk-env.cmd"
rem agxkmd-m1: UNSIGNED ARM64 build of agxkmd.sys (the render-only WDDM miniport, milestone M1) + agxlog.exe + INF checks + catalog, run on the build VM by build-agxkmd-m1-vm.sh.
rem Source set: wddm\*.c core\*.c (the wildcards of build.cmd), /W4 /WX, DXGKDDI_INTERFACE_VERSION_WDDM3_0 of the 28000 headers. NOT the signing steps of build.cmd: no test certificate, no sign.ps1, no signtool, no certificate store, no install.
rem Output in obj\ (package in obj\pkg). Env: AGXKMD_INFVER (default 1.1.0.0), AGXKMD_DEFS (e.g. /DAGXKMD_BUILD_TAG=\"m1-001\").
setlocal
if "%AGXKMD_INFVER%"=="" set AGXKMD_INFVER=1.1.0.0
call %AGX_EWDKENV% x86_arm64 >nul 2>&1
@echo off
cd /d "%~dp0"
if exist obj rmdir /s /q obj
mkdir obj
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIB=%WDKContentRoot%Lib\%Version_Number%\km\arm64
echo ---- env: Version_Number=%Version_Number% WDKContentRoot=%WDKContentRoot%
echo ---- cl version
cl 2>&1 | findstr /i "version"
echo ---- cl agxkmd
cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /Zi /O2 /GS- /D_ARM64_ /DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_0 %AGXKMD_DEFS% ^
   /I msvc /I core /I wddm /I sys /I avd /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /DAGX_HVC_ASM /Fo:obj\ /Fd:obj\agxkmd-cl.pdb core\*.c wddm\*.c || goto :fail
rem AVD-WDDM.md B1: node 1 (the AVD video decoder): the pure half avd\*.c and the moved avdkmd core avd\core\*.c (avd_*, no name clashes with core\agx_*)
echo ---- cl avd
cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /Zi /O2 /GS- /D_ARM64_ /DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_0 %AGXKMD_DEFS% ^
   /I msvc /I avd /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /Fo:obj\ /Fd:obj\agxkmd-avd-cl.pdb avd\*.c avd\core\*.c || goto :fail
rem TLB.md: AgxHvcRegs (the OpenBoot monitor's GPU TLB invalidate call); ksarm64.h is C-preprocessor syntax: cl /EP first, then armasm64 (the obhid route)
echo ---- armasm64 agx_hvc_msvc
cl /nologo /EP /D_ARM64_ /DARM64 /I "%WDKINC%\shared" wddm\agx_hvc_msvc.asm > obj\agx_hvc_msvc.i || goto :fail
armasm64 -nologo -machine ARM64 obj\agx_hvc_msvc.i -o obj\agx_hvc_msvc.obj || goto :fail
echo ---- link agxkmd
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\agxkmd.sys /map:obj\agxkmd.map /debug /nodefaultlib ^
   obj\*.obj /libpath:"%WDKLIB%" displib.lib ntoskrnl.lib hal.lib wdmsec.lib libcntpr.lib BufferOverflowFastFailK.lib || goto :fail
rem agxlog.exe: the user-mode log reader / rerun tool (tools\agxlog.c), ARM64 console program, plain C, system libraries only; same /W4 /WX.
echo ---- cl agxlog
set WDKUMLIB=%WDKContentRoot%Lib\%Version_Number%\um\arm64
set WDKUCRTLIB=%WDKContentRoot%Lib\%Version_Number%\ucrt\arm64
mkdir obj\agxlog
cl /nologo /c /std:c11 /W4 /WX /O2 /MT /Zi /D_ARM64_ /DWIN32_LEAN_AND_MEAN /I tools /I core /I sys /I "%WDKINC%\um" /I "%WDKINC%\shared" /I "%WDKINC%\ucrt" ^
   /Fo:obj\agxlog\ /Fd:obj\agxlog\agxlog.pdb tools\agxlog.c core\agx_pcr.c || goto :fail
link /nologo /subsystem:console /out:obj\agxlog.exe /debug /libpath:"%WDKUMLIB%" /libpath:"%WDKUCRTLIB%" obj\agxlog\agxlog.obj obj\agxlog\agx_pcr.obj cfgmgr32.lib advapi32.lib kernel32.lib || goto :fail
rem agxavd.exe: the node-1 self-test tool (avdctl's job loaders and md5 checks over the 'AVDE' escape, AVD-WDDM.md B1)
echo ---- cl agxavd
mkdir obj\agxavd
cl /nologo /c /std:c11 /W4 /WX /O2 /MT /Zi /D_ARM64_ /DWIN32_LEAN_AND_MEAN /I avd /I "%WDKINC%\um" /I "%WDKINC%\shared" /I "%WDKINC%\ucrt" ^
   /Fo:obj\agxavd\ /Fd:obj\agxavd\agxavd.pdb avd\tool\agxavd.c || goto :fail
link /nologo /subsystem:console /out:obj\agxavd.exe /debug /libpath:"%WDKUMLIB%" /libpath:"%WDKUCRTLIB%" obj\agxavd\agxavd.obj gdi32.lib bcrypt.lib advapi32.lib kernel32.lib || goto :fail
rem agxvdec.exe: one H.264 frame by a user-mode node-1 job on the dart-avd0 mirror (D3DKMT device / paging queue / node-1 context / allocations, AVD-WDDM.md B1 part 2)
echo ---- cl agxvdec
mkdir obj\agxvdec
cl /nologo /c /std:c11 /W4 /WX /O2 /MT /Zi /D_ARM64_ /DWIN32_LEAN_AND_MEAN /I avd /I "%WDKINC%\um" /I "%WDKINC%\shared" /I "%WDKINC%\ucrt" ^
   /Fo:obj\agxvdec\ /Fd:obj\agxvdec\agxvdec.pdb avd\tool\agxvdec.c || goto :fail
link /nologo /subsystem:console /out:obj\agxvdec.exe /debug /libpath:"%WDKUMLIB%" /libpath:"%WDKUCRTLIB%" obj\agxvdec\agxvdec.obj gdi32.lib bcrypt.lib advapi32.lib kernel32.lib || goto :fail
mkdir obj\pkg
copy /y agxkmd.inf obj\pkg\agxkmd.inf >nul
copy /y obj\agxkmd.sys obj\pkg\agxkmd.sys >nul
echo ---- infverif /v /w source INF (the DriverVer placeholder is rejected until stampinf runs)
infverif /v /w agxkmd.inf
echo ---- infverif source rc=%errorlevel%
echo ---- stampinf
stampinf -f obj\pkg\agxkmd.inf -d * -v %AGXKMD_INFVER% -a arm64 || goto :fail
echo ---- infverif /v /w stamped
infverif /v /w obj\pkg\agxkmd.inf
echo ---- infverif stamped rc=%errorlevel%
echo ---- infverif /v /k stamped
infverif /v /k obj\pkg\agxkmd.inf
echo ---- infverif /k stamped rc=%errorlevel%
rem 10_NI_ARM64 = Windows 11 22H2, 10_GE_ARM64 = Windows 11 24H2 (26100): the pair of the agxsys packages. Inf2Cat writes an UNSIGNED catalog.
echo ---- Inf2Cat
Inf2Cat /driver:obj\pkg /os:10_NI_ARM64,10_GE_ARM64 /verbose
echo ---- Inf2Cat rc=%errorlevel%
echo ---- sha256
for %%F in (obj\agxlog.exe obj\agxavd.exe obj\agxvdec.exe obj\agxkmd.sys obj\agxkmd.pdb obj\agxkmd.map obj\pkg\agxkmd.inf obj\pkg\agxkmd.cat) do (if exist %%F (echo %%F & certutil -hashfile %%F SHA256 | findstr /v /i "hash CertUtil"))
echo ---- imports of agxkmd.sys
dumpbin /imports obj\agxkmd.sys | findstr /i "dll"
for %%F in (obj\agxkmd.sys) do echo agxkmd-m1: build ok sys=%%~zF
exit /b 0
:fail
echo agxkmd-m1: build FAILED
exit /b 1
