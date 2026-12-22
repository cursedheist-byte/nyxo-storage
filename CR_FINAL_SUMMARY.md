# NYXO STORAGE — current verified status

Everything below was executed on this machine and is reproducible. The README
holds the detailed feature matrix; this file is the short, honest ledger.

## Build

`scripts\build.bat` configures and builds from a clean directory with zero
errors and zero `/W4` warnings, and produces **one executable**, `nyxo.exe`,
which dispatches to every tool by subcommand:

| Command | Purpose |
|---|---|
| `nyxo.exe gui` | Qt 6 desktop application (Dashboard / Transfers / Settings); also the default with no arguments |
| `nyxo.exe ctl ...` | Encrypted storage CLI (`status put get ls stat rm mkdir check recovery-* mount drive`) |
| `nyxo.exe login` | TDLib probe and interactive owner login |
| `nyxo.exe service` | Status/version reporter |
| `nyxo.exe test` | Unit tests |
| `nyxo.exe bench` | Local benchmarks |

This is real function dispatch inside one process (`nyxo::app::run*`), not a
launcher spawning child processes. `NYXO_MONOLITH=OFF` still builds the six
separate executables, and both modes were verified to build from scratch.

Qt 6.8.3 MSVC 2022 x64 was installed with `aqtinstall` to `E:\Qt6`; the build
copies the 11 needed Qt DLLs beside `nyxo.exe` with `windeployqt`. If Qt is
absent, the build still succeeds without the GUI and prints a warning.

Toolchain: MSVC 19.51 (VS 18), CMake 4.5, Ninja, vendored SQLite, TDLib 1.8.71.

## Tests

`nyxo.exe test`: **96 tests in 11 suites, all passing.**

## Live Telegram round-trip — verified

The project signed in to a real account and moved real bytes:

- `PUT OK: /verify4.bin`, `bytes=300000`,
  `sha256=261b5cda8d57c4b99b8727706b2771ddff406bedad9f5fbb8528ec87ded1d130`
- `GET OK` by a **separate process**, same SHA-256 as the source file.
- `stat`, `ls` and `rm` exercised too; `rm` issued a real
  `messages.deleteMessages` with `revoke=true`.

This live run found and fixed three bugs that the in-memory test double could
not reveal: sending to the user id instead of the resolved Saved Messages chat
id (`Chat not found`), TDLib databases disabled so file ids died with the
process (`400 File not found`), and the removed `readFile` request (`readFilePart`
returns a `data` object). It also showed that a local TDLib `file.id` is
per-session, so the durable `file.remote.id` is what gets persisted now.

Coverage: auth state machine, chunk/segment math, SHA-256, AES-256-GCM and
DPAPI keystore, SQLite metadata (reopen, integrity, accounting), and the storage
engine against an in-memory `TelegramBackend` double (seal/upload/read/delete,
failure states, restart recovery).

## GUI — verified by running it

The GUI was previously described as "complete but not buildable". That was
wrong: the window sources referenced an engine API that does not exist and had
never been compiled. They were replaced with a real implementation.

`src/gui/application_controller.*` is the single boundary to the backend. It
owns the master key, metadata store, TDLib client and storage engine exactly as
`nyxo_ctl` does, and exposes immutable snapshots to the UI. The GUI talks to
nothing else.

Verified behaviours:

- Launches and renders the Dashboard with live values (69 tests unaffected).
- Reports **Telegram · Not signed in** when the network is up but no account is
  authorized; it never labels a ready socket as a connected account.
- Signs in with the real auth flow, one field at a time (phone, code, 2FA).
- Renders stored files and in-progress transfers from real SQLite state. A seed
  node appeared as `report.pdf / Upload / Synced / 1.00 MiB` and disappeared
  when removed.
- Mounts the same real WinFsp volume the CLI does; `Mount drive` stays disabled
  without a signed-in account or without the driver, and says which is missing.

## Honest blockers and gaps

1. **The drive is real and verified.** `nyxo.exe ctl mount N:` mounts a genuine
   WinFsp volume. Windows reports `NYXO STORAGE` / file system `NYXO` with
   `TotalSize = 1'000'000'000'000'000` (1 PB) and an honest `FreeSize`;
   `dir N:\` lists entries, `copy` writes, `type` reads, files survive
   unmount/remount, and a 4096-byte copy read back byte-identically
   (`sha256=ff8aa168…`).
2. **Not implemented**: browsing the drive from inside the GUI, bandwidth
   throttling (the engine has none), pause/resume of a single transfer,
   installer, code signing, SSD cache tier, deduplication, prefetch, and
   modifying an already-synced file.
3. **1 PB is a configured quota**, reported as `TotalSize`; it is not physical
   capacity and not achievable Telegram storage. `FreeSize` is genuinely
   computed (quota minus real top-level bytes).

The product flow the design targets — install, open, connect Telegram, use a
drive — now works end to end on this machine.
