@echo off
rem Build NYXO STORAGE.
rem
rem   scripts\build.bat            -> one executable: E:\NYXO-build\nyxo.exe
rem   scripts\build.bat <dir>      -> build into <dir>
rem
rem The single nyxo.exe contains the desktop GUI, the storage CLI, the Telegram
rem login tool, the service report, the tests and the benchmarks.
rem
rem Qt 6 location can be overridden with NYXO_QT_DIR. Set NYXO_MONOLITH=OFF to
rem build the older separate executables instead.
setlocal
set NYXO_ROOT=%~dp0..
if "%NYXO_QT_DIR%"=="" set NYXO_QT_DIR=E:\Qt6\6.8.3\msvc2022_64
if "%NYXO_MONOLITH%"=="" set NYXO_MONOLITH=ON
if exist "%~dp0telegram.local.bat" call "%~dp0telegram.local.bat"
call "%~dp0env.bat"

set BUILD_DIR=%~1
if "%BUILD_DIR%"=="" set BUILD_DIR=E:\NYXO-build

set NYXO_QT_ARG=-DNYXO_ENABLE_QT=ON -DCMAKE_PREFIX_PATH=%NYXO_QT_DIR%
if not exist "%NYXO_QT_DIR%\lib\cmake\Qt6" (
    echo WARNING: Qt 6 not found at %NYXO_QT_DIR%
    echo          Building without the GUI ^(NYXO_ENABLE_QT=OFF^).
    set NYXO_QT_ARG=-DNYXO_ENABLE_QT=OFF
)

cmake -S "%NYXO_ROOT%" -B "%BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
      -DNYXO_MONOLITH=%NYXO_MONOLITH% ^
      -DNYXO_BUILD_TESTS=ON -DNYXO_BUILD_BENCH=ON -DNYXO_ENABLE_TELEGRAM=ON ^
      -DNYXO_ENABLE_WINSFSP=ON ^
      %NYXO_QT_ARG%
if errorlevel 1 exit /b 1
rem Each nlohmann/TDLib translation unit needs well over a gigabyte, so the
rem default one-process-per-core build dies with "compiler is out of heap space"
rem on 8 GB machines. Default to two jobs and let NYXO_JOBS override it.
if not defined NYXO_JOBS set NYXO_JOBS=2
cmake --build "%BUILD_DIR%" -- -j %NYXO_JOBS%
if errorlevel 1 exit /b 1

rem Copy the Qt runtime next to the executable so it runs without a Qt install.
if exist "%BUILD_DIR%\nyxo.exe" if exist "%NYXO_QT_DIR%\bin\windeployqt.exe" (
    "%NYXO_QT_DIR%\bin\windeployqt.exe" --release --no-translations ^
        --no-compiler-runtime "%BUILD_DIR%\nyxo.exe" >nul
)

rem Copy the WinFsp runtime next to the executable: nyxo.exe links
rem winfsp-x64.dll, and WinFsp does not put its bin directory on PATH.
set WINFSP_ROOT=%NYXO_WINFSP_ROOT%
if "%WINFSP_ROOT%"=="" set WINFSP_ROOT=E:\NYXO-tools\deps\winfsp
if exist "C:\Program Files (x86)\WinFsp\bin\winfsp-x64.dll" (
    copy /Y "C:\Program Files (x86)\WinFsp\bin\winfsp-x64.dll" "%BUILD_DIR%\" >nul
) else if exist "%WINFSP_ROOT%\bin\winfsp-x64.dll" (
    copy /Y "%WINFSP_ROOT%\bin\winfsp-x64.dll" "%BUILD_DIR%\" >nul
)
echo BUILD OK: %BUILD_DIR%
