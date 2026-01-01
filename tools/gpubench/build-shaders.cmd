@echo off
rem Compile shaders\gpubench.hlsl to prebuilt\dxil\*.dxil (D3D12) and prebuilt\spv\*.spv (for SPIRV-Cross -> MSL).
rem Needs a DXC release with SPIR-V codegen (the SDK's dxc.exe has none): set DXC to its dxc.exe.
setlocal
if "%DXC%"=="" set DXC=C:\gpubench\tools\dxc\bin\x64\dxc.exe
cd /d "%~dp0"
if not exist prebuilt\dxil mkdir prebuilt\dxil
if not exist prebuilt\spv mkdir prebuilt\spv
for /f "tokens=1,2" %%a in (shaders\entries.txt) do (
  "%DXC%" -nologo -T %%a_6_0 -E %%b shaders\gpubench.hlsl -Fo prebuilt\dxil\%%b.dxil || exit /b 1
  "%DXC%" -nologo -spirv -fspv-target-env=vulkan1.1 -T %%a_6_0 -E %%b shaders\gpubench.hlsl -Fo prebuilt\spv\%%b.spv || exit /b 1
)
echo shaders ok
