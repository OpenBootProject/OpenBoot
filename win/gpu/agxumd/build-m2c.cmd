@echo off
if not defined AGX_BROOT set "AGX_BROOT=C:\build"
if not defined AGX_EWDKENV set "AGX_EWDKENV=C:\tools\ewdk-env.cmd"
rem agxumd-m2c: unsigned ARM64 build of agxumd.dll (D3D12 user-mode driver, exports OpenAdapter12), run on the
rem build VM by build-m2-vm.sh.  Usage: build-m2c.cmd [arm64|x64]  (default arm64; x64 is for umd_harness.exe on any Windows box).
rem RUNTIME COMPILE: links the native shader compiler.  Inputs (build-time paths, never committed): %AGX3C_LIB_DIR% (default %AGX_BROOT%\agx3cnative\out-ARCH, where tools\agx3c\native\win\build-native.cmd leaves it) holding agx3c.lib, and %DXIL_LIB_DIR% (default %AGX_BROOT%\dxilfe\ARCH)
rem holding dxil-spirv.lib and mesa-nir-vtn.lib; headers are third_party\agx3c (SOURCE.txt names the compiler commit).  agx3_plat_umd.c replaces the library's agx3_plat.o (per-call fault guard).
rem NOCOMPILER=1 builds without them (the pack-only DLL: the size baseline). Plain cl/link like win/gpu/agxkmd/build-night.cmd. Nothing is signed or installed.
rem G0-ARM64X: build-m2c.cmd arm64x = ONE ARM64X agxumd.dll (arm64 half = the default arm64 compile, EC half = the same sources /arm64EC, link /machine:arm64x) in obj_x\ (the default arm64 / x64 output is not touched).
rem   Needs the EC libs next to the arm64 ones: %AGX3C_LIB_DIR_EC% (default %AGX_BROOT%\agx3cnative\out-arm64ec: agx3c.lib) and %DXIL_LIB_DIR_EC% (default %AGX_BROOT%\dxilfe\arm64ec), see tools/agxpkg/arm64x/.
setlocal
if "%1"=="x64" (call %AGX_EWDKENV% amd64 >nul 2>&1) else (call %AGX_EWDKENV% x86_arm64 >nul 2>&1)
@echo off
if "%1"=="x64" (set LA=x64& set DARCH=_AMD64_& set MACH=x64& set OBJ=obj_x64) else (set LA=arm64& set DARCH=_ARM64_& set MACH=arm64& set OBJ=obj)
set ECX=0
if "%1"=="arm64x" set ECX=1
if "%ECX%"=="1" (set OBJ=obj_x)
if "%ECX%"=="1" (set MACH=arm64x)
set ECOBJ=
set ECLIBS=
if "%ECX%"=="1" (set ECOBJ=%OBJ%\ec\*.obj)
if "%NOCOMPILER%"=="1" (set OBJ=%OBJ%_nc)
if not "%AGX3C_LIB_ROOT%"=="" set AGX3C_LIB_DIR=%AGX3C_LIB_ROOT%\out-%LA%
if "%AGX3C_LIB_DIR%"=="" set AGX3C_LIB_DIR=%AGX_BROOT%\agx3cnative\out-%LA%
if "%DXIL_LIB_DIR%"=="" set DXIL_LIB_DIR=%AGX_BROOT%\dxilfe\%LA%
if "%NOCOMPILER%"=="1" (set CDEF=& set CSRC=agxumd_rtc.c agxumd_bind.c agxumd_pipe.c& set CLIBS=) else (set CDEF=/DAGXUMD_WITH_AGX3C& set CSRC=agxumd_rtc.c agxumd_bind.c agxumd_pipe.c agx3_plat_umd.c& set CLIBS=%AGX3C_LIB_DIR%\agx3c.lib %DXIL_LIB_DIR%\dxil-spirv.lib %DXIL_LIB_DIR%\mesa-nir-vtn.lib synchronization.lib)
if "%AGX3C_LIB_DIR_EC%"=="" set AGX3C_LIB_DIR_EC=%AGX_BROOT%\agx3cnative\out-arm64ec
if "%DXIL_LIB_DIR_EC%"=="" set DXIL_LIB_DIR_EC=%AGX_BROOT%\dxilfe\arm64ec
set CLIBS_EC=%AGX3C_LIB_DIR_EC%\agx3c.lib %DXIL_LIB_DIR_EC%\dxil-spirv.lib %DXIL_LIB_DIR_EC%\mesa-nir-vtn.lib synchronization.lib
if "%ECX%"=="1" (set ECLIBS=%CLIBS_EC%)
rem DEVLANE.md: AGX_UMD_DEVLANE=1 builds the dev-lane forwarder in (test-box packages only); unset = the release DLL, byte-identical
if "%AGX_UMD_DEVLANE%"=="1" set CDEF=%CDEF% /DAGX_UMD_DEVLANE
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
set SRCS=agxumd_dcache.c agx_submit_abi.c agxumd_cmd.c agxumd_shader.c agxumd_dxbc.c agxumd_gen.c agxumd_gen1.c agxumd_progpack.c agxumd_props.c agxumd_front.c agxumd_cdisp.c agxumd_cfront.c agxumd_cs.c agxumd_d3d11.c agxumd_d3d11dev.c agxumd_d11res.c agxumd_d11ctx.c agxumd_d11state.c agxumd_prerast.c agxumd_d11dxgi.c agxumd_video.c agxumd_avd_h264.c agxumd_avd_hevc.c agxumd_vdec.c agxumd_vdec11.c agxumd_fmt.c agxumd_layout.c agxumd_fmt_hw.c agxumd_texdesc.c agxumd_smpdesc.c agxumd_gg.c agxumd_skip.c agxumd_msaa.c agxumd_scene.c agxumd_core_stub.c agxumd_m2.c %M2PACK% %M2VPACK% core\agx_render_replay.c core\agx_fbc.c agxumd_win_unity.c
set XSRC=
if "%ECX%"=="1" (set XSRC=agxumd_x_threads.c)
echo ---- cl
cl /nologo /c /std:c11 /W4 /WX /Zi /O2 /GS /MT /D%DARCH% %CDEF% ^
   /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" ^
   /Fo:%OBJ%\ /Fd:%OBJ%\vc.pdb ^
   /I core /I third_party\agx3c ^
   %CSRC% %SRCS% %XSRC% || goto :fail
if "%ECX%"=="1" (
echo ---- cl arm64EC
mkdir %OBJ%\ec
cl /arm64EC /nologo /c /std:c11 /W4 /WX /Zi /O2 /GS /MT %CDEF% ^
   /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" ^
   /Fo:%OBJ%\ec\ /Fd:%OBJ%\ec\vc.pdb ^
   /I core /I third_party\agx3c ^
   %CSRC% %SRCS% %XSRC% || goto :fail
)
echo ---- cl generated headers (compile only, not linked)
if not exist obj_chk mkdir obj_chk
cl /nologo /c /std:c11 /W4 /WX /O2 /MT /D%DARCH% /I "%WDKINC%\ucrt" /Fo:obj_chk\ agxumd_genhdr_check.c || goto :fail
echo ---- link
link /nologo /dll /out:%OBJ%\agxumd.dll /pdb:%OBJ%\agxumd.pdb /debug /incremental:no /opt:ref /opt:icf /map:%OBJ%\agxumd.map /export:OpenAdapter12 /machine:%MACH% ^
   %OBJ%\*.obj %ECOBJ% %CLIBS% %ECLIBS% kernel32.lib advapi32.lib ole32.lib || goto :fail
echo ---- dumpbin /exports
dumpbin /nologo /exports %OBJ%\agxumd.dll
echo ---- dumpbin /headers (machine, subsystem)
dumpbin /nologo /headers %OBJ%\agxumd.dll | findstr /i "machine subsystem DLL"
echo ---- dumpbin /dependents
dumpbin /nologo /dependents %OBJ%\agxumd.dll
echo ---- sha256
for %%F in (%OBJ%\agxumd.dll %OBJ%\agxumd.pdb) do (if exist %%F (echo %%F & certutil -hashfile %%F SHA256 | findstr /v /i "hash CertUtil"))
for %%F in (%OBJ%\agxumd.dll) do echo agxumd-m2c: build ok dll=%%~zF
exit /b 0
:fail
echo agxumd-m2c: build FAILED
exit /b 1
