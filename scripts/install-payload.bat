@echo off
rem ---------------------------------------------------------------------------
rem install.bat -- payload of the single-file NYXO STORAGE setup.
rem
rem IExpress unpacks the whole program folder next to this script and runs it.
rem Plain copying only: no registry writes, no admin rights, no services. The
rem app's own first-run check installs the system prerequisites (VC++ runtime,
rem WinFsp) with a proper UAC prompt when they are missing, so this setup never
rem needs elevation.
rem ---------------------------------------------------------------------------
setlocal

rem A stable, per-user location. The sign-in auto-start entry the app registers
rem points into this folder, so it must not be a temp path that Windows cleans.
set TARGET=%LOCALAPPDATA%\NYXO\app

echo.
echo  NYXO STORAGE
echo  ------------
echo  Installing to %TARGET%
echo.

taskkill /F /IM nyxo.exe >nul 2>&1

if not exist "%TARGET%" mkdir "%TARGET%" >nul 2>&1
if not exist "%TARGET%" (
    echo  ERROR: cannot create %TARGET%
    echo.
    pause
    exit /b 1
)

copy /Y "%~dp0nyxo.exe" "%TARGET%\" >nul || goto :copy_failed
copy /Y "%~dp0*.dll" "%TARGET%\" >nul || goto :copy_failed
for %%D in (platforms styles imageformats tls generic networkinformation iconengines) do (
    if exist "%~dp0%%D" xcopy "%~dp0%%D" "%TARGET%\%%D\" /E /I /Y /Q >nul
)
if not exist "%TARGET%\nyxo.exe" goto :copy_failed

rem The shortcut is made by its own script: as an inline one-liner inside this
rem file it had to survive cmd, a caret continuation and PowerShell quoting, and
rem it silently produced nothing.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0make-shortcut.ps1" -TargetDir "%TARGET%" -ExeName "nyxo.exe"

echo  Starting NYXO STORAGE...
echo.
start "" "%TARGET%\nyxo.exe"

rem Give the window a moment to appear so the user sees that the double-click
rem did something, even though this console closes straight after.
timeout /t 2 /nobreak >nul
exit /b 0

:copy_failed
echo.
echo  ERROR: could not copy the program files to %TARGET%
echo  Check that this folder is not read-only and try again.
echo.
pause
exit /b 1
