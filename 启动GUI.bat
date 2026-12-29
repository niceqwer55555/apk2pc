@echo off
cd /d "%~dp0"
where python >nul 2>nul
if errorlevel 1 (
  echo Python 3 is required to run the APK2PC GUI.
  pause
  exit /b 1
)
python apk2pc_desktop.py
pause
