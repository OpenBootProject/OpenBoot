@echo off
rem agxsys-r: UNSIGNED ARM64 build of agxsys.sys (the plain WDM host of the agxkmd core, sys\agx_sys.c) + INF checks + catalog, run on the build VM
rem by build-agxsys-r-vm.sh (task H part B). Same cl/link flags and the same source set as sys\build-sys.cmd (sys\*.c core\*.c wddm\agx_os_wdm.c, /W4 /WX);
rem NOT the signing steps of build-sys.cmd: no test certificate, no sign.ps1, no signtool, no certificate store, no install. Output in obj\ (package in obj\pkg).
setlocal
if "%AGXSYS_INFVER%"=="" set AGXSYS_INFVER=1.0.0.0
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
echo ---- cl agxsys
cl /nologo /c /kernel /X /std:c11 /W4 /WX /wd4324 /Zi /O2 /GS- /D_ARM64_ %AGXSYS_DEFS% ^
   /I msvc /I core /I wddm /I sys /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared" ^
   /Fo:obj\ sys\*.c core\*.c wddm\agx_os_wdm.c || goto :fail
echo ---- link agxsys
link /nologo /driver /subsystem:native /entry:DriverEntry /out:obj\agxsys.sys /map:obj\agxsys.map /debug /nodefaultlib ^
   obj\*.obj /libpath:"%WDKLIB%" ntoskrnl.lib hal.lib wdmsec.lib libcntpr.lib BufferOverflowFastFailK.lib || goto :fail
rem agxlog.exe: the user-mode log reader / rerun tool (tools\agxlog.c), ARM64 console program, plain C, system libraries only; same /W4 /WX.
echo ---- cl agxlog
set WDKUMLIB=%WDKContentRoot%Lib\%Version_Number%\um\arm64
set WDKUCRTLIB=%WDKContentRoot%Lib\%Version_Number%\ucrt\arm64
mkdir obj\agxlog
cl /nologo /c /std:c11 /W4 /WX /O2 /MT /Zi /D_ARM64_ /DWIN32_LEAN_AND_MEAN /I tools /I core /I sys /I "%WDKINC%\um" /I "%WDKINC%\shared" /I "%WDKINC%\ucrt" ^
   /Fo:obj\agxlog\ /Fd:obj\agxlog\agxlog.pdb tools\agxlog.c || goto :fail
link /nologo /subsystem:console /out:obj\agxlog.exe /debug /libpath:"%WDKUMLIB%" /libpath:"%WDKUCRTLIB%" obj\agxlog\agxlog.obj cfgmgr32.lib kernel32.lib || goto :fail
mkdir obj\pkg
copy /y sys\agxsys.inf obj\pkg\agxsys.inf >nul
copy /y obj\agxsys.sys obj\pkg\agxsys.sys >nul
echo ---- infverif /v /w source INF (the 0.0.0.0 DriverVer placeholder is rejected until stampinf runs)
infverif /v /w sys\agxsys.inf
echo ---- infverif source rc=%errorlevel%
echo ---- stampinf
stampinf -f obj\pkg\agxsys.inf -d * -v %AGXSYS_INFVER% -a arm64 || goto :fail
echo ---- infverif /v /w stamped
infverif /v /w obj\pkg\agxsys.inf
echo ---- infverif stamped rc=%errorlevel%
echo ---- infverif /v /k stamped
infverif /v /k obj\pkg\agxsys.inf
echo ---- infverif /k stamped rc=%errorlevel%
rem 10_NI_ARM64 = Windows 11 22H2, 10_GE_ARM64 = Windows 11 24H2 (26100): the pair of the earlier agxsys packages (drivers-agxsys-659d0b77.conf). Inf2Cat writes an UNSIGNED catalog.
echo ---- Inf2Cat
Inf2Cat /driver:obj\pkg /os:10_NI_ARM64,10_GE_ARM64 /verbose
echo ---- Inf2Cat rc=%errorlevel%
echo ---- sha256
for %%F in (obj\agxlog.exe obj\agxsys.sys obj\agxsys.pdb obj\agxsys.map obj\pkg\agxsys.inf obj\pkg\agxsys.cat) do (if exist %%F (echo %%F & certutil -hashfile %%F SHA256 | findstr /v /i "hash CertUtil"))
for %%F in (obj\agxsys.sys) do echo agxsys-r: build ok sys=%%~zF
exit /b 0
:fail
echo agxsys-r: build FAILED
exit /b 1
