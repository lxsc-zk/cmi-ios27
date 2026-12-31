@echo off
chcp 65001 >nul 2>&1
setlocal EnableExtensions
set "PYTHONUTF8=1"
set "PYTHONIOENCODING=utf-8"
set "DIR=%~dp0"

if exist "%DIR%tools\win\python\python.exe" (
    "%DIR%tools\win\python\python.exe" "%DIR%cmi_dualboot_installer.py" %*
    goto :END
)

py -3 --version >nul 2>&1
if not errorlevel 1 (
    py -3 "%DIR%cmi_dualboot_installer.py" %*
    goto :END
)

python -c "import sys; raise SystemExit(0 if sys.version_info[0]>=3 else 1)" >nul 2>&1
if not errorlevel 1 (
    python "%DIR%cmi_dualboot_installer.py" %*
    goto :END
)

python3 --version >nul 2>&1
if not errorlevel 1 (
    python3 "%DIR%cmi_dualboot_installer.py" %*
    goto :END
)

echo [ERROR] Python 3.8+ not found. Please install Python 3 from https://www.python.org/
echo         (Make sure to check "Add Python to PATH" during installation.)
pause
exit /b 1

:END
echo.
pause
