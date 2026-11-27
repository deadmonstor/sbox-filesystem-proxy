@echo off
rem Puts Valve's filesystem_stdio.dll back. Usage: uninstall.bat [game dir], default C:\path\to\game.
setlocal
set "GAME=%~1"
if not defined GAME set "GAME=C:\path\to\game"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" -GameDir "%GAME%" -Uninstall
exit /b %errorlevel%
