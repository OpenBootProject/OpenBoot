@echo off
rem control set: the same HLSL as DXIL SM6.0 by DXC (what a D3D12 app would hand the UMD), dxil\*.cso ; run on build-vm in this directory
set DXC=C:\dxc\bin\x64\dxc.exe
mkdir dxil 2>nul
%DXC% -nologo -T vs_6_0 -E main -Fo dxil\dwm_vs.cso dwm_vs.hlsl
%DXC% -nologo -T ps_6_0 -E main -Fo dxil\dwm_ps.cso dwm_ps.hlsl
%DXC% -nologo -T vs_6_0 -E main -Fo dxil\quad_vs.cso quad_vs.hlsl
%DXC% -nologo -T ps_6_0 -E main -Fo dxil\quad_ps.cso quad_ps.hlsl
%DXC% -nologo -T ps_6_0 -E main -Fo dxil\blend_ps.cso blend_ps.hlsl
%DXC% -nologo -T cs_6_0 -E main -Fo dxil\cs_copy.cso cs_copy.hlsl
%DXC% -nologo -T cs_6_0 -E main -Fo dxil\cs_tex.cso cs_tex.hlsl
