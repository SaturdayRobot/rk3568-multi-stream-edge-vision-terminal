@echo off
setlocal
set "MEDIAMTX_DIR=C:\Tools\MediaMTX"

if not exist "%MEDIAMTX_DIR%\mediamtx.exe" (
    echo MediaMTX not found: %MEDIAMTX_DIR%\mediamtx.exe
    pause
    exit /b 1
)

if not exist "%MEDIAMTX_DIR%\mediamtx.yml" (
    echo MediaMTX config not found: %MEDIAMTX_DIR%\mediamtx.yml
    pause
    exit /b 1
)

tasklist /FI "IMAGENAME eq mediamtx.exe" 2>nul | find /I "mediamtx.exe" >nul
if not errorlevel 1 (
    echo MediaMTX is already running.
    exit /b 0
)

cd /d "%MEDIAMTX_DIR%"
"%MEDIAMTX_DIR%\mediamtx.exe" "%MEDIAMTX_DIR%\mediamtx.yml"

if errorlevel 1 (
    echo.
    echo MediaMTX exited with an error.
    pause
)
