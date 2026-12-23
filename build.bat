@echo off
rem Builds the driver and the read-only probe into build\ with the Xbox 360 SDK.
rem "build.bat bench" builds only rtkxenon-bench.xex, which also measures sending (src\bench.c).
setlocal
if "%XEDK%"=="" set "XEDK=%ProgramFiles(x86)%\Microsoft Xbox 360 SDK"
if not exist "%XEDK%\bin\win32\cl.exe" echo Xbox 360 SDK not found: install it or set XEDK.& exit /b 1
cd /d "%~dp0"
set "PATH=%XEDK%\bin\win32;%PATH%"
set "INCLUDE=%XEDK%\include\xbox;%XEDK%\include\xbox\sys"
set "LIB=%XEDK%\lib\xbox"
if not exist build mkdir build
if /i "%~1"=="bench" goto bench

cl /nologo /c /TC /W4 /wd4054 /wd4310 /wd4324 /O2 /GF /Gy /GS- /MT /Zi /D_XBOX /DXBOX /DNDEBUG ^
   /Fdbuild\rtkxenon.pdb /Fobuild\ src\main.c src\usb.c src\chip.c src\nic.c src\frame.c src\log.c src\rescan.c src\probe.c src\dumpkrnl.c || exit /b 1
call :image rtkxenon build\main.obj build\usb.obj build\chip.obj build\nic.obj build\frame.obj build\log.obj build\rescan.obj || exit /b 1
call :image rtkxenon-probe build\probe.obj build\log.obj || exit /b 1
call :image rtkxenon-dumpkrnl build\dumpkrnl.obj build\log.obj || exit /b 1
exit /b 0

:bench
if not exist build\bench mkdir build\bench
cl /nologo /c /TC /W4 /wd4054 /wd4310 /wd4324 /O2 /GF /Gy /GS- /MT /Zi /D_XBOX /DXBOX /DNDEBUG /DBENCH ^
   /Fdbuild\bench\rtkxenon.pdb /Fobuild\bench\ src\main.c src\usb.c src\chip.c src\nic.c src\frame.c src\log.c src\rescan.c src\bench.c || exit /b 1
call :image rtkxenon-bench build\bench\*.obj || exit /b 1
exit /b 0

:image
set "NAME=%1"
link /nologo /DLL /ENTRY:_DllMainCRTStartup /ALIGN:128,4096 /MACHINE:PPCBE /XEX:NO /OPT:REF /OPT:ICF /DEBUG ^
   /PDB:build\%NAME%-link.pdb /OUT:build\%NAME%.dll %2 %3 %4 %5 %6 %7 %8 xapilib.lib xboxkrnl.lib || exit /b 1
imagexex /nologo /in:build\%NAME%.dll /out:build\%NAME%.xex /config:xex.xml || exit /b 1
echo Built build\%NAME%.xex
exit /b 0
