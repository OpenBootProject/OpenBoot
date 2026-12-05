@echo off
rem agxumd-night: unsigned ARM64 build of agxumd.dll (D3D12 user-mode driver, exports OpenAdapter12), run on the
rem build VM by build-vm.sh. Plain cl/link like win/gpu/agxkmd/build-night.cmd. Nothing is signed or installed.
setlocal
call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1
@echo off
cd /d "%~dp0"
if exist obj rmdir /s /q obj
mkdir obj
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set WDKLIBROOT=%WDKContentRoot%Lib\%Version_Number%
set LIB=%LIB%;%WDKLIBROOT%\ucrt\arm64;%WDKLIBROOT%\um\arm64
echo ---- env: Version_Number=%Version_Number% WDKContentRoot=%WDKContentRoot%
echo ---- cl version
cl 2>&1 | findstr /i "version"
echo ---- cl
cl /nologo /c /std:c11 /W4 /WX /Zi /O2 /GS /MT /D_ARM64_ ^
   /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared" ^
   /Fo:obj\ /Fd:obj\vc.pdb ^
   /I core ^
   agx_submit_abi.c agxumd_cmd.c agxumd_shader.c agxumd_dxbc.c agxumd_gen.c agxumd_gen1.c agxumd_progpack.c agxumd_props.c agxumd_front.c agxumd_d3d11.c agxumd_d3d11dev.c agxumd_d11res.c agxumd_d11ctx.c agxumd_d11state.c agxumd_prerast.c agxumd_d11dxgi.c agxumd_scene.c agxumd_core_stub.c core\agx_render_replay.c agxumd_win_unity.c || goto :fail
echo ---- cl generated headers (compile only, not linked)
mkdir obj_chk
cl /nologo /c /std:c11 /W4 /WX /O2 /MT /D_ARM64_ /I "%WDKINC%\ucrt" /Fo:obj_chk\ agxumd_genhdr_check.c || goto :fail
echo ---- link
link /nologo /dll /out:obj\agxumd.dll /pdb:obj\agxumd.pdb /debug /incremental:no /opt:ref /opt:icf /map:obj\agxumd.map /export:OpenAdapter12 /machine:arm64 ^
   obj\*.obj kernel32.lib advapi32.lib ole32.lib || goto :fail
echo ---- dumpbin /exports
dumpbin /nologo /exports obj\agxumd.dll
echo ---- dumpbin /headers (machine, subsystem)
dumpbin /nologo /headers obj\agxumd.dll | findstr /i "machine subsystem DLL"
echo ---- dumpbin /dependents
dumpbin /nologo /dependents obj\agxumd.dll
echo ---- sha256
for %%F in (obj\agxumd.dll obj\agxumd.pdb) do (if exist %%F (echo %%F & certutil -hashfile %%F SHA256 | findstr /v /i "hash CertUtil"))
for %%F in (obj\agxumd.dll) do echo agxumd-night: build ok dll=%%~zF
exit /b 0
:fail
echo agxumd-night: build FAILED
exit /b 1
