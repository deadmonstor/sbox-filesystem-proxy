@echo off
rem Puts Valve's filesystem_stdio.dll back. Usage: uninstall.bat [game dir], default C:\path\to\game.
setlocal
set "GAME=%~1"
if not defined GAME set "GAME=C:\path\to\game"
set "BIN=%GAME%\bin\win64"

if not exist "%BIN%\filesystem_stdio_original.dll" (
	echo Nothing to restore: %BIN%\filesystem_stdio_original.dll doesn't exist.
	exit /b 0
)
move /y "%BIN%\filesystem_stdio_original.dll" "%BIN%\filesystem_stdio.dll" >nul || (
	echo Couldn't restore filesystem_stdio.dll; close s^&box and try again.
	exit /b 1
)
echo Restored the original filesystem_stdio.dll.
