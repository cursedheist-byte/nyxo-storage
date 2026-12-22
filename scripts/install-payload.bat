@echo off
rem ---------------------------------------------------------------------------
rem install.bat -- payload of the single-file NYXO STORAGE setup.
rem
rem IExpress unpacks the whole program folder next to this script and runs it.
rem Plain copying only: no registry writes, no admin rights, no services. The
rem app's own first-run check installs the system-wide prerequisites (VC++
rem runtime, WinFsp) with a proper UAC prompt when they are missing, so the
rem setup itself never needs elevation.
rem ---------------------------------------------------------------------------
setlocal

rem A stable, per-user location: the sign-in auto-start entry the app registers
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

rem xcopy rather than copy so the plugin folders (platforms, styles, tls, ...)
rem come along; /Y overwrites an older install without asking.
xcopy "%~dp0nyxo.exe" "%TARGET%\" /Y /Q >nul
xcopy "%~dp0*.dll" "%TARGET%\" /Y /Q >nul
for %%D in (platforms styles imageformats tls generic networkinformation iconengines) do (
    if exist "%~dp0%%D" xcopy "%~dp0%%D" "%TARGET%\%%D\" /E /I /Y /Q >nul
)

rem A desktop shortcut, because "double-click the app" is the only instruction a
rem non-technical user should need. Created with PowerShell so no extra tool or
rem component is required.
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$s=(New-Object -ComObject WScript.Shell).CreateShortcut([Environment]::GetFolderPath('Desktop')+'\NYXO STORAGE.lnk'); $s.TargetPath='%TARGET%\nyxo.exe'; $s.WorkingDirectory='%TARGET%'; $s.IconLocation='%TARGET%\nyxo.exe,0'; $s.Description='NYXO STORAGE'; $s.Save()" >nul 2>&1

echo  Starting NYXO STORAGE...
echo.
start "" "%TARGET%\nyxo.exe"

rem Give the app a moment to appear before the setup window closes, so the user
rem is not left wondering whether the double-click did anything.
timeout /t 2 /nobreak >nul
exit /b 0
