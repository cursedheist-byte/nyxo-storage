@echo off
rem NYXO STORAGE control tool.
rem
rem   scripts\ctl.bat status
rem   scripts\ctl.bat put <local-file> <remote-path>
rem   scripts\ctl.bat get <remote-path> <local-file>
rem   scripts\ctl.bat ls / stat / rm / mkdir / check
rem   scripts\ctl.bat recovery-create <file> / recovery-restore <file>
rem
rem Runs `nyxo.exe ctl` from the single-binary build. If only the older
rem separate executables exist, falls back to nyxo_ctl.exe.
setlocal
set NYXO_DATA_DIR=E:\NYXO-data
if exist "%~dp0telegram.local.bat" call "%~dp0telegram.local.bat"

set NYXO_BUILD_DIR=E:\NYXO-build
set NYXO_EXE=%NYXO_BUILD_DIR%\nyxo.exe
if exist "%NYXO_EXE%" (
    "%NYXO_EXE%" ctl %*
    exit /b %errorlevel%
)
if exist "%NYXO_BUILD_DIR%\nyxo_ctl.exe" (
    "%NYXO_BUILD_DIR%\nyxo_ctl.exe" %*
    exit /b %errorlevel%
)
echo nyxo.exe not found in %NYXO_BUILD_DIR%
echo Build first with scripts\build.bat
exit /b 1
