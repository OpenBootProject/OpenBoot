@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem SPDX-FileCopyrightText: 2026 Sasha Kot
rem Build and package one Thunderbolt driver (obtb, obatc, obhpm) for ARM64 on the Windows build VM, unsigned.
rem Usage: tb-build.cmd <driver>   run from the directory that holds win\usb\<driver>, openboot\src\tbcore and openboot\src\soc\t6050
rem and win\input\obhid\kmdf\obhid_hvc_msvc.asm (tools/win/build-tbdrivers.sh copies them to C:\build\tb). Output: out\<driver>\<driver>.sys .inf .cat; last line
rem "<driver>: build ok sys=<bytes>" or "<driver>: build FAILED". Optional env CDEFS adds compiler defines (OBTB_HW_PROBE, OBTB_BRINGUP, OBATC_PHY_SEQ, OBTB_USB3, OBTB_PCIE, OBTB_EVENTS, OBTB_DP, OBTB_DPFWD; OBTB_DPFWD needs OBTB_DP, the sources are the same: the DP forwarding code sits in obtb_bringup.c / obtb_irq.c / obtb_events.c under it).
setlocal
call C:\tools\ewdk-env.cmd x86_arm64
@echo off
cd /d "%~dp0"
set D=%1
if "%D%"=="" goto :fail
set OUT=out\%D%
if exist %OUT% rmdir /s /q %OUT%
mkdir %OUT%
set KMDF=1.33
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIB=%WDKContentRoot%Lib\%Version_Number%\km\arm64
set WDFINC=%WDKContentRoot%Include\wdf\kmdf\%KMDF%
set WDFLIB=%WDKContentRoot%Lib\wdf\kmdf\arm64\%KMDF%
set TBC=openboot\src\tbcore
set SOC=openboot\src\soc\t6050
set COMMON=/nologo /c /kernel /X /Zi /O2 /GS- /D_ARM64_ /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33 %CDEFS% /I "%WDFINC%" /I "%WDKINC%\km" /I "%WDKINC%\km\crt" /I "%WDKINC%\shared"
set INCS=/I win\usb\obtb\kmdf\shim /I win\usb\obhpm\core /I win\usb\obatc\core /I win\usb\obtb\core /I win\usb\%D%\kmdf /I %TBC% /I %SOC%
set GLUE=/W4 /WX /wd4324
set CORE=/W3

if "%D%"=="obhpm" (
  cl %COMMON% %GLUE% %INCS% /Fo:%OUT%\ win\usb\obhpm\kmdf\obhpm_drv.c || goto :fail
) else if "%D%"=="obatc" (
  cl %COMMON% %GLUE% %INCS% /Fo:%OUT%\ win\usb\obatc\kmdf\obatc_drv.c || goto :fail
  cl %COMMON% %GLUE% %INCS% /Fo:%OUT%\ win\usb\obtb\kmdf\obtb_el2_km.c || goto :fail
  cl %COMMON% %CORE% %INCS% /Fo:%OUT%\ win\usb\obatc\core\obatc_state.c win\usb\obatc\core\obatc_rows.c win\usb\obatc\core\obatc_phycpu.c win\usb\obatc\core\obatc_u3.c win\usb\obtb\core\oblog.c win\usb\obtb\core\obtb_dsd.c win\usb\obtb\core\obtb_el2.c %SOC%\tb_phy_cio_seq.c %SOC%\tb_pmgr_ps.c %SOC%\usb_ss_pipe.c || goto :fail
  call :hvc || goto :fail
) else if "%D%"=="obtb" (
  cl %COMMON% %GLUE% %INCS% /Fo:%OUT%\ win\usb\obtb\kmdf\obtb_drv.c win\usb\obtb\kmdf\obtb_ops.c win\usb\obtb\kmdf\obtb_bringup.c win\usb\obtb\kmdf\obtb_irq.c win\usb\obtb\kmdf\obtb_events.c win\usb\obtb\kmdf\obtb_el2_km.c || goto :fail
  cl %COMMON% %CORE% %INCS% /Fo:%OUT%\ win\usb\obtb\core\obtb_m3seq.c win\usb\obtb\core\obtb_ring0.c win\usb\obtb\core\obtb_cm.c win\usb\obtb\core\obtb_u3.c win\usb\obtb\core\obtb_pcie.c win\usb\obtb\core\obtb_dp.c win\usb\obtb\core\obtb_ev.c win\usb\obtb\core\obtb_rc.c win\usb\obtb\core\obtb_seq.c win\usb\obtb\core\oblog.c win\usb\obtb\core\obtb_dsd.c win\usb\obtb\core\obtb_el2.c win\usb\obtb\core\obtb_dpl.c || goto :fail
  call :hvc || goto :fail
  cl %COMMON% %CORE% %INCS% /Fo:%OUT%\ %TBC%\obcm_pkt.c %TBC%\obcm_enum.c %TBC%\obcm_event.c %TBC%\obcm_policy.c %TBC%\obcm_tunnel.c ^
     %TBC%\dp_seq.c %TBC%\acio_state.c %TBC%\cable_word.c %TBC%\rtkit_lite.c %TBC%\hpm_decode.c %SOC%\tb_pmgr_ps.c %SOC%\tb_acio_gates.c %SOC%\tb_nhi_layout.c || goto :fail
) else goto :fail

link /nologo /driver /subsystem:native /entry:FxDriverEntry /out:%OUT%\%D%.sys /debug /nodefaultlib %OUT%\*.obj ^
   /libpath:"%WDKLIB%" /libpath:"%WDFLIB%" ntoskrnl.lib hal.lib wdmsec.lib wdfldr.lib wdfdriverentry.lib BufferOverflowFastFailK.lib || goto :fail

copy /y win\usb\%D%\%D%.inf %OUT%\%D%.inf >nul || goto :fail
stampinf -f %OUT%\%D%.inf -d * -v 1.0.0.0 || goto :fail
Inf2Cat /driver:%OUT% /os:10_NI_ARM64,10_GE_ARM64 || goto :fail
echo ---- infverif /v /w
infverif /v /w %OUT%\%D%.inf
set IVRC=%errorlevel%
echo ---- infverif rc=%IVRC%
for %%F in (%OUT%\%D%.sys) do echo %D%: build ok sys=%%~zF
if not "%IVRC%"=="0" exit /b 1
exit /b 0
:fail
echo %D%: build FAILED
exit /b 1
rem the TB_PWR hypercall stub of obhid (hvc #0 on regs[0..3]); ksarm64.h is C-preprocessor syntax: cl /EP first, then armasm64
:hvc
cl /nologo /EP /D_ARM64_ /DARM64 /I"%WDKINC%\shared" win\input\obhid\kmdf\obhid_hvc_msvc.asm > %OUT%\obhid_hvc_msvc.i 2> %OUT%\armasm.log || exit /b 1
armasm64 -nologo -machine ARM64 %OUT%\obhid_hvc_msvc.i -o %OUT%\obhid_hvc_msvc.obj >> %OUT%\armasm.log 2>&1 || exit /b 1
exit /b 0
