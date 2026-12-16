@echo off
chcp 65001 >nul
cd /d "%~dp0"
where python >nul 2>nul
if %errorlevel%==0 (
  python install.py %*
) else (
  py -3 install.py %*
)
echo.
pause
