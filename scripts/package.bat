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

if not exist "%BUILD%\nyxo.exe" (
    echo ERROR: build first: scripts\build.bat
    exit /b 1
)
rem cl.exe is on PATH only inside the build environment.
if not defined VCToolsInstallDir (
    echo ERROR: run this from a shell prepared by scripts\env.bat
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
rem The setup is our own tiny Win32 stub (tools/setup_stub.cpp) with a
rem compressed payload appended (scripts/make_payload.py). No installer
rem framework and no third-party tooling are involved.
rem
rem This replaces IExpress. IExpress always ran one extra, empty command line
rem after the payload had finished, which put
rem   Error creating process <>. Reason: The parameter is incorrect.
rem on screen after every install, successful or not. Giving PostInstallCmd,
rem UserQuietInstCmd and AdminQuietInstCmd real values did not stop it, and no
rem other SED field controls it, so the framework itself had to go.
copy /Y "%ROOT%\scripts\install-payload.bat" "%STAGE%\install.bat" >nul || exit /b 1
copy /Y "%ROOT%\scripts\make-shortcut.ps1" "%STAGE%\make-shortcut.ps1" >nul || exit /b 1

rem Build the stub. It is one translation unit with no C++ runtime beyond the
rem CRT the payload already bundles, so a plain cl.exe call is enough.
rem
rem The object file is named explicitly: /Fo"dir\" would end the argument
rem with a backslash-quote pair, which the compiler reads as an escaped quote
rem and then rejects the whole command line.
set STUB_DIR=%STAGE%.stub
if exist "%STUB_DIR%" rmdir /S /Q "%STUB_DIR%"
mkdir "%STUB_DIR%"
echo Building single-file setup stub...
cl /nologo /O2 /EHsc /MD /W4 /DUNICODE /D_UNICODE "%ROOT%\tools\setup_stub.cpp" ^
    /Fo"%STUB_DIR%\setup_stub.obj" /Fe"%STUB_DIR%\setup_stub.exe" ^
    /link /SUBSYSTEM:WINDOWS /ENTRY:wWinMainCRTStartup ^
    cabinet.lib shell32.lib shlwapi.lib ole32.lib user32.lib advapi32.lib
if errorlevel 1 (
    echo ERROR: could not build the setup stub
    exit /b 1
)
if not exist "%STUB_DIR%\setup_stub.exe" (
    echo ERROR: the setup stub was not produced
    exit /b 1
)

python "%ROOT%\scripts\make_payload.py" "%STAGE%" "%STUB_DIR%\setup_stub.exe" ^
    "%OUT%\NYXO-STORAGE-Setup.exe" || exit /b 1

set TARGET=%OUT%\NYXO-STORAGE-Setup.exe
if not exist "%TARGET%" (
    echo ERROR: the setup was not produced
    exit /b 1
)

for %%F in ("%TARGET%") do set SIZE=%%~zF
set /a MB=%SIZE% / 1048576
echo.
echo Package: %TARGET%  (%MB% MB)
echo Contents: %STAGE%
exit /b 0
