@echo off
chcp 65001 >nul
setlocal

:: Check Administrator privileges
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo [Error] Please right-click this script and select "Run as administrator".
    pause
    exit /b 1
)

set "EXE_PATH=%~dp0NV_MemLock.exe"
if exist "%EXE_PATH%" (
    "%EXE_PATH%" --uninstall
) else (
    sc stop NV_MemLock >nul 2>&1
    timeout /t 2 /nobreak >nul
    sc delete NV_MemLock
)

pause
