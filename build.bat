@echo off
rem Builds the filesystem_stdio proxy and installs it into the engine checkout (install.ps1).
rem Needs Visual Studio with the C++ x64 tools, and git for MinHook. Pass -noinstall to only build.
setlocal

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
	echo Visual Studio with the C++ x64 tools wasn't found.
	exit /b 1
)

call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 -no_logo || exit /b 1

cmake -S "%~dp0." -B "%~dp0build" -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
cmake --build "%~dp0build" || exit /b 1

if /i "%~1"=="-noinstall" exit /b 0
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" || exit /b 1
