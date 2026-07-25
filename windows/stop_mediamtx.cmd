@echo off
taskkill /IM mediamtx.exe >nul 2>&1

if errorlevel 1 (
    echo MediaMTX is not running.
    exit /b 0
)

echo MediaMTX stopped.
