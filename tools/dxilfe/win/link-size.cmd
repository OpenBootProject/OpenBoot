@echo off
rem link-size.cmd x64|arm64 : link the chain + dxilfe.obj into dxilfe.exe (x64: runs; arm64: link proves no unresolved symbols, not run) and list sizes.
setlocal enabledelayedexpansion
set ARCH=%1
if "%ARCH%"=="x64" ( call C:\tools\ewdk-env.cmd amd64 >nul 2>&1 ) else ( call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1 )
@echo off
set LIB=%LIB%;%WDKContentRoot%Lib\%Version_Number%\ucrt\%ARCH%;%WDKContentRoot%Lib\%Version_Number%\um\%ARCH%
set OUT=C:\build\dxilfe\%ARCH%
link /nologo /out:%OUT%\dxilfe.exe %OUT%\dxilfe.obj %OUT%\dxil-spirv.lib %OUT%\mesa-nir-vtn.lib kernel32.lib advapi32.lib synchronization.lib > %OUT%\link-exe.log 2>&1
echo exe rc=%errorlevel%
dir %OUT%\*.dll %OUT%\*.exe %OUT%\*.lib | findstr /i "dll exe lib"
