@echo off
chcp 65001 >nul
cd /d "%TEMP%"
where python >nul 2>nul
if %errorlevel%==0 (
  python "%~dp0install.py" %*
) else (
  py -3 "%~dp0install.py" %*
)
echo.
pause
