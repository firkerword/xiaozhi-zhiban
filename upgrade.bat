@echo off
chcp 65001 >nul
cd /d "%TEMP%"
python "%~dp0upgrade.py" %*
pause
