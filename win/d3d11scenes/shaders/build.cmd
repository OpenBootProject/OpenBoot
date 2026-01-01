@echo off
rem fxc (EWDK) SM5.0 -> dxbc\*.dxbc ; run on build-vm in this directory
set FXC="E:\Program Files\Windows Kits\10\bin\10.0.28000.0\x64\fxc.exe"
mkdir dxbc 2>nul
%FXC% /nologo /T vs_5_0 /E main /Fo dxbc\vc_vs.dxbc vc_vs.hlsl || exit /b 1
%FXC% /nologo /T ps_5_0 /E main /Fo dxbc\vc_ps.dxbc vc_ps.hlsl || exit /b 1
%FXC% /nologo /T vs_5_0 /E main /Fo dxbc\cb_vs.dxbc cb_vs.hlsl || exit /b 1
%FXC% /nologo /T vs_5_0 /E main /Fo dxbc\tx_vs.dxbc tx_vs.hlsl || exit /b 1
%FXC% /nologo /T ps_5_0 /E main /Fo dxbc\tx_ps.dxbc tx_ps.hlsl || exit /b 1
%FXC% /nologo /T cs_5_0 /E main /Fo dxbc\sb_cs.dxbc sb_cs.hlsl || exit /b 1
