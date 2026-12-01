@echo off
setlocal
REM Double-click launcher: self-similarity reports built from peak amplitude.
REM Keep this file next to ssm_report.py.
cd /d "%~dp0"

if not exist "ssm_report.py" (
    echo Error: ssm_report.py was not found next to this file.
    pause
    exit /b 1
)

python ssm_report.py --peak %*

if errorlevel 1 pause
