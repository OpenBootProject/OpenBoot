@echo off
rem Same five shaders as DXBC (SM 5.1) with fxc from the EWDK (bonus: D3D12 hands SM5.x shaders to the UMD as DXBC).
set FXC="E:\Program Files\Windows Kits\10\bin\10.0.28000.0\x64\fxc.exe"
mkdir dxbc 2>nul
%FXC% /nologo /T vs_5_1 /E main /Fo dxbc\vs_passthrough.dxbc vs_passthrough.hlsl
%FXC% /nologo /T ps_5_1 /E main /Fo dxbc\ps_solid.dxbc ps_solid.hlsl
%FXC% /nologo /T ps_5_1 /E main /Fo dxbc\ps_textured.dxbc ps_textured.hlsl
%FXC% /nologo /T vs_5_1 /E main /Fo dxbc\vs_cbuffer.dxbc vs_cbuffer.hlsl
%FXC% /nologo /T cs_5_1 /E main /Fo dxbc\cs_small.dxbc cs_small.hlsl
