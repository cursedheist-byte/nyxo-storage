@echo off
rem ---------------------------------------------------------------------------
rem package.bat -- build the single-file download for NYXO STORAGE.
rem
rem Produces dist\NYXO-STORAGE-Setup.exe: a self-extracting archive holding
rem nyxo.exe, every Qt DLL and plugin folder it loads, the WinFsp import
rem library, and the Microsoft VC++ runtime DLLs. It needs no installer
rem framework: run it, it unpacks into a folder and starts the app, which
rem offers to install any missing system prerequisite itself.
rem
rem Usage:  scripts\package.bat [output-dir]
rem ---------------------------------------------------------------------------
setlocal EnableDelayedExpansion

set ROOT=%~dp0..
rem IExpress rejects a target path containing "..", and %~dp0.. expands to
rem "<repo>\scripts\..", so resolve it to a clean absolute path first.
for %%A in ("%ROOT%") do set ROOT=%%~fA
set BUILD=E:\NYXO-build
if not "%~1"=="" (set OUT=%~1) else (set OUT=%ROOT%\dist)
set STAGE=%TEMP%\nyxo-package

if not exist "%SYSTEMROOT%\System32\iexpress.exe" (
    echo ERROR: IExpress is required to build the setup and is missing
    exit /b 1
)
if not exist "%BUILD%\nyxo.exe" (
    echo ERROR: build first: scripts\build.bat
    exit /b 1
)

rem A running copy locks nyxo.exe and makes the copy fail part-way.
taskkill /F /IM nyxo.exe >nul 2>&1

if exist "%STAGE%" rmdir /S /Q "%STAGE%"
mkdir "%STAGE%"
if not exist "%OUT%" mkdir "%OUT%"

copy /Y "%BUILD%\nyxo.exe" "%STAGE%\" >nul || exit /b 1
copy /Y "%BUILD%\winfsp-x64.dll" "%STAGE%\" >nul || exit /b 1

rem Qt's own deploy tool discovers the exact DLL and plugin set this build
rem loads, so a missing plugin shows up here rather than on the user's PC.
set QT_BIN=E:\Qt6\6.8.3\msvc2022_64\bin
"%QT_BIN%\windeployqt.exe" --release --no-translations --no-system-d3d-compiler ^
    --no-opengl-sw --dir "%STAGE%" "%STAGE%\nyxo.exe" >nul 2>&1
if errorlevel 1 (
    echo ERROR: windeployqt failed
    exit /b 1
)

rem App-local copies of the VC++ runtime: Windows prefers these over System32,
rem so a PC whose redistributable is older (or absent) still runs. The app's
rem startup check installs the system-wide one when that is what is missing.
rem
rem Discovery is delegated to PowerShell because the path contains a space and
rem "where /r" rejects it; PowerShell writes the folder it found (or writes
rem nothing), and the batch file only ever reads one line from that file.
set CRT_FILE=%TEMP%\nyxo-crt.txt
if exist "%CRT_FILE%" del /Q "%CRT_FILE%"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$roots = @('C:\Program Files\Microsoft Visual Studio','C:\Program Files (x86)\Microsoft Visual Studio'); $hit = $null; foreach ($r in $roots) { if ($hit) { break }; if (Test-Path $r) { $hit = Get-ChildItem $r -Recurse -Filter msvcp140.dll -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match '\\Redist\\MSVC\\[^\\]+\\x64\\Microsoft\.VC' -and $_.FullName -notmatch 'onecore|store' } | Select-Object -First 1 } }; if ($hit) { $hit.DirectoryName | Set-Content -Encoding ASCII -NoNewline \"$env:TEMP\nyxo-crt.txt\" }" >nul 2>&1

set CRT_DIR=
if exist "%CRT_FILE%" (
    set /p CRT_DIR=<"%CRT_FILE%"
)
if not defined CRT_DIR (
    echo WARNING: no VC++ redist found; the app will rely on the system runtime.
) else (
    copy /Y "!CRT_DIR!\*.dll" "%STAGE%\" >nul
    echo Bundled VC++ runtime from !CRT_DIR!
)

rem --- pack into a single self-installing .exe ------------------------------
rem IExpress ships with Windows, so building the setup needs no extra
rem dependency and the result is a genuine single file: it unpacks the program
rem folder to a stable per-user location, makes a desktop shortcut and starts
rem the app.
rem
rem (The 7-Zip SFX module bundled with 7-Zip 24 does not read config.txt at all,
rem so it cannot install to a chosen folder or launch anything; its only
rem behaviour is "extract to a temp folder", which would break the sign-in
rem auto-start path.)
copy /Y "%ROOT%\scripts\install-payload.bat" "%STAGE%\install.bat" >nul || exit /b 1

rem IExpress rejects its SED argument when it is quoted, so the SED is staged
rem at a path with no spaces and passed bare. (Quoting it makes /N exit 1 and
rem build nothing, with no console message -- which looks like a build error.)
set SED=%TEMP%\nyxo-setup.sed
if exist "%SED%" del /Q "%SED%"

rem The SED lists every payload file, so hand-rolling it in batch would be a
rem loop over comma/space sensitive names. One script writes it instead.
python "%ROOT%\scripts\make_sed.py" "%STAGE%" "%SED%" "%OUT%\NYXO-STORAGE-Setup.exe" || exit /b 1

rem A stale IExpress from an earlier failed run can hold a modal dialog and
rem make /N return 1 without writing anything; clear it first.
taskkill /F /IM iexpress.exe >nul 2>&1
"%SYSTEMROOT%\System32\iexpress.exe" /N /Q %SED%
if errorlevel 1 (
    echo ERROR: IExpress failed to build the setup
    exit /b 1
)

set TARGET=%OUT%\NYXO-STORAGE-Setup.exe
if not exist "%TARGET%" (
    echo ERROR: IExpress reported success but %TARGET% is missing
    exit /b 1
)

for %%F in ("%TARGET%") do set SIZE=%%~zF
set /a MB=%SIZE% / 1048576
echo.
echo Package: %TARGET%  (%MB% MB)
echo Contents: %STAGE%
exit /b 0
