@echo off
rem agxumd-m2: unsigned ARM64 build of agxumd.dll (D3D12 user-mode driver, exports OpenAdapter12), run on the
rem build VM by build-m2-vm.sh.  Usage: build-m2.cmd [arm64|x64]  (default arm64; x64 is for umd_harness.exe on any Windows box). Plain cl/link like win/gpu/agxkmd/build-night.cmd. Nothing is signed or installed.
setlocal
if "%1"=="x64" (call C:\tools\ewdk-env.cmd amd64 >nul 2>&1) else (call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1)
@echo off
if "%1"=="x64" (set LA=x64& set DARCH=_AMD64_& set MACH=x64& set OBJ=obj_x64) else (set LA=arm64& set DARCH=_ARM64_& set MACH=arm64& set OBJ=obj)
cd /d "%~dp0"
rem M2PACK = agxumd_m2_pack_data.c (generated, embeds the program pack) when present, else the empty stub
if exist agxumd_m2_pack_data.c (set M2PACK=agxumd_m2_pack_data.c) else (set M2PACK=agxumd_m2_pack_stub.c)
if exist agxumd_m2_vpack_data.c (set M2VPACK=agxumd_m2_vpack_data.c) else (set M2VPACK=agxumd_m2_vpack_stub.c)
if exist %OBJ% rmdir /s /q %OBJ%
mkdir %OBJ%
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
set LIB=%LIB%;%WDKLIBROOT%\ucrt\%LA%;%WDKLIBROOT%\um\%LA%
echo ---- env: Version_Number=%Version_Number% WDKContentRoot=%WDKContentRoot%
echo ---- cl version
cl 2>&1 | findstr /i "version"
echo ---- cl
cl /nologo /c /std:c11 /W4 /WX /Zi /O2 /GS /MT /D%DARCH% ^
   /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" ^
   /Fo:%OBJ%\ /Fd:%OBJ%\vc.pdb ^
   /I core ^
   agx_submit_abi.c agxumd_cmd.c agxumd_shader.c agxumd_dxbc.c agxumd_gen.c agxumd_gen1.c agxumd_progpack.c agxumd_props.c agxumd_front.c agxumd_cdisp.c agxumd_cfront.c agxumd_cs.c agxumd_d3d11.c agxumd_d3d11dev.c agxumd_d11res.c agxumd_d11ctx.c agxumd_d11state.c agxumd_prerast.c agxumd_d11dxgi.c agxumd_video.c agxumd_avd_h264.c agxumd_avd_hevc.c agxumd_vdec.c agxumd_vdec11.c agxumd_fmt.c agxumd_layout.c agxumd_fmt_hw.c agxumd_texdesc.c agxumd_smpdesc.c agxumd_gg.c agxumd_skip.c agxumd_msaa.c agxumd_scene.c agxumd_core_stub.c agxumd_m2.c %M2PACK% %M2VPACK% core\agx_render_replay.c core\agx_fbc.c agxumd_win_unity.c || goto :fail
echo ---- cl generated headers (compile only, not linked)
if not exist obj_chk mkdir obj_chk
cl /nologo /c /std:c11 /W4 /WX /O2 /MT /D%DARCH% /I "%WDKINC%\ucrt" /Fo:obj_chk\ agxumd_genhdr_check.c || goto :fail
echo ---- link
link /nologo /dll /out:%OBJ%\agxumd.dll /pdb:%OBJ%\agxumd.pdb /debug /incremental:no /opt:ref /opt:icf /map:%OBJ%\agxumd.map /export:OpenAdapter12 /machine:%MACH% ^
   %OBJ%\*.obj kernel32.lib advapi32.lib ole32.lib || goto :fail
echo ---- dumpbin /exports
dumpbin /nologo /exports %OBJ%\agxumd.dll
echo ---- dumpbin /headers (machine, subsystem)
dumpbin /nologo /headers %OBJ%\agxumd.dll | findstr /i "machine subsystem DLL"
echo ---- dumpbin /dependents
dumpbin /nologo /dependents %OBJ%\agxumd.dll
echo ---- sha256
for %%F in (%OBJ%\agxumd.dll %OBJ%\agxumd.pdb) do (if exist %%F (echo %%F & certutil -hashfile %%F SHA256 | findstr /v /i "hash CertUtil"))
for %%F in (%OBJ%\agxumd.dll) do echo agxumd-m2: build ok dll=%%~zF
exit /b 0
:fail
echo agxumd-m2: build FAILED
exit /b 1
