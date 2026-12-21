# NYXO STORAGE — Dependency Installation Plan

All installs go to **E:** (and G: as fallback). C: is left untouched beyond source code.

## A. WinFsp (filesystem)

```powershell
winget install --id WinFsp.WinFsp --location E:\NYXO-tools\winfsp --accept-source-agreements --accept-package-agreements
```

- Requires elevation (UAC prompt). Installs the kernel-mode driver `winfsp-x64.sys` plus `winfsp-x64.dll`.
- After install, verify `C:\Program Files (x86)\WinFsp\inc\winfsp\winfsp.h` (or the chosen location) and `winfsp-x64.dll`.
- The N: mount itself also requires elevation; development and unit tests do not.

## B. Qt 6 (desktop GUI) — installed

Done on this host:

```powershell
pip install aqtinstall
python -m aqt install-qt windows desktop 6.8.3 win64_msvc2022_64 --outputdir E:\Qt6
```

- Installed at `E:\Qt6\6.8.3\msvc2022_64` (~1.5 GB). Only `qtbase`
  (Core/Gui/Widgets) is needed; the Qt Creator tooling is not.
- `scripts\build.bat` picks it up via `%NYXO_QT_DIR%` and runs `windeployqt` so
  the built `nyxo.exe` carries its own Qt runtime.

## C. TDLib (Telegram backend)

Built from source with the portable MSVC toolchain. Requires OpenSSL and zlib.

```powershell
# zlib
git clone https://github.com/madler/zlib.git E:\NYXO-tools\src\zlib
cmake -S E:\NYXO-tools\src\zlib -B E:\NYXO-tools\build\zlib -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=E:\NYXO-tools\deps
cmake --build E:\NYXO-tools\build\zlib --target install

# OpenSSL (prebuilt Windows binaries)
# download from https://slproweb.com/products/Win32OpenSSL.html into E:\NYXO-tools\openssl

# TDLib
git clone --recursive https://github.com/tdlib/td.git E:\NYXO-tools\src\td
cmake -S E:\NYXO-tools\src\td -B E:\NYXO-tools\build\td -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=E:\NYXO-tools\deps;E:\NYXO-tools\openssl -DCMAKE_INSTALL_PREFIX=E:\NYXO-tools\deps
cmake --build E:\NYXO-tools\build\td --target install
```

- TDLib is large (~several hundred MB source, long compile). Plan for a multi-hour build on this CPU.
- TDLib's C++ API is the integration surface; no Python/Node wrapper is used.

## D. Vendored small dependencies (FetchContent or vendored copies)

- **SQLite amalgamation** (`sqlite3.c` + `sqlite3.h`) — vendored into `third_party/sqlite/`.
- **GoogleTest** — `FetchContent` or vendored.
- **spdlog** + **fmt** — `FetchContent` (header-only mode available).
- **BLAKE3** — vendored C reference implementation with SIMD.
- **Protocol Buffers** — *not* used. A compact hand-rolled framing format (length-prefixed, versioned) is used instead to avoid a heavy build and keep the dependency footprint small.

## E. Encryption

Use **Windows CNG** (`bcrypt.dll`) for AES-256-GCM and SHA-256. It ships with Windows 10/11, needs no install, and is the preferred crypto provider. BLAKE3 is used for content hashing where available.

## F. vcpkg

Not used. The dependency set is small enough that vendoring + CMake FetchContent keeps the build reproducible without a package manager and avoids consuming C:.

## G. Order of installation (matches development phases)

1. Phase 1: TDLib + OpenSSL + zlib (Telegram engine).
2. Phase 2: SQLite vendored (metadata) — no install needed.
3. Phase 3: WinFsp (filesystem) — elevated install.
4. Phase 6: Qt 6 (GUI) — done (`E:\Qt6\6.8.3\msvc2022_64`).
5. Tests/benchmarks: GoogleTest + spdlog via FetchContent — no install needed.
