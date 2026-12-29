@echo off
setlocal
if "%~1"=="" (
  echo Drag an .apk file onto this batch file to create a single offline PC .exe.
  pause
  exit /b 1
)
where python >nul 2>nul
if errorlevel 1 (
  echo Python 3 is required to run the converter.
  pause
  exit /b 1
)
python "%~dp0apk2pc.py" convert "%~1" -o "%~dp1"
echo.
pause
