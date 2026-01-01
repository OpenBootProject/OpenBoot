@echo off
set ARCH=%1
if "%ARCH%"=="" set ARCH=amd64
if "%ARCH%"=="arm64" (call C:\tools\ewdk-env.cmd x86_arm64) else (call C:\tools\ewdk-env.cmd amd64)
set K=E:\Program Files\Windows Kits\10
set V=10.0.28000.0
set INCLUDE=%INCLUDE%;%K%\Include\%V%\ucrt
if "%ARCH%"=="arm64" (set LIB=%LIB%;%K%\Lib\%V%\ucrt\arm64;%K%\Lib\%V%\um\arm64) else (set LIB=%LIB%;%K%\Lib\%V%\ucrt\x64;%K%\Lib\%V%\um\x64)
cd /d C:\build\agx3enc
set F=/nologo /std:c11 /W4 /WX /O1 /Iinclude /Isrc /I.
cl %F% /c src\agx3enc.c /Fo:agx3enc_%ARCH%.obj || exit /b 1
cl %F% /c src\agx3enc_text.c /Fo:agx3enc_text_%ARCH%.obj || exit /b 1
cl %F% /c agx3enc_data.c /Fo:agx3enc_data_%ARCH%.obj || exit /b 1
cl %F% /D_CRT_SECURE_NO_WARNINGS test_corpus.c agx3enc_%ARCH%.obj agx3enc_text_%ARCH%.obj agx3enc_data_%ARCH%.obj /Fe:test_corpus_%ARCH%.exe || exit /b 1
if "%ARCH%"=="arm64" exit /b 0
test_corpus_%ARCH%.exe cmp compiler.tsv ktab.tsv | findstr /v "group"
test_corpus_%ARCH%.exe rt capture-head.tsv ktab.tsv | findstr /v "group"
