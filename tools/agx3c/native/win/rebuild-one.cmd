@echo off
rem Recompile ONE native source of libagx3c on build-vm and refresh agx3c.lib (the full build is build-native.cmd).  Usage: rebuild-one.cmd x64|arm64 agx3c_dxil
rem The file must be staged in C:\build\agx3cnative\tools\agx3c\native already (the header agx3c.h too).
setlocal enabledelayedexpansion
set ARCH=%1
if "%ARCH%"=="x64" ( call C:\tools\ewdk-env.cmd amd64 >nul 2>&1 ) else ( call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1 )
@echo off
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set LIB=%LIB%;%WDKContentRoot%Lib\%Version_Number%\ucrt\%ARCH%;%WDKContentRoot%Lib\%Version_Number%\um\%ARCH%
set R=C:\build\agx3cnative
set MS=C:\build\agxdxil\mesa-stage
set OUT=%R%\out-%ARCH%
set MINC=/I%MS%\gen\src\compiler\nir /I%MS%\mesa\src\compiler\nir /I%MS%\gen\include /I%MS%\mesa\include /I%MS%\gen\src /I%MS%\mesa\src /I%MS%\gen\src\compiler /I%MS%\mesa\src\compiler /I%MS%\gen\src\util /I%MS%\mesa\src\util /I%MS%\gen\src\util\format /I%MS%\mesa\src\util\format /I%MS%\gen\src\compiler\spirv /I%MS%\mesa\src\compiler\spirv /I%MS%\mesa\src\util\blake3 /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared"
set AINC=/I%R%\tools\agx3c\be /I%R%\tools\agx3c\kernels /I%R%\tools\agx3c\nir /I%R%\tools\agx3c\native /I%R%\tools\agx3enc\src\port /I%R%\gen /IC:\build\agxdxil\src
set DEFS=/DHAVE_STRUCT_TIMESPEC /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_USE_MATH_DEFINES /D_CRT_SECURE_NO_WARNINGS /DHAVE_GFX_COMPUTE /DMESA_DEBUG=0 /DNDEBUG "/DPACKAGE_VERSION=\"27.0.0-devel\"" /DAGX3_NO_FILE_IO /DAGX3C_NATIVE_LIB /DAGX3C_WITH_DXIL
if "%ARCH%"=="x64" set DEFS=!DEFS! /DBLAKE3_NO_SSE2 /DBLAKE3_NO_SSE41 /DBLAKE3_NO_AVX2 /DBLAKE3_NO_AVX512
set CF=/nologo /c /TC /std:c11 /experimental:c11atomics /Zc:preprocessor /O1 /MT /W1 %DEFS% %MINC% %AINC%
cd /d %R%
cl %CF% /Fo:%OUT%\obj\ tools\agx3c\native\%2.c || exit /b 1
lib /nologo /out:%OUT%\agx3c.lib %OUT%\obj\*.obj || exit /b 1
echo rebuild-one %ARCH% %2 ok
