@echo off
rem obhid ARM64 build with the EWDK (cross cl/armasm64/link from x64). Run on the Windows build VM (see tools/win/build-obhid-vm.sh).
rem usage: obhid-build.cmd debug|release        sources in %~dp0src, output in %~dp0out\<mode>
rem Everything stays under this directory; nothing is installed or registered.
setlocal EnableExtensions
set "MODE=%~1"
if /i "%MODE%"=="debug" (set "DEFS=/DOBHID_TEST_INPUT /DDBG=1" & set "OPT=/Od" & set "INJ=core\obhid_inject.c") else if /i "%MODE%"=="release" (set "DEFS=" & set "OPT=/O2" & set "INJ=") else (echo usage: obhid-build.cmd debug^|release & exit /b 1)
call C:\tools\ewdk-env.cmd amd64 >nul 2>&1 || (echo obhid-build: EWDK environment failed & exit /b 1)

set "BASE=%~dp0"
set "KIT=%WindowsSdkDir%"
if "%KIT%"=="" set "KIT=E:\Program Files\Windows Kits\10\"
set "VER=10.0.28000.0"
set "INC=%KIT%Include\%VER%"
set "LIBKM=%KIT%Lib\%VER%\km\arm64"
set "KMDF=1.15"
set "OUT=%BASE%out\%MODE%"
if exist "%OUT%" rd /s /q "%OUT%"
mkdir "%OUT%" || exit /b 1
set "CL_ARM64=%VCToolsInstallDir%bin\Hostx64\arm64"

cd /d "%BASE%src" || exit /b 1
"%CL_ARM64%\cl.exe" /nologo /c /kernel /X /GS- /Gz /W4 /WX /wd4324 /Zi /Fd"%OUT%\obhid.pdb" /Fo"%OUT%\\" %OPT% /std:c11 ^
  /D_ARM64_ /DARM64 /D_WIN64 /DNTDDI_VERSION=0x0A00000E /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /DWINNT=1 ^
  /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=15 %DEFS% ^
  /I"%INC%\km" /I"%INC%\km\crt" /I"%INC%\shared" /I"%KIT%Include\wdf\kmdf\%KMDF%" /Icore /Ikmdf /Ishared ^
  kmdf\obhid_drv.c kmdf\obhid_hid.c kmdf\obhid_hvc.c core\obhid_core.c core\obhid_desc.c core\obhid_frame.c %INJ% ^
  core\obhid_kbd.c core\obhid_mbox.c core\obhid_ptp.c core\obhid_queue.c > "%OUT%\cl.log" 2>&1
if errorlevel 1 (echo obhid-build: cl failed, see %OUT%\cl.log & exit /b 1)

rem ksarm64.h is C-preprocessor syntax: cl /EP first, then armasm64 on the result
"%CL_ARM64%\cl.exe" /nologo /EP /D_ARM64_ /DARM64 /I"%INC%\shared" kmdf\obhid_hvc_msvc.asm > "%OUT%\obhid_hvc_msvc.i" 2> "%OUT%\armasm.log"
if errorlevel 1 (echo obhid-build: asm preprocess failed, see %OUT%\armasm.log & exit /b 1)
"%CL_ARM64%\armasm64.exe" -nologo -machine ARM64 "%OUT%\obhid_hvc_msvc.i" -o "%OUT%\obhid_hvc_msvc.obj" >> "%OUT%\armasm.log" 2>&1
if errorlevel 1 (echo obhid-build: armasm64 failed, see %OUT%\armasm.log & exit /b 1)

"%CL_ARM64%\link.exe" /nologo /OUT:"%OUT%\obhid.sys" /DRIVER /SUBSYSTEM:NATIVE /ENTRY:FxDriverEntry /NODEFAULTLIB /MACHINE:ARM64 ^
  /INTEGRITYCHECK /RELEASE /OPT:REF /OPT:ICF /MERGE:_TEXT=.text /MERGE:_PAGE=PAGE /SECTION:INIT,d /DEBUG /PDB:"%OUT%\obhid.pdb" /MAP:"%OUT%\obhid.map" ^
  /LIBPATH:"%LIBKM%" /LIBPATH:"%KIT%Lib\wdf\kmdf\arm64\%KMDF%" ^
  "%OUT%\*.obj" ntoskrnl.lib hal.lib wdfldr.lib wdfdriverentry.lib bufferoverflowfastfailk.lib > "%OUT%\link.log" 2>&1
if errorlevel 1 (echo obhid-build: link failed, see %OUT%\link.log & exit /b 1)
echo obhid-build: %MODE% ok %OUT%\obhid.sys
exit /b 0
