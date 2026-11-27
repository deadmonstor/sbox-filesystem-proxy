@echo off
rem Build the proxy and benchmark. Requires Visual Studio C++ x64 tools and Git for MinHook.
setlocal

set "LOGS=OFF"
if /i "%~1"=="-logs" set "LOGS=ON"
if not "%~1"=="" if "%LOGS%"=="OFF" (
	echo Usage: build.bat [-logs]
	exit /b 2
)

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
	echo Visual Studio with the C++ x64 tools wasn't found.
	exit /b 1
)

call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 -no_logo || exit /b 1

cmake -S "%~dp0." -B "%~dp0build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DSBOX_PROXY_LOGS=%LOGS% || exit /b 1
cmake --build "%~dp0build" || exit /b 1
