@echo off
chcp 65001 >nul
setlocal
set "PYTHONUTF8=1"
set "PYTHONIOENCODING=utf-8"
rem Use TEMP as cwd so the tool folder is not locked while running
cd /d "%TEMP%"

where powershell >nul 2>nul
if errorlevel 1 (
  echo.
  echo PowerShell not found. Please install Python 3.8+ from the domestic mirror:
  echo https://mirrors.huaweicloud.com/python/
  echo.
  pause
  exit /b 1
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tool_launcher.ps1" fix-wake %*
set "RC=%ERRORLEVEL%"
echo.
pause
endlocal & exit /b %RC%
