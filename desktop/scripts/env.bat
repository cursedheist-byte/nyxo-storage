@echo off
rem Portable NYXO build environment (no installs on C:).
set NYXO_ROOT=%~dp0..
set MSVC=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.51.36231
set SDK=E:\NYXO-tools\sdk
set INCLUDE=%MSVC%\include;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\ucrt;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\um;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\shared;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\winrt;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\cppwinrt
set LIB=%MSVC%\lib\x64;%SDK%\microsoft.windows.sdk.cpp.x64\c\ucrt\x64;%SDK%\microsoft.windows.sdk.cpp.x64\c\um\x64
set PATH=E:\NYXO-tools\py\bin;E:\NYXO-tools\sdk\buildtools\bin\10.0.26100.0\x64;%PATH%
set PYTHONPATH=E:\NYXO-tools\py
call "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 >nul 2>&1
