@echo off
rem NYXO STORAGE Telegram login / round-trip tool.
rem
rem   scripts\login.bat --probe   non-interactive connectivity probe
rem   scripts\login.bat           interactive login + verified round-trip
rem
rem Runs `nyxo.exe login` from the single-binary build. If only the older
rem separate executables exist, falls back to nyxo_login.exe.
setlocal
set NYXO_DATA_DIR=E:\NYXO-data
if exist "%~dp0telegram.local.bat" call "%~dp0telegram.local.bat"

set NYXO_BUILD_DIR=E:\NYXO-build
set NYXO_EXE=%NYXO_BUILD_DIR%\nyxo.exe
if exist "%NYXO_EXE%" (
    "%NYXO_EXE%" login %*
    exit /b %errorlevel%
)
if exist "%NYXO_BUILD_DIR%\nyxo_login.exe" (
    "%NYXO_BUILD_DIR%\nyxo_login.exe" %*
    exit /b %errorlevel%
)
echo nyxo.exe not found in %NYXO_BUILD_DIR%
echo Build first with scripts\build.bat
exit /b 1
