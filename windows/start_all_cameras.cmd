@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0start_all_cameras.ps1" %*
exit /b %errorlevel%
