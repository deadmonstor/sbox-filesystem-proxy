@echo off
rem Puts Valve's filesystem_stdio.dll back.
setlocal
set "GAME=%~1"
if not defined GAME (
	echo Usage: uninstall.bat ^<game dir^>
	exit /b 2
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" -GameDir "%GAME%" -Uninstall
exit /b %errorlevel%
