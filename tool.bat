@echo off
chcp 65001 >nul
setlocal
set PYTHONUTF8=1
cd /d "%~dp0"

where python >nul 2>nul
if %errorlevel%==0 (
  python tool.py %*
  goto :done
)

where py >nul 2>nul
if %errorlevel%==0 (
  py -3 tool.py %*
  goto :done
)

echo.
echo 未检测到 Python 3，请先安装 Python 3.8 或更高版本，并勾选 "Add Python to PATH"。
echo 下载地址（国内镜像）：https://mirrors.huaweicloud.com/python/
echo.

:done
if errorlevel 1 pause
endlocal
