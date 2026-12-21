# NYXO STORAGE — Phase 0 Environment Audit

Date: 2026-12-19
Auditor: automated inspection of the actual host (no assumptions).

## 1. Host summary

| Item | Observed value | Verdict |
|---|---|---|
| OS | Microsoft Windows 10 Pro, version 10.0.19045 (22H2), build 19045.6466, 64-bit | Supported runtime, but Windows 10 22H2 is out of mainstream support. Windows 11 testing is still required. |
| CPU | Intel Core i7-3770 @ 3.40 GHz, 4 cores / 8 logical processors | Adequate for development. No AVX2, so BLAKE3 SIMD paths will use SSE-class code. |
| RAM | 16 GB (17,133,076,480 bytes) | Adequate. RAM cache target 256 MB is safe. |
| Disk C: | 3.1 GB free of 238 GB | **Critical constraint.** No large SDK builds or Qt/TDLib builds can live on C:. |
| Disk E: | 222 GB free | Used for the portable toolchain and dependency builds. |
| Disk G: | 244 GB free | Available as a fallback build/cache drive. |
| Disk F: | 10.6 GB free | Too small for SDK builds. |
| Disk D: | 0.1 GB free | Unusable. |

## 2. Compiler and toolchain

| Item | Observed value | Verdict |
|---|---|---|
| Visual Studio | Visual Studio 2026 Community (major version 18) at `C:\Program Files\Microsoft Visual Studio\18\Community` | Installed. |
| MSVC | 14.51.36231, x64 host/x64 target | Supports C++23 (`/std:c++latest`). |
| Windows SDK | **Not installed** in `C:\Program Files (x86)\Windows Kits` (only NETFXSDK present) | Provisioned instead from the official NuGet packages `Microsoft.Windows.SDK.CPP` + `.x64` (10.0.26100.9169) into `E:\NYXO-tools\sdk`. Headers and x64 libs verified by a successful `windows.h` build. |
| CMake | 4.5.1, installed to `E:\NYXO-tools\py` via pip | Working. |
| Ninja | 1.13.2, same location | Working. |
| Git | 2.56.0.windows.2 | Working. |
| Python | 3.14.7 | Working (tooling only, not the storage engine). |
| Node.js | v24.20.0 | Working (tooling only). |
| vcpkg | Not installed | Not required for the planned dependency route. |

**Verified:** a C++ program including both `<cstdio>` and `<windows.h>` compiles, links and runs with this combination. The SDK is referenced from E:, so C: is not consumed.

Reproducible shell setup used for builds:

```bat
set MSVC=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.51.36231
set SDK=E:\NYXO-tools\sdk
set INCLUDE=%MSVC%\include;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\ucrt;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\um;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\shared;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\winrt;%SDK%\microsoft.windows.sdk.cpp\c\Include\10.0.26100.0\cppwinrt
set LIB=%MSVC%\lib\x64;%SDK%\microsoft.windows.sdk.cpp.x64\c\ucrt\x64;%SDK%\microsoft.windows.sdk.cpp.x64\c\um\x64
call "...\VsDevCmd.bat" -arch=x64 -host_arch=x64
```

## 3. Project dependencies

| Dependency | Role | Installed? | Notes |
|---|---|---|---|
| WinFsp 2.x | N: filesystem driver | **No** | `WinFsp.WinFsp 2.2.26323` is available through winget. Driver installation requires elevation; the current shell is **not elevated**. The GUI detects the missing driver via the `HKLM\SOFTWARE\WOW6432Node\WinFsp` key and reports it instead of claiming a mount. |
| TDLib | Telegram backend | **Yes** (`tdjson.dll` 1.8.71) | Vendored under `E:\NYXO-tools\deps`, loaded at runtime via `LoadLibrary`. |
| Qt 6 Widgets | Desktop GUI | **Yes** (6.8.3 MSVC 2022 x64 at `E:\Qt6`) | Installed with `aqtinstall`. `scripts\build.bat` carries the GUI inside `nyxo.exe` when Qt is present and copies the runtime with `windeployqt`; it degrades to a GUI-less build with a warning otherwise. |
| SQLite | Metadata DB | **No** | Vendored amalgamation (small, public domain) is the intended route. |
| GoogleTest | Tests | **No** | CMake `FetchContent` or vendored copy. |
| spdlog | Logging | **No** | FetchContent or vendored. |
| Protobuf | Serialization | **No** | Optional; a compact custom framing format is the fallback to avoid a heavy dependency. |
| OpenSSL | TDLib dependency + AES-GCM | **No** | Windows CNG (`bcrypt`) is the fallback for AES-256-GCM and SHA-256. |

## 4. Privileges and OS configuration

| Check | Result | Impact |
|---|---|---|
| Elevation | **Not elevated** | Installing the WinFsp driver and mounting N: require an elevated step (UAC). |
| Long paths | `LongPathsEnabled` not set | Paths are limited to MAX_PATH unless the user enables long paths or the app uses `\\?\` prefixes. Supporting `\\?\` is required. |
| Developer Mode | Not enabled | No impact for a normal Win32 app. |
| Network | GitHub and telegram.org reachable (HTTP 200) | Dependency downloads and TDLib access are possible. |

## 5. Blocking issues and their resolution

1. **C: has 3.1 GB free.** All SDKs, builds and caches go to E:/G:. The project itself is small and stays on C:.
2. **No Windows SDK.** Resolved with the official NuGet SDK packages on E: (verified).
3. **No WinFsp / Qt / TDLib.** These require installation or long builds; see `dependency-plan.md`.
4. **No elevation.** Mounting N: and installing the driver need an elevated run. The GUI and service can be developed and unit-tested without mounting.
5. **Telegram API credentials.** Real Telegram integration requires the user's `api_id`/`api_hash` and an authorized account. These must never be hardcoded; they are supplied at runtime.

## 6. Verdict

The host is **usable for development** with a portable toolchain on E:. It cannot build the full product on C: alone, and it cannot mount N: from the current non-elevated shell. Phase 1 (Telegram engine) is additionally blocked on Telegram API credentials for live tests.
