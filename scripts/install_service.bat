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
if not exist "%EXE_PATH%" (
    echo [Error] Executable not found: %EXE_PATH%
    echo Please build the Release x64 configuration first.
    pause
    exit /b 1
)

echo [1/3] Stopping any existing NV_MemLock service (including old NSSM service if present)...
sc stop NV_MemLock >nul 2>&1
timeout /t 2 /nobreak >nul
sc delete NV_MemLock >nul 2>&1
timeout /t 1 /nobreak >nul

echo [2/3] Installing and starting native NV_MemLock service...
"%EXE_PATH%" --install
if %errorlevel% neq 0 (
    echo [Error] Installation failed.
    pause
    exit /b 1
)

echo [3/3] Service status:
sc query NV_MemLock
echo.
echo Log file will be written to: %~dp0NV_MemLock.log
pause
