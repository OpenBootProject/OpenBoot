@echo off
rem Build the DXIL front-end chain (dxil-spirv + Mesa NIR/spirv_to_nir) with MSVC (EWDK) for x64 or arm64.
rem   build-chain.cmd x64|arm64        run on build-vm; trees staged by the earlier work:
rem   C:\build\agxdxil\src          dxil-spirv 34f0ff84 (+ subprojects, third_party)  srclist: C:\build\agxdxil\srclist.txt
rem   C:\build\agxdxil\mesa-stage   Mesa 4b2e064a: mesa\ (copied src), gen\ (generated on Linux)  lists c.txt, cpp.txt
rem Output: C:\build\dxilfe\<arch>\{dxil-spirv.lib, mesa-nir-vtn.lib, dxilfe.obj (+ dxilfe.exe for x64)}
setlocal enabledelayedexpansion
set ARCH=%1
if "%ARCH%"=="x64" ( call C:\tools\ewdk-env.cmd amd64 >nul 2>&1 ) else ( call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1 )
@echo off
set WDKINC=%WDKContentRoot%Include\%Version_Number%
set LIB=%LIB%;%WDKContentRoot%Lib\%Version_Number%\ucrt\%ARCH%;%WDKContentRoot%Lib\%Version_Number%\um\%ARCH%
set OUT=C:\build\dxilfe\%ARCH%
if exist %OUT% rmdir /s /q %OUT%
mkdir %OUT%\mobj %OUT%\dobj
rem ---- Mesa NIR + vtn (C) ----
cd /d C:\build\agxdxil\mesa-stage
set INC=/Igen\src\compiler\nir /Imesa\src\compiler\nir /Igen\include /Imesa\include /Igen\src /Imesa\src /Igen\src\compiler /Imesa\src\compiler /Igen\src\util /Imesa\src\util /Igen\src\util\format /Imesa\src\util\format /Igen\src\compiler\spirv /Imesa\src\compiler\spirv /Imesa\src\util\blake3 /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared"
set DEFS=/DHAVE_STRUCT_TIMESPEC /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_USE_MATH_DEFINES /D_CRT_SECURE_NO_WARNINGS /DHAVE_GFX_COMPUTE /DMESA_DEBUG=0 /DNDEBUG "/DPACKAGE_VERSION=\"27.0.0-devel\""
set LST=c.txt
if "%ARCH%"=="x64" (
  findstr /v /i "neon" c.txt > %OUT%\c-x64.txt
  set LST=%OUT%\c-x64.txt
  set DEFS=!DEFS! /DBLAKE3_NO_SSE2 /DBLAKE3_NO_SSE41 /DBLAKE3_NO_AVX2 /DBLAKE3_NO_AVX512
)
cl /nologo /MP /c /TC /std:c11 /experimental:c11atomics /Zc:preprocessor /O1 /MT /W1 %DEFS% %INC% /Fo:%OUT%\mobj\ @%LST% > %OUT%\cl-mesa-c.log 2>&1
echo mesa C rc=%errorlevel%
cl /nologo /MP /c /TP /std:c++17 /EHs-c- /GR- /O1 /MT /W1 %DEFS% %INC% /Fo:%OUT%\mobj\ @cpp.txt > %OUT%\cl-mesa-cpp.log 2>&1
echo mesa C++ rc=%errorlevel%
lib /nologo /out:%OUT%\mesa-nir-vtn.lib %OUT%\mobj\*.obj
rem ---- dxil-spirv (C++) ----
cd /d C:\build\agxdxil\src
set INC2=/I. /Ibc /Idebug /Iutil /Ithird_party\bc-decoder /Ithird_party\glslang-spirv /Ithird_party\spirv-headers\include\spirv\unified1 /Isubprojects\dxbc-spirv /Isubprojects\dxbc-spirv\ir /I "%WDKINC%\ucrt" /I "%WDKINC%\um" /I "%WDKINC%\shared"
set FLAGS=/nologo /c /std:c++17 /O2 /MT /EHs-c- /GR- /DNDEBUG /DHAVE_LLVMBC /DDXBC_SPV_ENABLE_SM5 /DAMD_EXTENSIONS /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /wd4996 /wd4244 /wd4267 /wd4309 /wd4005 /MP
cl %FLAGS% %INC2% /Fo:%OUT%\dobj\ @..\srclist.txt > %OUT%\cl-dxil.log 2>&1
echo dxil-spirv rc=%errorlevel%
lib /nologo /out:%OUT%\dxil-spirv.lib %OUT%\dobj\*.obj
rem ---- dxilfe.c ----
cd /d C:\build\agxdxil\mesa-stage
cl /nologo /c /TC /std:c11 /experimental:c11atomics /Zc:preprocessor /O1 /MT /W1 %DEFS% /IC:\build\agxdxil\src %INC% /Fo:%OUT%\dxilfe.obj C:\build\dxilfe\dxilfe.c > %OUT%\cl-fe.log 2>&1
echo dxilfe.c rc=%errorlevel%
if "%ARCH%"=="x64" link /nologo /out:%OUT%\dxilfe.exe %OUT%\dxilfe.obj %OUT%\dxil-spirv.lib %OUT%\mesa-nir-vtn.lib kernel32.lib advapi32.lib synchronization.lib > %OUT%\link.log 2>&1
if "%ARCH%"=="x64" echo link rc=%errorlevel%
dir /b %OUT%\*.lib %OUT%\*.exe
