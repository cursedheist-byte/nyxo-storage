# NYXO STORAGE — Technical Risks and Limitations

## 0. Implementation status and current limitations (build 0.1.0, 2026-12-19)

This section describes what the code actually does today; sections 1–12 below
are the forward-looking risk register from Phase 0.

Implemented and verified locally (69 tests, real TDLib network probe):

- TDLib 1.8.71 backend (runtime `tdjson.dll`), auth state machine, login tool
  (`nyxo_login --probe` reaches Telegram and reports `wait_phone_number`).
- AES-256-GCM encryption of every sealed segment block, DPAPI-protected master
  key, passphrase recovery file, and TDLib session-database encryption derived
  from the master key.
- SQLite metadata store, bounded staging + segment upload pipeline,
  confirmation-before-`Synced`, verified reads with per-block SHA-256, bounded
  LRU RAM cache, restart recovery, removal with surfaced warnings.
- These engine paths are tested against an **in-memory fake backend**, not
  against Telegram servers.

Known limitations in this build — do not treat the product as complete:

1. **No real-account round-trip yet.** Real upload/download/read/delete is
   implemented in `TdlibClient` but has not been executed; it needs the owner's
   phone number and login code (`scripts\login.bat`). Telegram throughput is
   unmeasured, and TDLib edge behaviour (prefix `downloadFile` semantics on a
   partially downloaded file, 2 GiB upload cap per account tier, 429 handling)
   is unverified in practice.
2. **Encryption coverage is partial, not total.** Sealed segment blocks
   uploaded to Telegram are AES-256-GCM encrypted with a fresh nonce and
   AAD-bound metadata, the master key is DPAPI-protected, and TDLib's session
   database is encrypted with a derived passphrase. **Not encrypted:** the local
   metadata SQLite database (file names, sizes, hashes, Telegram file/message
   ids), the pre-`seal()` staging `.part` file (plaintext until sealed), TDLib's
   log, and plaintext blocks held in RAM/cache. Losing the DPAPI key file
   without a recovery file + passphrase makes encrypted data unreadable; DPAPI
   also ties the key to this Windows user/machine, so migration needs the
   recovery file. Treat `E:\NYXO-data` as sensitive metadata even though stored
   content is encrypted.
3. **Drive mount works, with limits.** `nyxo.exe ctl mount N:` mounts a real
   WinFsp volume (`NYXO STORAGE`, 1 PB reported quota, honest free space) and
   `dir`/`copy`/`type`/remount all work. Writes are staged, sealed when the last
   handle closes, and queued for upload; a read of a synced file is served from
   Telegram and verifies its SHA-256. WinFsp can post `Close` more than once for
   the same file context, so file contexts are owned by the file system and a
   repeat close is a no-op; without that, a stale pointer was freed twice and
   the process aborted with a heap-corruption fail-fast (`0xC0000374`) on the
   first read of a synced file. There is no copy-on-write for an already synced
   file, so modifying one after `seal()` is still rejected.
4. **No in-place modification of synced files.** Writing/truncating after
   `seal()` is rejected; copy-on-write re-upload is future work.
5. **Pending data is unbounded on local disk.** Staging grows with the size of
   unsealed files and upload segments (one segment file up to 1900 MiB per
   in-flight segment, plus the pending part file); no free-space quota guard yet.
6. **Removal is not crash-atomic with remote deletion.** Metadata is deleted
   locally; if Telegram refuses the delete, or the process dies mid-removal,
   remote messages may remain orphaned in Saved Messages. Warnings are returned
   to the caller.
7. **Small-file latency is fsync-bound** (~166 ms end-to-end per 4 KiB file on
   this host; SQLite `synchronous=FULL` commits dominate). Correctness was
   chosen over batching; group commit is a Phase 5 optimization.
8. **Performance is measured only locally** and only for the fake-backend
   engine (see `docs/benchmarks.md`). No claim is made about N: drive speed.
9. **Rate limits.** A 429 is now waited out for exactly the `retry_after`
   Telegram states, on a separate retry budget, and a wait beyond
   `maxServerRetryAfter` (300 s) fails the segment instead of stalling a worker.
   Remaining limits: the wait is not yet surfaced as a countdown in the GUI, a
   rate-limited *read* fails rather than waiting (a synchronous reader must not
   block a program for minutes), and the behaviour is pinned by unit tests, not
   by a deliberate real flood on the owner's account. The asynchronous flood
   path (TDLib reports the wait as an unsolicited error after the send was
   accepted) is exercised only against the live account, not by tests.
10. **Concurrency limits.** Uploads default to 2 workers; tests cover
    concurrent uploads but not concurrent handles, locks or oplocks (no
    filesystem yet). `remove()` racing an active upload of the same node is not
    guarded; the UI/service must not issue it until that is addressed.
11. **QR login** request is sent to TDLib and the link is exposed, but no UI
    or round-trip test exists for it.
12. **Later phases remain unimplemented**: compatibility matrix, profiling and
    tuning, stress/recovery drills with fault injection, installer and signing.
    The WinFsp adapter and the Qt 6 GUI are now implemented.

## 1. Telegram platform limits (highest risk)

- **Upload size caps** depend on the account type, server side and current policy. The design chunks files (default 8 MiB) so the cap rarely matters, but it must be read from TDLib at runtime, never assumed.
- **Range downloads**: TDLib's `downloadFile` supports offset/limit, but the exact behaviour for partially downloaded files varies by version. The read path must detect and report when only full-file download is possible; it must not pretend streaming works.
- **Rate limits (429)** are per account and method. Concurrency defaults must be conservative and configurable; flooding the account is a real ban risk.
- **No durability guarantee**: Telegram can remove content (inactive account, ToS, channel deletion). The app must not promise archival durability and should offer an export/backup path.
- **Account dependence**: storage is tied to one account. Migration needs the recovery-key mechanism.

Mitigation: chunking, honest states, configurable concurrency, retry-after handling, integrity hashes, and a recovery/export path.

## 2. WinFsp filesystem semantics

- Windows expects precise share modes, byte-range locks, oplocks, reparse points, security descriptors, timestamps and `ERROR_*` codes. A partial implementation causes application bugs that look like application bugs, not filesystem bugs.
- Memory-mapped files and executables perform many small random reads and may require sections to stay stable.
- Antivirus scanners open and read files immediately after writes; the FS must support concurrent handles and correct sharing.

Mitigation: implement a coherent operation set (not a demo subset), a handle table, rigorous error mapping, and test with real applications.

## 3. Performance vs. correctness

- The network is the bottleneck. Aggressive caching can hide this in benchmarks and mislead users. Benchmarks must separate cache from remote.
- Coalescing and prefetch can waste bandwidth on random access. Adaptive policy is required and must be measured.
- Writer backpressure must never deadlock the WinFsp dispatcher.

Mitigation: bounded queues, timeouts, cancellation, and a benchmark suite that reports both layers.

## 4. Disk-space independence

- Truly random writes across a huge file can force staging of many chunks simultaneously if the cache is smaller than the working set. The system must block/deny honestly rather than fill the disk.
- Full-file remote downloads (when range is unsupported) can exceed free space. The app must explain the limitation instead of silently consuming the disk.

Mitigation: hard cache quotas, free-space guards, pinning, and explicit errors.

## 5. Concurrency and crash safety

- A crash between "chunk uploaded" and "metadata committed" can orphan remote data; a crash after "metadata committed" but before confirmation must not lose data.
- SQLite WAL + a journal table + staging scan cover this. It needs fault-injection tests.
- **Resolved for the "user disconnected" case.** Upload failure never deletes
  staged bytes. A segment that exhausts its retries is marked `Failed` and keeps
  its staging file; `recover()` re-queues `Failed` segments whose staging file
  still exists, and `StorageEngine::retryFailed()` does the same on demand.
  Verified by killing the process mid-upload: on restart the staging file was
  still present, the upload completed, and the downloaded bytes matched the
  original hash. The remaining gap is an interrupted *download* into the cache,
  which is re-fetched rather than resumed.
- **Fixed: `waitForSync` could report "failed" for an upload that was about to
  succeed.** The predicate treated a `Failed` node as final as soon as the
  retry queue no longer held its job. A worker pops the job before it sets the
  node to `Uploading`, so the queue could be empty while the retry was in
  progress, and an immediate `waitForSync` after `retryFailed()` returned
  `false`. It now also requires that no worker holds a job for that node, which
  removes the intermittent test failure in
  `Engine.RetryFailedRequeuesStagedSegments`,
  `Engine.FailedUploadIsRetriedAfterRestartWithoutDataLoss` and
  `Engine.AbsurdRateLimitFailsWithoutBlockingTheWorker` (observed roughly once
  per 3 full runs before the fix, 10 clean runs after).
- **Resolved: a Write no longer changes the file size.** `SWrite` used to call
  `setEndOfFile(offset + length)` after every write while `engine.write()`
  already maintained `size = max(size, offset + length)`. Windows dispatches
  writes concurrently and out of order, so a low-offset write arriving after a
  high-offset one shrank the file back and discarded the tail. Every file above
  64 KiB written through the drive came back truncated (a plain
  `cat big > N:\out` stopped at 65536 or 131072 bytes and then failed with
  `Permission denied`). Only an explicit `SetFileSize` may change a size now;
  measured 1 B – 12 MiB writes all round-trip byte-identical.
- **Resolved: overwriting an uploaded file works.** Windows uses
  `FILE_OVERWRITE` for "copy over an existing file", which called
  `setEndOfFile`, which refuses an already-`Synced` node - so a second write to
  any uploaded path returned `STATUS_ACCESS_DENIED` and stopped at 128 KiB.
  `StorageEngine::truncateForOverwrite()` now discards the old segment records
  and remote objects, puts the node back into `LocalPending`, and lets the
  replacement stage and upload normally. Regression test added.
- **Resolved: parallel copies of several files no longer collide.** Closing a
  file freed its `NodeContext`, so a late Write that was already in flight could
  land on a newly created context at the same address (pointer ABA) and fail
  with "file does not exist" or write to the wrong file. Contexts are now
  retired for the lifetime of the mount instead of being freed.

## 6. TDLib build and size

- TDLib is a large C++ project; a full MSVC build on this 4-core CPU is slow. It also pulls OpenSSL/zlib.
- Mitigation: build once on E:, cache artifacts, and keep the backend behind an interface so the core is testable without it.

## 7. Qt and GUI

- Qt 6 is ~2 GB and requires a matching MSVC toolchain. The GUI is Phase 6 and can be deferred without blocking the engine.
- Fallback: a minimal Win32 settings UI would be inferior to the Qt requirement; the plan is to install Qt, not to substitute it.

## 8. Cryptography

- Custom crypto is a risk. The implementation uses Windows CNG (`bcrypt`) for
  AES-256-GCM, SHA-256 and PBKDF2-HMAC-SHA256; no primitives are invented. The
  envelope format, AAD binding and recovery-file layout are covered by
  known-answer, tamper and wrong-key tests.
- Key recovery must be usable; a lost DPAPI key means unreadable data. The
  passphrase-wrapped recovery file is mandatory for any data the user cares
  about, and it must be stored separately from the key file.
- DPAPI ties the master key to the user/machine; account migration needs the
  recovery blob. Metadata (names, sizes) remains unencrypted locally.

## 9. Executables

- Running arbitrary executables from a network-backed FS can fail for copy-protection, anti-cheat, installers, or apps requiring local locking semantics.
- Some apps stage themselves; others refuse non-fixed drives. Compatibility is tested and documented, not guaranteed.
- Staging modes must be explicit and visible, never silent.
- **Verified on this host:** a program copied to the drive runs from it
  (`N:\...
yxo.exe --version` prints `NYXO STORAGE 0.1.0`;
  `whoami.exe` ran from `N:`), and Windows Installer opened a 112 MB `.msi` on
  the drive and read its `ProductName`/`Subject` summary information, so the
  drive works as an install source. An executable still needs its DLLs beside it
  or on `PATH`, exactly like any other location - that is Windows loader
  behaviour, not a filesystem limitation. Anti-cheat and DRM that demand a
  physical fixed disk remain untested and are not claimed.

## 10. Virtual capacity honesty

- 1 PB is a namespace target. Showing it as a green "free space" bar without a remote-usage figure would be misleading. The UI must always show virtual capacity, remote used, cache used and pending bytes separately.
- **The reported free space is real, not a constant.** `computeSpace()` walks the
  whole tree to sum used bytes. It previously summed only the root's direct
  children, and because a directory reports size 0, every file inside a folder
  was invisible and free space never decreased. Fixed and pinned by
  `VolumeSpace.NestedFilesCountTowardUsage`.
- Verified on the mounted volume: a nested 5 MiB write reduced `FreeSpace` by
  exactly `5242880` bytes, and the same file downloaded back through Telegram
  matched the original SHA-256.
- 1 PB decimal is 931,322.57 GiB, which Windows reports as roughly 909 TiB. That
  is the correct decimal/binary conversion, not a display or capacity defect.

## 11. Environment-specific risks on this host

- C: has only 3.1 GB free → all builds on E:; never write large temp files to C:.
- No elevation. The WinFsp runtime driver is already installed and running
  (`WinFsp.Launcher` + `WinFsp+2026…` driver services), so mounting N: from a
  normal user session works; only a fresh driver *install* would need UAC.
- Windows 10 22H2 only → Windows 11 compatibility is untested here.
- No Telegram credentials → live integration tests are blocked until the user supplies them.
- 8 logical cores, no AVX2 → TDLib and BLAKE3 builds will be slower; benchmark expectations must be modest.

## 12. What this project will NOT claim

- That 1 PB of Telegram storage is guaranteed.
- That every executable works from N:.
- That Telegram is an archival backup.
- That cache speed equals cloud speed.
- That a feature is complete because a mock test passed.
