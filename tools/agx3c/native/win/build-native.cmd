@echo off
if not defined AGX_BROOT set "AGX_BROOT=C:\build"
if not defined AGX_EWDKENV set "AGX_EWDKENV=C:\tools\ewdk-env.cmd"
rem Build libagx3c (back end + typed emitter + ported encoder + drivers) and agx3cc with MSVC (EWDK) for x64 or arm64 on build-vm.
rem   build-native.cmd x64|arm64
rem Needs, staged by earlier work: %AGX_BROOT%\agxdxil\mesa-stage (Mesa headers), %AGX_BROOT%\dxilfe\<arch>\{dxil-spirv.lib, mesa-nir-vtn.lib} (tools/dxilfe/win/build-chain.cmd), %AGX_BROOT%\agxdxil\src (dxil-spirv headers),
rem and this tree staged in %AGX_BROOT%\agx3cnative (tools\agx3c\{be,nir,kernels,native}, tools\agx3enc\src\port, gen\agx3_image_data.c = tools/agx3enc/gen/image_to_c.py output, gen\agx3_ra_domains.h).
setlocal enabledelayedexpansion
set ARCH=%1
rem G0-ARM64X: "arm64ec" = the same sources compiled /arm64EC (the EC half of an ARM64X agxumd.dll); SDK libs are the arm64 ones; x64 and arm64 are unchanged
set SDKARCH=%ARCH%
if "%ARCH%"=="arm64ec" set SDKARCH=arm64
if "%ARCH%"=="x64" ( call %AGX_EWDKENV% amd64 >nul 2>&1 ) else ( call %AGX_EWDKENV% x86_arm64 >nul 2>&1 )
@echo off
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set LIB=%LIB%;%WDKContentRoot%Lib\%Version_Number%\ucrt\%SDKARCH%;%WDKContentRoot%Lib\%Version_Number%\um\%SDKARCH%
if "%AGXR%"=="" (set R=%AGX_BROOT%\agx3cnative) else (set R=%AGXR%)
if "%MS%"=="" set MS=%AGX_BROOT%\agxdxil\mesa-stage
rem MS set above
set OUT=%R%\out-%ARCH%
if exist %OUT% rmdir /s /q %OUT%
mkdir %OUT%\obj
set MINC=/I%MS%\gen\src\compiler\nir /I%MS%\mesa\src\compiler\nir /I%MS%\gen\include /I%MS%\mesa\include /I%MS%\gen\src /I%MS%\mesa\src /I%MS%\gen\src\compiler /I%MS%\mesa\src\compiler /I%MS%\gen\src\util /I%MS%\mesa\src\util /I%MS%\gen\src\util\format /I%MS%\mesa\src\util\format /I%MS%\gen\src\compiler\spirv /I%MS%\mesa\src\compiler\spirv /I%MS%\mesa\src\util\blake3 /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared"
set AINC=/I%R%\tools\agx3c\be /I%R%\tools\agx3c\kernels /I%R%\tools\agx3c\nir /I%R%\tools\agx3c\native /I%R%\tools\agx3enc\src\port /I%R%\gen /I%AGX_BROOT%\agxdxil\src
set DEFS=/DHAVE_STRUCT_TIMESPEC /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_USE_MATH_DEFINES /D_CRT_SECURE_NO_WARNINGS /DHAVE_GFX_COMPUTE /DMESA_DEBUG=0 /DNDEBUG "/DPACKAGE_VERSION=\"27.0.0-devel\"" /DAGX3_NO_FILE_IO /DAGX3C_NATIVE_LIB /DAGX3C_WITH_DXIL
if "%ARCH%"=="x64" set DEFS=!DEFS! /DBLAKE3_NO_SSE2 /DBLAKE3_NO_SSE41 /DBLAKE3_NO_AVX2 /DBLAKE3_NO_AVX512
set ECF=
if "%ARCH%"=="arm64ec" set ECF=/arm64EC
set CF=%ECF% /nologo /c /TC /std:c11 /experimental:c11atomics /Zc:preprocessor /O1 /MT /W1 /MP %DEFS% %MINC% %AINC%
cd /d %R%
rem ---- back end, NIR glue, drivers
dir /b tools\agx3c\be\*.c | findstr /v /i "agx3c_main agx3c_s4 agx3c_extra" > %OUT%\be.txt
(for /f %%f in (%OUT%\be.txt) do @echo tools\agx3c\be\%%f) > %OUT%\be.lst
(for %%f in (agx3c_pipeline agx3c_lower_continue agx3c_lower_idiv agx3c_fix_bool_consts agx3c_lower_constarr agx3c_lower_typed_buf) do @echo tools\agx3c\nir\%%f.c) >> %OUT%\be.lst
(for %%f in (agx3c_compile agx3c_emit agx3c_post agx3c_init agx3c_mctab agx3c_tmpl agx3c_dxil agx3c_stamp agx3c_texenc agx3cc) do @echo tools\agx3c\native\%%f.c) >> %OUT%\be.lst
cl %CF% /Fo:%OUT%\obj\ @%OUT%\be.lst > %OUT%\cl-be.log 2>&1
echo back end rc=%errorlevel%
rem ---- ported encoder (generated analysis tool code: pointer / integer conversion warnings are not errors here)
dir /b tools\agx3enc\src\port\agx3_port_*.c > %OUT%\enc0.txt
(for /f %%f in (%OUT%\enc0.txt) do @echo tools\agx3enc\src\port\%%f) > %OUT%\enc.lst
(for %%f in (agx3_ref agx3_plat agx3_state agx3_image) do @echo tools\agx3enc\src\port\%%f.c) >> %OUT%\enc.lst
echo gen\agx3_image_data.c >> %OUT%\enc.lst
cl %CF% /W0 /Fo:%OUT%\obj\ @%OUT%\enc.lst > %OUT%\cl-enc.log 2>&1
echo encoder rc=%errorlevel%
del %OUT%\obj\agx3cc.obj
set LIBM=
if "%ARCH%"=="arm64ec" set LIBM=/machine:arm64ec
lib /nologo %LIBM% /out:%OUT%\agx3c.lib %OUT%\obj\*.obj
echo lib rc=%errorlevel%
cl %CF% /Fo:%OUT%\agx3cc.obj tools\agx3c\native\agx3cc.c > %OUT%\cl-cc.log 2>&1
echo agx3cc rc=%errorlevel%
if "%ARCH%"=="x64" link /nologo /out:%OUT%\agx3cc.exe %OUT%\agx3cc.obj %OUT%\agx3c.lib %AGX_BROOT%\dxilfe\%ARCH%\dxil-spirv.lib %AGX_BROOT%\dxilfe\%ARCH%\mesa-nir-vtn.lib kernel32.lib advapi32.lib synchronization.lib > %OUT%\link.log 2>&1
if "%ARCH%"=="arm64ec" echo link skipped (arm64ec: library only)
if "%ARCH%"=="arm64" link /nologo /out:%OUT%\agx3cc.exe /machine:arm64 %OUT%\agx3cc.obj %OUT%\agx3c.lib %AGX_BROOT%\dxilfe\%ARCH%\dxil-spirv.lib %AGX_BROOT%\dxilfe\%ARCH%\mesa-nir-vtn.lib kernel32.lib advapi32.lib synchronization.lib > %OUT%\link.log 2>&1
echo link rc=%errorlevel%
dir /b %OUT%\*.lib %OUT%\*.exe
