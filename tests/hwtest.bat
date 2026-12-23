@echo off
rem Builds and runs the driver's chip code against an adapter on this PC (see tests\pc\hwtest.c).
setlocal
cd /d "%~dp0.."
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars32.bat" >nul 2>nul || exit /b 1
if not exist build\tests mkdir build\tests
cl /nologo /W3 /O1 /D_CRT_SECURE_NO_WARNINGS /Itests\pc /Fobuild\tests\ /Febuild\tests\hwtest.exe tests\pc\hwtest.c src\frame.c setupapi.lib winusb.lib || exit /b 1
build\tests\hwtest.exe %*
