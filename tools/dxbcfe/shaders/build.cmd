@echo off
rem fxc (EWDK) SM5.0 corpus -> dxbc\*.dxbc ; run on build-vm in this directory
set FXC="E:\Program Files\Windows Kits\10\bin\10.0.28000.0\x64\fxc.exe"
mkdir dxbc 2>nul
%FXC% /nologo /T vs_5_0 /E main /Fo dxbc\dwm_vs.dxbc dwm_vs.hlsl
%FXC% /nologo /T ps_5_0 /E main /Fo dxbc\dwm_ps.dxbc dwm_ps.hlsl
%FXC% /nologo /T vs_5_0 /E main /Fo dxbc\quad_vs.dxbc quad_vs.hlsl
%FXC% /nologo /T ps_5_0 /E main /Fo dxbc\quad_ps.dxbc quad_ps.hlsl
%FXC% /nologo /T ps_5_0 /E main /Fo dxbc\blend_ps.dxbc blend_ps.hlsl
%FXC% /nologo /T cs_5_0 /E main /Fo dxbc\cs_copy.dxbc cs_copy.hlsl
%FXC% /nologo /T cs_5_0 /E main /Fo dxbc\cs_tex.dxbc cs_tex.hlsl
