@echo off
setlocal
chcp 65001 >nul
where wsl.exe >nul 2>nul
if errorlevel 1 (
  echo WSL is required. Install WSL2 with Ubuntu 24.04, then try again.
  pause
  exit /b 1
)
wsl.exe --cd "%~dp0." --exec bash ./start.sh
set "result=%errorlevel%"
echo.
echo Launcher exited with code %result%.
pause
exit /b %result%
