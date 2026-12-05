@echo off
rem agxkmd-night: unsigned ARM64 build of agxkmd.sys + INF checks, run on the build VM by build-vm.sh. Nothing is signed or installed.
rem Same cl/link flags as build.cmd (the main agxkmd line), /W4 /WX. Output in obj\ ; logs are written by the caller.
setlocal
call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1
@echo off
cd /d "%~dp0"
if exist obj rmdir /s /q obj
mkdir obj
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIB=%WDKContentRoot%Lib\%Version_Number%\km\arm64
echo ---- env: Version_Number=%Version_Number% WDKContentRoot=%WDKContentRoot%
echo ---- cl version
cl 2>&1 | findstr /i "version"
echo ---- cl
cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /Zi /O2 /GS- /D_ARM64_ /DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_0 ^
   /I msvc /I core /I wddm /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /Fo:obj\ core\*.c wddm\*.c || goto :fail
echo ---- link
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\agxkmd.sys /debug /nodefaultlib /map:obj\agxkmd.map ^
   obj\*.obj /libpath:"%WDKLIB%" displib.lib ntoskrnl.lib hal.lib libcntpr.lib BufferOverflowFastFailK.lib || goto :fail
rem agxsys (the plain WDM host of the same core, sys\agx_sys.c): compiled and linked unsigned, same flags, objects in obj\sys so the agxkmd link above never sees them
echo ---- cl agxsys
mkdir obj\sys
cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /Zi /O2 /GS- /D_ARM64_ ^
   /I msvc /I core /I wddm /I sys /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /Fo:obj\sys\ sys\*.c core\*.c wddm\agx_os_wdm.c || goto :fail
echo ---- link agxsys
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\sys\agxsys.sys /map:obj\sys\agxsys.map /debug /nodefaultlib ^
   obj\sys\*.obj /libpath:"%WDKLIB%" ntoskrnl.lib hal.lib libcntpr.lib BufferOverflowFastFailK.lib || goto :fail
for %%F in (obj\sys\agxsys.sys) do echo agxsys-night: build ok sys=%%~zF
echo ---- infverif /v /w agxkmd.inf (source INF: the 0.0.0.0 DriverVer placeholder is rejected until stampinf runs)
infverif /v /w agxkmd.inf
echo ---- infverif source rc=%errorlevel%
mkdir obj\pkg
copy /y agxkmd.inf obj\pkg\agxkmd.inf >nul
copy /y obj\agxkmd.sys obj\pkg\agxkmd.sys >nul
echo ---- stampinf
stampinf -f obj\pkg\agxkmd.inf -d * -v 1.0.0.0 -a arm64 || goto :fail
echo ---- infverif /v /w stamped
infverif /v /w obj\pkg\agxkmd.inf
echo ---- infverif stamped rc=%errorlevel%
rem 10_NI_ARM64 = Windows 11 22H2, 10_GE_ARM64 = Windows 11 24H2 (26100); `Inf2Cat /?` lists them
echo ---- infverif /v /k obj\pkg\agxkmd.inf
infverif /v /k obj\pkg\agxkmd.inf
echo ---- infverif /k stamped rc=%errorlevel%
echo ---- Inf2Cat
Inf2Cat /driver:obj\pkg /os:10_NI_ARM64,10_GE_ARM64 /verbose
echo ---- Inf2Cat rc=%errorlevel%
echo ---- sha256
for %%F in (obj\agxkmd.sys obj\agxkmd.pdb obj\pkg\agxkmd.inf obj\pkg\agxkmd.cat) do (if exist %%F (echo %%F & certutil -hashfile %%F SHA256 | findstr /v /i "hash CertUtil"))
for %%F in (obj\agxkmd.sys) do echo agxkmd-night: build ok sys=%%~zF
exit /b 0
:fail
echo agxkmd-night: build FAILED
exit /b 1
