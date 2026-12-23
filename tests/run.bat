@echo off
rem Runs the packet framing tests on the PC. Needs Visual Studio with C++.
setlocal
cd /d "%~dp0.."
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build\tests mkdir build\tests
cl /nologo /W4 /O1 /Zi /fsanitize=address /Fdbuild\tests\ /Fobuild\tests\ /Febuild\tests\test_frame.exe tests\test_frame.c src\frame.c || exit /b 1
build\tests\test_frame.exe
