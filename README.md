# NYXO STORAGE

High-performance virtual cloud drive backed by Telegram (TDLib), for Windows
and Android. C++23, Qt 6, WinFsp, Android NDK, SQLite, AES-256-GCM (Windows CNG
on the desktop, OpenSSL 3 on Android). No Python or Node in the product.

Both applications are built from one shared core, kept in `shared/`. The
Windows app lives in `desktop/`, the Android app in `android/`; they are
separate apps with separate installers and are never mixed in the repository.

**Status: work in progress.** What exists is real, compiled and tested; what
does not exist is listed as not implemented below. No feature is claimed
complete unless it is implemented and verified.

## What works today (verified on this machine)

| Area | State | Evidence |
|---|---|---|
| TDLib 1.8.71 loaded at runtime (`tdjson.dll` via `LoadLibrary`, no import lib) and connected to Telegram with the owner's `api_id`/`api_hash` | **Done** | `scripts\login.bat --probe` → `auth=wait_phone_number connection=ready`, `PROBE OK` |
| Auth state machine (phone → code → optional 2FA password, QR link state, E.164 phone normalisation, duplicate-submit guard) | **Done** | 8 unit tests |
| `TdlibClient` backend: login requests, upload a local file to Saved Messages returning only after `updateMessageSendSucceeded` (with final message id), prefix `downloadFile`, `readFilePart` (1 MiB chunks, base64 decoded), `getFile`, `getRemoteFile`, `deleteMessages`, progress callbacks | **Done and verified against real Telegram** | row below |
| **Real end-to-end round-trip on Telegram** — a 300,000-byte file uploaded by one process and downloaded by a **separate** process, byte-identical | **Done** | `PUT OK` / `GET OK`; source and result both `sha256=261b5cda8d57c4b99b8727706b2771ddff406bedad9f5fbb8528ec87ded1d130` |
| Interactive owner login + verified 2 MiB round-trip tool (`nyxo_login`) | **Built**; waits for the owner's phone number and login code | `scripts\login.bat` |
| AES-256-GCM encryption at rest for every sealed segment block: fresh random 96-bit nonce per block, AAD binds node/segment/block/offset/length, envelope `NXB1 ‖ nonce ‖ ciphertext ‖ tag`; plaintext is never uploaded by the engine | **Done** | 11 crypto/keystore unit tests + engine encryption tests |
| DPAPI-protected master key (`keys\master.key`, current Windows user) and passphrase-wrapped recovery file (PBKDF2-HMAC-SHA256, 300,000 iterations, AES-256-GCM) | **Done** | 11 crypto/keystore unit tests; `nyxo_ctl recovery-create` / `recovery-restore` |
| TDLib session database encrypted with a passphrase derived from the master key (`database_encryption_key`) | **Done** | `scripts\login.bat --probe` recreates and opens the encrypted database, `PROBE OK` |
| Block / segment math: 4096-aligned fetch planning, read coalescing, 1900 MiB per-object segmentation, 1 PB namespace math without materialising | **Done** | 12 unit tests |
| SHA-256 via Windows CNG (BCrypt), streaming, constant-time compare | **Done** | 4 unit tests; 221.4 MiB/s benchmark |
| SQLite metadata store: nodes tree with case-insensitive unique names, segments, chunk records, WAL + `synchronous=FULL` + foreign keys, schema versioning (`user_version`), transactions, `integrity_check` + logical consistency checks (segment coverage, confirmed-without-reference) | **Done** | 14 unit tests |
| Storage engine: per-file staging, `seal()` → block SHA-256 + AES-256-GCM + segment split + SQLite transaction + async upload queue with retries, file marked `Synced` **only** after every segment is confirmed, staging removed only then; verified reads (remote prefix fetch + `readFilePart` + AES-GCM open + SHA-256 per block, failed block never served), bounded LRU RAM cache, restart recovery (`Uploading` → `Pending`, missing staging → `RecoveryRequired`, never falsely synced), removal with best-effort remote delete and surfaced warnings | **Done**; 13 unit tests against an in-memory `TelegramBackend` double **plus a real Telegram round-trip across processes** | 13 engine tests + live run |
| **Data survives a disconnect or crash** — a failed or interrupted upload never discards the staged bytes; the next start `recover()`s them and the CLI/GUI can `retryFailed`. Restarting after a hard kill completes the upload instead of losing it | **Done and verified against real Telegram** | wrote 2 MiB, killed the process mid-upload, restarted: staging kept, `recover()` finished the upload, download `sha256=0f6b0b24c8a4fde61974e1cf5cbf78d99bcddbc2a431e7cc57b5c683463a7c73` matched the original |
| **Mount at sign-in, invisibly** — per-user `HKCU\...\Run` entry that runs a generated `mount-on-login.vbs`; `WScript.Shell.Run` with window style `0` starts `nyxo mount-on-login` with no console window at all, so sign-in shows nothing | **Done and verified** | `ctl autostart on N:` registers `wscript.exe //B //Nologo "...\mount-on-login.vbs"`; that exact command mounted `N:` reporting `Size : 1000000000000000` and stayed resident |
| **The drive outlives the app window** — closing the GUI hides it to the tray and keeps the process (and the WinFsp volume) alive; only "Quit and unmount" releases it | **Done and verified** | opened the GUI, it auto-mounted `N:`, posted `WM_CLOSE`: process still running, `N:` still mounted, file still readable, capacity still `1000000000000000` |
| **Any file, at any size, survives the round trip** — a Write never changes the size, so out-of-order and concurrent kernel writes cannot shrink a file, and overwriting an already-uploaded file re-stages and re-uploads it instead of being refused | **Done and verified on the real mounted drive** | 1 B, 5 B, 100 B, 4 KiB, 64 KiB, 128 KiB, 128 KiB+1, 200 KB, 1 MiB, 5 MiB and 12 MiB `cat > N:\...` / `cp` writes all came back byte-identical (`sha256` match); 12 Qt DLLs copied in parallel match their sources; a 112 MB `.msi` matches its source |
| **The drive behaves like `C:`** — programs execute from `N:` and installers read packages from it | **Done and verified** | `N:\...
yxo.exe --version` printed `NYXO STORAGE 0.1.0`; `whoami.exe` copied to `N:` ran; `WindowsInstaller.Installer` opened a 112 MB `.msi` on `N:` and read `ProductName`/`Subject` |
| **Whole-tree capacity accounting** — free space reflects files at any depth, not only top-level entries | **Done and verified** | nested 5 MiB write to `N:/final/deep/deeper` shrank `FreeSpace` by exactly `5242880` |
| `nyxo_ctl` command-line front end: `status`, `put`, `get`, `ls`, `stat`, `rm`, `mkdir`, `check`, `recovery-create`, `recovery-restore`, `vault-save`, `vault-restore` | **Done**; core verbs exercised against the live account, including `put`/`get`/`stat`/`ls`/`rm` with a real remote delete; vault CLI compiles and unit tests pass against the in-memory backend | `scripts\ctl.bat` |

Full suite: **101 tests in 12 suites, all passing** (`nyxo.exe test`), zero
warnings at `/W4 /permissive- /utf-8`.

### Android status

The Android app compiles and packages cleanly: `:app:assembleRelease` produces
`app-release.apk` (18 MB, verified not debuggable, lint clean) containing
`lib/arm64-v8a/{libnyxo.so, libtdjson.so, libc++_shared.so}` and all eleven
classes, and its JNI surface is verified mechanically — the 41
`external fun` declarations in `NyxoCore.kt` match the 41 exported
`Java_com_nyxo_storage_NyxoCore_*` symbols in `libnyxo.so` exactly, in both
directions.

What is **not** yet verified: the app has not been launched on a physical device
or an emulator. No Android device was attached to this machine and no emulator
system image is installed, and ARM64 code cannot execute on this x86_64 host.
So the cryptographic path, the document provider, the UI, per-account scoping
and the Android vault controls are verified by inspection and by compilation,
not by running. `nativeSelfCheck()` (the AES-GCM round trip, the SHA-256
known-answer test and the TDLib load probe) exists precisely so this can be
confirmed on a real phone in one tap: **Settings → Run self-check** should
report `gcm=OK; sha256=OK; tdlib=OK`.

Benchmarks: see [`docs/benchmarks.md`](docs/benchmarks.md). Engine numbers use
an in-memory fake backend plus the real AES-256-GCM path; they are local
engine/cache/SQLite costs, **not** Telegram network throughput.

## Install (no technical knowledge needed)

Both applications are on the same release page. They are separate downloads and
separate apps; install either one or both, in any order. Nothing is mixed
between them.

### Windows

1. Open https://github.com/cursedheist-byte/nyxo-storage/releases/latest and
   download **`NYXO-STORAGE-Setup.exe`**.
2. Double-click it. Windows may show a SmartScreen warning, because the file is
   not code-signed yet: choose **More info → Run anyway**.
3. That is all. The setup copies the app to `%LOCALAPPDATA%\NYXO\app`, puts a
   **NYXO STORAGE** shortcut on the desktop and starts the app. It asks no
   questions, shows no licence page and no "finished" box — the window
   appearing *is* the confirmation.

The first time the app starts it checks whether the two things it needs from
Windows are installed. **When they are, nothing extra is shown**: the normal
window appears. **When something is missing**, one dialog names each missing
item, says what stops working without it, and offers a single
**Install and continue** button that downloads and installs everything (one
UAC prompt), then starts the app normally. A downloaded prerequisite installer
is cached under `%LOCALAPPDATA%\NYXO\cache` until it runs, so dismissing UAC or
retrying does not download the same 25 MB Microsoft runtime again; each cached
installer is removed after a successful install or a damaged install attempt.

### Android

1. On the same release page, download **`NYXO-STORAGE-Android.apk`**.
2. Tap it, and allow **Install unknown apps** for whichever app you downloaded
   it with (Chrome, Files, …). Android asks once.
3. Open **NYXO STORAGE** and sign in to Telegram.

The build is `arm64-v8a`, which is every phone from roughly 2017 onwards. It
needs **Android 8.0** or newer (`minSdk 26`). The app asks for internet access
and nothing else: no storage permission, no contacts, no location.

Once connected, press **Mount device**. The 1 PB volume is exposed to Android as
a Storage Access Framework provider, so it is available in the system file
picker and in file managers that browse document providers. **Open in Files**
opens the provider root directly in the phone's document browser instead of an
in-app browser. Android has no writable kernel mount for an ordinary app, so
this provider is how the drive becomes available outside NYXO.

One limit is worth stating plainly: **Files by Google** (the file manager whose
Browse screen shows Categories, Collections and All storage with Internal
storage, SD card and Other storage) builds the All storage cards only from
`StorageManager` system volumes. It lists every third-party document provider
inside **Other storage**, and no provider column or root flag can add a card
beside Internal storage or an SD card. Its current release
(`com.google.android.apps.nbu.files` 1.13615) was inspected to confirm this;
tapping a third-party provider there also launches that provider's app rather
than browsing its files in place. The provider still sets
`FLAG_REMOVABLE_SD`, so file managers built on AOSP DocumentsUI (which honour
that flag) can show the root among storage devices. The 1 PB figure is a quota,
not physical storage.

## Encryption and key management

- Uploaded content is encrypted **before** it leaves the machine. The engine
  hashes and encrypts each 4 MiB block into a self-describing envelope
  (`NXB1` magic, 12-byte nonce, ciphertext, 16-byte GCM tag). The Telegram
  document therefore contains ciphertext plus 32 bytes of overhead per block;
  the segment hash and per-chunk SHA-256 remain plaintext/logical values.
- The master key is 32 random bytes, stored in `keys\master.key` protected with
  Windows DPAPI (current user) on Windows and wrapped by an Android Keystore
  AES-256-GCM key on Android. It is never printed and is wiped from memory
  after use.
- **Per-account local scopes.** The first Telegram account to sign in on a
  device owns the legacy locations (`keys\master.key`, `meta\nyxo.db`,
  `staging\`, and the legacy Keystore alias/app directories on Android). Any
  additional account gets `accounts\<userId>\...` with its own wrapped master
  key, metadata database and staging directory, so signing out and into another
  account never mixes or exposes another account's files. The TDLib session
  database keeps its own stable key (DPAPI file on Windows, Keystore alias on
  Android; seeded from the legacy primary key on upgrade so an existing session
  still opens), so adopting a vault's account master key never locks the
  signed-in Telegram session out of its database.
- **Encrypted vault (Telegram-backed backup and restore).** In Settings on
  Windows or Android set a vault passphrase (at least 8 characters; kept in
  memory for the session only, never written to disk), then press **Back up
  now** or enable automatic backup. Automatic backup uploads once the metadata
  has been quiet for about 20 seconds. A vault is one Telegram document in
  Saved Messages captioned `NYXOVAULT1 v=1 acct=<id> ts=<ms> bytes=<n>`. It
  carries the account master key wrapped with a key derived from the passphrase
  (PBKDF2-HMAC-SHA256, 300,000 iterations, fresh salt and nonces) and the file
  index snapshot (directories, `Synced` files, confirmed segments and verified
  chunks; no staging paths) encrypted with AES-256-GCM under the account master
  key. The passphrase is never stored or sent in clear. After a new backup is
  confirmed, older snapshots for that account are deleted.
- **Restore rules.** Restore downloads the newest vault for the signed-in
  account. If the vault carries a different master key and the local store has
  no files yet (fresh install), the key is saved to DPAPI/Keystore and adopted
  before the snapshot is applied. If local files already exist, a differing key
  is refused with an explanation, and when keys match existing local nodes are
  kept: directories merge by name, differing local file contents are never
  overwritten (a warning is shown), and files not present in the snapshot stay.
  Only `Synced` files are in the snapshot; pending staging files are not
  included.
- **Verification status.** The desktop vault paths are covered by unit tests
  against the in-memory Telegram backend; neither platform has exercised a
  vault backup/restore against a live Telegram account yet, and the Android
  side is compile- and inspection-verified only (no device attached).
- **Back up the key.** If the key file is lost (Windows profile reset, another
  PC, disk failure), encrypted data cannot be read. Create a passphrase recovery
  file and keep it separate:

  ```bat
  scripts\ctl.bat recovery-create D:\safe\nyxo-recovery.nyxorec
  scripts\ctl.bat recovery-restore D:\safe\nyxo-recovery.nyxorec
  ```

- **Not encrypted:** the local metadata SQLite database (file names, sizes,
  hashes, Telegram message/file ids), the pre-`seal()` staging `.part` file
  (plaintext until sealed), TDLib's log, and plaintext blocks held in RAM/cache.
  Sealed segment staging files, all engine uploads and the vault document are
  encrypted.

## Less data and battery use

- TDLib runs at verbosity 1 with its log capped at 10 MiB, local network
  statistics off, and a bounded file cache (256 MiB / 7 days) so recently read
  segments are not downloaded again. The client caches remote-id to local-file-id
  resolution and the Saved Messages chat id instead of repeating
  `getRemoteFile`/`createPrivateChat` round trips, and transfer waits are
  event-driven rather than 100 ms polls.
- On Android the UI no longer rewrites unchanged widgets every tick, stats and
  labels are only updated when their source value changes, directory/stat
  provider calls use one JNI call where possible, and JNI streaming reuses a
  per-thread buffer instead of allocating a new multi-megabyte array on every
  read or write. The storage engine batches seal/metadata work in one
  transaction, caches pending/synced byte totals by metadata version, and removes
  directories in one transaction.
- On Windows the prerequisite installer caches downloads under
  `%LOCALAPPDATA%\NYXO\cache` across UAC cancellations and retries, and the GUI
  updates tables/cards only when their content changes.

These changes are verified by builds, unit tests and the desktop layout check,
not by measured on-device data/battery profiling (no Android device was
available).

## Not implemented yet (honest list)

- **Real-account round-trip**: **done.** The owner signed in, and a
  300,000-byte file was uploaded by one process and read back byte-identically
  by a separate one (`sha256=261b5cda…`). `put`/`get`/`stat`/`ls`/`rm` all ran
  against the live account, with the remote message really deleted.
- **Interrupted-transfer resume of a half-uploaded segment**: an unfinished
  segment restarts from the beginning rather than resuming its byte offset.
- **N: drive mount (WinFsp)**: **done.** `nyxo.exe ctl mount N:` mounts a real
  WinFsp volume at `N:`. Windows reports it as `NYXO STORAGE` / file system
  `NYXO` with `TotalSize = 1'000'000'000'000'000` bytes (1 PB) and an honest
  `FreeSize`; `dir N:\`, `copy`, `type` and directory listings all work, files
  survive unmount/remount, and a 4096-byte copy read back byte-identically
  (`sha256=ff8aa168…`). Press Ctrl+C to unmount.
- **Modifying/truncating an already synced file**: rejected explicitly (no
  copy-on-write re-upload yet). Files can only be written before `seal()`.
- **Deduplication, SSD cache tier, pinned cache, read-ahead prefetch**: not implemented.
- **Rate-limit (`retry_after`) handling**: **done.** A 429 is no longer
  retried after a fixed delay. TDLib's `retry_after` is carried through
  `UploadResult`/`DownloadResult`, and the engine waits exactly that long,
  interruptibly, on its own retry budget so a flood wait cannot consume the
  ordinary upload retries. A wait longer than `maxServerRetryAfter` (300 s) is
  not slept through inside a worker — the segment fails with the required
  interval in its message and the staged bytes are kept for `retryFailed`.
  Synchronous reads never sleep on a flood wait; they fail with the required
  interval named. A flood wait that TDLib reports asynchronously, after a send
  was already accepted, aborts the in-flight upload/download immediately
  instead of idling to its 24 h / 30 min deadline. 4 unit tests pin this. Not
  verified against a real 429 (Telegram would have to flood-limit the owner's
  account on purpose), and the asynchronous-error path needs a live client, so
  it is not unit-tested.
- **Windows service installation / code signing**: the per-user installer is
  done (see *Install* above) and there is an autostart-at-sign-in helper, but
  there is no machine-wide Windows *service*, and the executable is **not
  code-signed**, so SmartScreen warns on the first run.
- **GUI packaging**: done — `dist\NYXO-STORAGE-Setup.exe` is one file that
  installs the Qt 6 GUI and the plugins it loads.
- **1 PB**: a configured *quota* (`kMaxVirtualCapacity` in `version.h`), reported
  as `TotalSize` with a genuinely computed `FreeSize` (quota minus real
  top-level bytes). It is not physical capacity and not achievable Telegram
  storage; it caps nothing, it only labels the namespace.

## Desktop GUI (Qt 6)

The GUI is built into `nyxo.exe` (`nyxo.exe gui`) and runs. It is a thin view over
`src/gui/application_controller.*`, which owns the same key file, SQLite
metadata, TDLib client and storage engine the CLI uses. Every number shown is
read from that live state; nothing is synthesized.

| File | Role |
|---|---|
| `src/gui/application_controller.*` | Real backend facade: master key, metadata, TDLib, engine, WinFsp detection, snapshots and user actions |
| `src/gui/nyxo_gui.*` | Main window with Dashboard, Transfers and Settings tabs |
| `src/gui/nyxo_auth_window.*` | Telegram sign-in driven by the real TDLib auth state machine |

What the GUI does today, verified by launching it on this machine:

- Reports real Telegram state. A network `Ready` connection with no signed-in
  account shows **Telegram · Not signed in**; it does not claim to be connected.
- Signs in through the real auth flow (phone → code → 2FA password), asking for
  one field at a time and advancing only when TDLib does.
- Shows synced/pending/cache/queue accounting from the engine and metadata store.
- Lists stored files and in-progress transfers from the real SQLite state.
- Mounts the same real WinFsp volume the CLI does, and reports plainly when the
  driver is missing instead of claiming a drive.

Verified behaviour: a file node written to the store appeared in the GUI's
"Stored files" table as `report.pdf / Upload / Synced / 1.00 MiB`, and removing
it from the store removed the row.

The interface is **black** with white type: `#000000` window, `#1c1c1e` cards,
`#f5f5f7` text, one high-contrast primary action and no accent colour. Status is
carried by weight and fill (a solid white pill means "working", a dim grey one
means "not yet"), never by hue. The sign-in dialog shares the same palette.

Each tab lives in a `QScrollArea`, so a page keeps its natural height instead of
Qt compressing the cards into the tab and drawing text outside its own box.

### Checking the layout mechanically

Text clipping is easy to miss in a screenshot and easy to introduce by accident,
so it is measured by a command rather than by eye:

```bat
nyxo layout-check
```

It renders the window at its **minimum** size (900x620, where text runs out of
room first), switches through every tab, lets Qt settle the layout, then reports
any label, button or group-box title whose text does not fit its box, plus
siblings that overlap. It prints `LAYOUT OK` and exits 0 when everything fits.
The current build passes at minimum size.

**Not yet in the GUI**: browsing/opening files on a mounted drive from inside
the GUI, bandwidth throttling controls (the engine has no throttle), and
pause/resume of a single transfer.

### Mount at sign-in

The Settings page has **"Mount the drive automatically when I sign in to
Windows"**, and the same feature is available from the CLI:

```bat
nyxo ctl autostart status      :: show the current state
nyxo ctl autostart on N:       :: enable, mounting N: at sign-in
nyxo ctl autostart off         :: disable
```

It is implemented as a per-user `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`
value (`NYXO STORAGE`) pointing at a generated hidden launcher,
`wscript.exe //B //Nologo "<data root>\mount-on-login.vbs"`, which runs
`nyxo mount-on-login`. Three consequences worth knowing:

- **No elevation.** Writing a `Run` value needs no administrator rights, and the
  entry starts with the signed-in user's own token. A Task Scheduler `ONLOGON`
  task was tried first and rejected: `schtasks /SC ONLOGON` needs elevation.
- **Nothing is shown at sign-in.** `nyxo.exe` is a console-subsystem binary, so a
  `Run` entry pointing straight at it flashes a console window before it can
  call `FreeConsole()`. The generated VBScript starts it through
  `WScript.Shell.Run(..., 0, False)`, whose window style `0` creates the process
  with no window at all. `mount-on-login` also hides and frees any console it is
  given, as a second line of defence.
- **Mounts before the app opens, and outlives it.** `mount-on-login` starts the
  engine, mounts the drive and stays resident, so the volume is already there at
  the desktop. It never shows a window and logs to
  `<data root>\mount-on-login.log`.

Closing the desktop window does **not** unmount the drive. The window hides to a
tray icon and the process keeps owning the WinFsp volume, so files stay
reachable and the free-space figure stays live. "Quit and unmount" in the tray
menu is the deliberate way to take the drive down.

Preferences live in `<data root>\settings.ini` as plain `key=value` lines. A
malformed value falls back to its default rather than stopping the app.

### Prerequisites for the GUI

Qt 6 MSVC x64 is required to build. `scripts\build.bat` looks for
`%NYXO_QT_DIR%` (default `E:\Qt6\6.8.3\msvc2022_64`) and builds the GUI when it
is present, otherwise it builds everything except the GUI with a warning.
The Qt runtime is copied next to `nyxo.exe` via `windeployqt`, so end users do
not need a Qt installation.

```bat
pip install aqtinstall
python -m aqt install-qt windows desktop 6.8.3 win64_msvc2022_64 --outputdir E:\Qt6
scripts\build.bat
```

## Build

```bat
scripts\build.bat
scripts\package.bat   :: then build dist\NYXO-STORAGE-Setup.exe
```

Configures with CMake/Ninja into `E:\NYXO-build` (C: is left untouched; the
machine only has ~3 GB free on C:) and produces **one executable**:

- `nyxo.exe` — a single console binary that dispatches to every tool by
  subcommand, so there is nothing to install separately and no child processes:

```bat
nyxo.exe gui        :: desktop GUI (also the default with no arguments)
nyxo.exe ctl ...    :: encrypted-storage command line
nyxo.exe ctl mount  :: mount the drive (default N:), Ctrl+C to unmount
nyxo.exe ctl drive  :: report driver presence and the configured quota
nyxo.exe layout-check :: measure every tab and report clipped or overlapping text
nyxo.exe login      :: real Telegram login + round-trip verification
nyxo.exe service    :: status front end
nyxo.exe test       :: test suite
nyxo.exe bench      :: local benchmarks
nyxo.exe help       :: usage
```

`NYXO_MONOLITH` (default `ON`) controls this. Setting `NYXO_MONOLITH=OFF` builds
the six separate executables (`nyxo_gui`, `nyxo_ctl`, `nyxo_login`,
`nyxo_service`, `nyxo_tests`, `nyxo_bench`) instead; both modes are verified to
build cleanly. The console subsystem is kept so CLI output works, and the GUI
path calls `FreeConsole()` on startup.

`scripts\build.bat` sources `scripts\telegram.local.bat` when it exists. That
file holds the owner-level `NYXO_TG_API_ID` / `NYXO_TG_API_HASH` and is
git-ignored. End users never see or enter these values.

`nyxo.exe` reads its Qt binaries from 11 DLLs copied next to it by
`windeployqt --no-compiler-runtime`; a Qt installation is not required to run.

## Tests

```bat
set NYXO_TEST_DIR=E:\NYXO-test
E:\NYXO-build\nyxo.exe test
```

## Authorize Telegram once (owner only)

```bat
scripts\login.bat --probe
```

Non-interactive connectivity probe. Starts TDLib, reports the authorization and
connection state, never submits a phone number (so it cannot trigger a login
code). Currently prints `PROBE OK`.

```bat
scripts\login.bat
```

1. Prompts for the owner's phone number in international format (`+...`).
   Telegram sends the login code into the owner's Telegram app.
2. Prompts for the code, then the two-step verification password if enabled
   (input hidden).
3. Once authorized, uploads a deterministic 2 MiB test file to Saved Messages,
   waits for Telegram's confirmation, downloads it, reads it back from TDLib's
   cache in mixed chunk sizes, compares SHA-256, deletes the remote message and
   removes the local test file. Prints `ROUNDTRIP OK` only on a full match.

After that, encrypted storage operations use the same persisted session:

```bat
scripts\ctl.bat status
scripts\ctl.bat put C:\path\report.pdf docs\report.pdf
scripts\ctl.bat ls docs
scripts\ctl.bat get docs\report.pdf C:\path\report-copy.pdf
scripts\ctl.bat stat docs\report.pdf
scripts\ctl.bat check
scripts\ctl.bat rm docs\report.pdf
```

`put` stages, seals, encrypts and uploads; it prints `PUT OK` only after
Telegram confirmed every segment. `get` decrypts and verifies each block and
the whole-file SHA-256 before renaming the output into place.

Data lives under `%LOCALAPPDATA%\NYXO` by default (`C:\Users\<you>\AppData\Local\NYXO`);
override with `NYXO_DATA_DIR`: master key in `keys\master.key`, metadata in
`meta\nyxo.db`, sealed/pending staging in `staging\`, TDLib session database in
`tdlib\db` (encrypted) and its file cache in `tdlib\files`. Additional Telegram
accounts on the same machine use `accounts\<userId>\` with the same layout. The
GUI Settings page manages vault passphrase, manual backup and restore; the CLI
also has `nyxo ctl vault-save` / `vault-restore`, where restore expects the
account's existing master key (fresh-install key adoption is done by the GUI).

### TDLib integration bugs found and fixed by the live round-trip

Running against real Telegram (not the in-memory double) exposed three genuine
bugs that unit tests could not catch. All three are fixed:

1. **`Chat not found` on upload.** `uploadFile` sent `sendMessage` to the
   account's *user* id. TDLib addresses a chat by *chat* id, so Saved Messages
   must be resolved first with `createPrivateChat { user_id, force: true }`.
2. **Session database settings dropped file ids.** `use_file_database`,
   `use_message_database` and `use_chat_info_database` were `false`, so a
   TDLib file id did not survive a restart and the next process got
   `400 File not found` for a file still on the server. They are now `true`.
   Changing these requires recreating an existing `tdlib\db`.
3. **Two removed/mistyped TDLib calls.** The request class `readFile` no longer
   exists in TDLib 1.8.71; the supported call is `readFilePart`, and it answers
   with a `data` object (base64) rather than the older `filePart` type.

A related correctness fix: a TDLib local `file.id` is only valid inside the
session that produced it. The durable identifier is `file.remote.id`, so the
metadata store now persists `remote.id` and `TdlibClient` resolves it back to a
session-local id through `getRemoteFile` before any download or read. Without
this, upload and download only ever worked inside one process.

If an older pre-encryption build created an unencrypted TDLib session database,
the first run with encryption enabled reports `Wrong database encryption key`.
Delete `<data root>\tdlib\db` once and log in again; files already in Saved
Messages are unaffected.

## Repository layout

The two applications are kept in separate directories and share one core. The
Windows app, the Android app and the shared code are never mixed.

```text
desktop/                 Windows application (unchanged behaviour)
  include/nyxo/          Windows-only headers (security/keystore.h, env.h, …)
  src/                   Qt GUI, WinFsp filesystem, keystore, CLI, tests
  tests/, benchmarks/
  scripts/               env.bat, build.bat, package.bat, login.bat, ctl.bat
                         (telegram.local.bat ignored)
shared/                  compiled by BOTH apps
  include/nyxo/
    telegram/            auth.h, backend.h, tdlib_client.h
    storage/             chunker.h, engine.h
    metadata/            store.h
    security/            crypto.h, hash.h   (platform-neutral)
    platform/platform.h  the only OS seam: libraries, environment, sleep
    version.h
  src/                   core/ (auth_state, backend, version), telegram/tdlib_client,
                         metadata/store, storage/{chunker,engine}
  platform/windows/      crypto_windows.cpp, hash_windows.cpp (CNG), platform_windows
  platform/android/      crypto_android.cpp, hash_android.cpp (OpenSSL 3), platform_android
android/                 Android application
  app/src/main/java/com/nyxo/storage/   Kotlin UI, session, Keystore, provider, JNI
  app/src/main/cpp/      nyxo_jni.cpp (JNI bridge), CMakeLists.txt
  app/src/main/res/      theme, strings, launcher icon
  build.gradle.kts, settings.gradle.kts, gradle.properties
                         (local.properties ignored: holds api_id/api_hash)
third_party/             SQLite 3.55.0 amalgamation, nlohmann/json 3.11.3
                         (used by shared/ and desktop/)
prebuilt/                per-ABI third-party libs; see prebuilt/README.md
                         (contents gitignored: libtdjson.so, OpenSSL archives)
docs/                    architecture, environment audit, dependency plan,
                         risks & limitations, benchmarks
```

Both apps compile the *same* `shared/` sources. That is what makes the features
identical rather than reimplemented: block sealing, segmentation, recovery,
retry and flood handling are literally the same functions on both platforms.

Only two things are platform-specific, each behind an unchanged shared header:
`security/crypto.h` + `security/hash.h` (CNG on Windows, OpenSSL 3 on Android,
with the same envelope and the same additional authenticated data), and
`platform/platform.h` (dynamic library loading and environment).

## Building each app

Windows, from `desktop/`:

```bat
scripts\build.bat            :: -> E:\NYXO-build\nyxo.exe (GUI + CLI + tests)
scripts\package.bat          :: -> desktop\dist\NYXO-STORAGE-Setup.exe
```

Android, from `android/`:

```bat
gradlew.bat :app:assembleRelease   :: -> app\build\outputs\apk\release\app-release.apk
```

The Android build needs the NDK, CMake and a prebuilt `libtdjson.so` for the
target ABI; `prebuilt/README.md` explains how to produce one from the TDLib
sources. `android/local.properties` supplies `nyxo.telegram.apiId` and
`nyxo.telegram.apiHash` and is never committed.

The release APK is signed with the local debug key (`build.gradle.kts` points
the release `signingConfig` at it). That is deliberate for GitHub Releases,
which is not the Play Store: it produces an APK that installs, and it keeps the
signing key out of the repository. It does mean updates must keep using the same
key; rotating it would require uninstalling first.

## Documentation

- [`docs/architecture.md`](docs/architecture.md) — design
- [`docs/environment-audit.md`](docs/environment-audit.md) — host audit
- [`docs/dependency-plan.md`](docs/dependency-plan.md) — dependency choices
- [`docs/module-implementation-plan.md`](docs/module-implementation-plan.md) — phases and progress
- [`docs/risks-and-limitations.md`](docs/risks-and-limitations.md) — risks, current limitations
- [`docs/benchmarks.md`](docs/benchmarks.md) — measured numbers and interpretation
