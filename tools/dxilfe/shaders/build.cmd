@echo off
rem Compile the five test shaders to DXIL containers with DXC (Microsoft DXC v1.9.2609 release, x64) on build-vm.
rem usage: build.cmd <path-to-dxc.exe> ; run in this directory
set DXC=%1
%DXC% -nologo -T vs_6_0 -E main -Fo vs_passthrough.cso vs_passthrough.hlsl
%DXC% -nologo -T ps_6_0 -E main -Fo ps_solid.cso ps_solid.hlsl
%DXC% -nologo -T ps_6_0 -E main -Fo ps_textured.cso ps_textured.hlsl
%DXC% -nologo -T vs_6_0 -E main -Fo vs_cbuffer.cso vs_cbuffer.hlsl
%DXC% -nologo -T cs_6_0 -E main -Fo cs_small.cso cs_small.hlsl
