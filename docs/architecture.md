# NYXO STORAGE — Architecture

> **Status note.** This is the Phase 0 design document. Only the subset listed
> in `README.md` and `docs/module-implementation-plan.md` is implemented; the
> README is authoritative where details differ (for example, the implemented
> engine uses 4 MiB AES-256-GCM blocks grouped into 1900 MiB segments, hashed
> with SHA-256 via Windows CNG). Phase 0 documents and skeleton are done; the
> engine, metadata store, TDLib backend and keystore are implemented; WinFsp,
> Qt GUI, SSD cache, transfer journal and installer are not.

## 1. Goals and non-goals

**Goals**

- A real Windows drive `N:` backed by Telegram, usable from Explorer, cmd, PowerShell and ordinary applications.
- Bounded local disk and RAM use, independent of file size: a 12 GB file must not require 12 GB of local disk.
- Streaming, range-based reads and chunked, resumable writes.
- Verified integrity and honest synchronization states.
- A clean, modular C++23 codebase with tests and benchmarks.

**Non-goals / explicit limits**

- The 1 PB figure is a **virtual namespace capacity**, not guaranteed Telegram storage. Real capacity is whatever the account and Telegram API allow; the app reports synchronized remote usage separately.
- Telegram is not a durability guarantee. The app never claims a file is safely stored before remote confirmation, and never deletes the last recoverable local copy of pending data.
- Universal executable compatibility is not claimed. It is tested and reported, not assumed.

## 2. Process model

```
+---------------------------+        named pipe (JSON-RPC)        +-----------------------------+
|        nyxo-gui           | <---------------------------------> |        nyxo-service         |
|  Qt 6 Widgets dashboard   |                                   |  WinFsp FS host + engine    |
+---------------------------+                                   |  TDLib client + SQLite      |
                                                                |  cache + transfer scheduler |
                                                                +-----------------------------+
                                                                            |
                                                              winfsp-x64.dll / winfsp-x64.sys (kernel)
                                                                            |
                                                                          N:\
```

- **nyxo-service** hosts the WinFsp user-mode filesystem, the storage engine, the metadata database, the caches and the TDLib client. It must keep N: mounted even when the GUI is closed.
- **nyxo-gui** is a thin Qt client. It never touches the database or the Telegram session directly; all state changes go through the service API. A GUI crash cannot corrupt the drive.
- IPC is a local named pipe with a per-user ACL. Messages are versioned, length-prefixed and validated.

For development and tests, the engine and filesystem adapter are also usable as a library (`nyxo_core`) in a single process, which is how unit and integration tests run them.

## 3. Module map

```
src/
  core/        errors, Result<T>, config, logging, thread pool, buffer pool, byte utilities
  metadata/    SQLite schema, migrations, DAO layer, consistency checker, recovery journal
  cache/       RAM block cache (LRU + pinning), SSD cache (bounded, content-addressed)
  storage/     chunk manager, chunk store, integrity verification, encryption
  transfer/    transfer queue, scheduler, backpressure, retry, resume, progress
  telegram/    TelegramBackend interface, TDLib implementation, auth/session, rate limits
  filesystem/  WinFsp adapter, path resolver, handle table, share/lock semantics, attributes
  security/    DPAPI key store, AES-256-GCM, recovery key wrapping
  performance/ metrics, latency histograms, benchmark harness
  gui/         Qt 6 application (Phase 6)
```

Dependency direction is one-way: `filesystem → storage/transfer → metadata/cache → core`. The Telegram backend is consumed through an interface, so the storage engine never includes TDLib headers.

## 4. Data model

### 4.1 Logical files

A logical file is what the user sees on N:. It is a row in `files` with size, attributes, timestamps, parent directory, state and a content key reference.

### 4.2 Chunks

A logical file is split into fixed-size chunks (default 8 MiB, configurable, benchmark-tuned). Each chunk is:

- hashed (BLAKE3, with SHA-256 available),
- encrypted independently (AES-256-GCM, unique nonce per chunk),
- stored as one Telegram document in a dedicated private storage chat/channel,
- indexed by `chunks(logical_file_id, chunk_index, size, plain_hash, remote_file_id, remote_unique_id, state, ...)`.

This makes uploads write-once (Telegram files are immutable), resumable per chunk, deduplicable by content hash, and verifiable independently.

### 4.3 Metadata schema (SQLite, WAL)

```
files(id, parent_id, name, is_dir, size, attributes, created_ns, modified_ns,
      state, content_key_ref, remote_total, error_code, updated_ns)
chunks(id, file_id, chunk_index, plain_size, plain_hash, remote_file_id,
       remote_unique_id, remote_size, state, uploaded_ns, verified_ns)
transfers(id, file_id, direction, state, bytes_done, bytes_total, attempts, last_error, updated_ns)
cache_entries(key, kind, size, last_access_ns, pinned)
journal(id, op, file_id, payload, state, created_ns)   -- crash recovery intents
meta(key, value)                                       -- schema version, settings
```

- `PRAGMA journal_mode=WAL; synchronous=FULL; foreign_keys=ON; busy_timeout=...`
- Migrations are versioned and transactional.
- A consistency checker verifies chunk coverage, orphan rows and hash mismatches.

## 5. Read path

1. WinFsp `ReadFile(handle, offset, length)` arrives on a dispatcher thread.
2. The handle table resolves the handle and takes a shared lock.
3. The request is aligned to chunk boundaries and looked up in the RAM cache → SSD cache → chunk store.
4. Misses are coalesced per chunk and queued to the transfer scheduler as range downloads (TDLib `downloadFile` with offset/limit where supported; otherwise a full-file download is reported honestly).
5. An adaptive read-ahead window grows on sequential access and shrinks on random access.
6. Verified chunks are decrypted, inserted into the cache (pinned while in use), and copied to the caller's buffer.
7. Requests for the same chunk wait on one in-flight download (no duplicate network work).

The filesystem thread never blocks directly on the network; it waits on a per-request condition with a timeout so WinFsp can cancel.

## 6. Write path

1. `WriteFile` data is copied into a pooled buffer and appended to the file's write pipeline.
2. The pipeline aggregates into chunks. Each full chunk is hashed, encrypted and written to the SSD staging area (bounded, pin-protected).
3. The metadata row and a journal intent are committed in one SQLite transaction.
4. A bounded upload queue sends chunks through TDLib with backpressure: when the queue is full, writers block (WinFsp sees a slow disk), never OOM.
5. On remote confirmation, `remote_file_id` is stored and the chunk becomes `Synced`; the staging copy may then be evicted.
6. `FlushFileBuffers` waits for the pending chunks of that handle to be confirmed (or returns an honest pending state on timeout).
7. On crash, the journal plus staging files allow resume; a chunk is never deleted while it is the last recoverable copy.

## 7. Concurrency

- WinFsp dispatches on its own threads; the engine uses a bounded worker pool (default `min(8, hardware_concurrency)`), never one thread per request.
- Bounded MPMC queues provide backpressure at every stage.
- A per-file `shared_mutex` plus a handle table implements Windows share modes and byte-range locks.
- TDLib owns its internal threads; the app only submits requests and consumes updates through a single serialized update dispatcher.
- Telegram transfer concurrency is configurable and conservative by default; it is tuned by benchmark, not maximized blindly.

## 8. Caching

| Level | Contents | Policy | Default |
|---|---|---|---|
| RAM block cache | Hot plaintext/verified blocks, metadata | LRU with pin counts, weight-based eviction | 256 MB |
| SSD cache | Recent remote chunks, staging for pending uploads, executable hot blocks | Segmented LRU; pinned staging; hard quota | 2 GB |

- Both are hard-bounded. Eviction never removes pinned or unsynchronized data.
- Cache location is configurable and defaults to a folder that is not allowed to fill C:. A free-space guard (default 2 GB reserve) stops allocation.
- Executable-aware prioritization: blocks of `.exe`, `.dll` and their resources get a higher admission weight and survive across launches.

## 9. Telegram backend

- TDLib C++ API, authenticated with the user's own account (QR or phone). `api_id`/`api_hash` are supplied at build/runtime and never committed.
- Session stored with TDLib's encrypted database option; encryption key protected by DPAPI.
- Remote storage uses a private chat/channel; each chunk is a document message with a caption/metadata envelope (chunk index, hash, file id).
- Rate limits: TDLib error 429 is handled with the server-provided retry-after; exponential backoff with jitter for transient errors.
- `TelegramBackend` interface: `upload_chunk`, `download_range`, `delete_message`, `get_file_info`, `auth_state`, `subscribe`.
- Only documented TDLib methods are used. No scraping, no MTProto hand-rolling.

## 10. Security

- **Implemented:** AES-256-GCM per 4 MiB sealed block, unique random 96-bit nonce per block.
  AAD binds `"NYXO-BLK1"`, node id, segment index, block index, plaintext file offset and
  block length. On-disk envelope: `"NXB1"` magic ‖ nonce(12) ‖ ciphertext ‖ tag(16), 32 bytes
  of overhead per block. Every block is verified with SHA-256 after decryption before it is
  served. Failed authentication is reported as an integrity failure.
- A single 32-byte master key protects all sealed blocks (the per-file content-key wrapping
  described in the original design is future work). The master key is stored in a DPAPI
  (current-user) protected key file; it is never printed and is wiped after use.
- Recovery file: PBKDF2-HMAC-SHA256 (300,000 iterations, random 16-byte salt, header as AAD)
  derives a key that AES-256-GCM wraps the master key; output is a self-contained
  `NYXOREC1` file. The CLI supports `recovery-create` and `recovery-restore`.
- TDLib session database: encrypted via `database_encryption_key`, a SHA-256-derived
  passphrase from the master key with its own domain prefix.
- **Not encrypted:** metadata SQLite database, pre-`seal()` staging `.part` files, TDLib log,
  plaintext blocks in RAM/cache.
- No secrets in logs. TDLib logs are filtered.
- Cache and staging files use per-user ACLs; filenames are hashes, not user names.
- All remote metadata is treated as untrusted input (validated lengths, indexes, hashes).

## 11. Virtual capacity and accounting

- `virtual_capacity` is a display/namespace limit from settings (default 1 PB, max 1 PiB).
- `remote_used` is the sum of confirmed remote chunk sizes (actual).
- `local_cache_used`, `pending_bytes`, `active_transfers` are shown separately.
- The dashboard never conflates virtual capacity with guaranteed storage.

## 12. Failure model

| Failure | Behaviour |
|---|---|
| Telegram disconnected | Metadata and cached files remain readable; writes queue locally (bounded) and are marked pending; uploads report failure, never success. |
| Rate limited | Transfer pauses with retry-after, UI shows the wait. |
| Corrupted chunk | Hash mismatch → chunk marked failed, re-downloaded from remote if possible, otherwise reported. |
| Metadata DB corrupt | Startup runs `PRAGMA integrity_check`, quarantines the DB, and rebuilds the index from the remote storage chat where possible. |
| Process crash | Journal replay + staging scan; unsynced chunks are preserved. |
| Disk full on C: | Staging refuses new allocations, writes block/return ERROR_DISK_FULL; the drive does not pretend to have space. |

## 13. Performance targets (to be measured, not assumed)

- Cached sequential read: ≥ 1 GB/s (memory-bound).
- Cached random 4 KiB read: < 100 µs.
- Remote throughput: bounded by Telegram; reported honestly per region/account.
- Idle CPU < 1%; RSS bounded by cache + queue limits.
- Thousands of small files: directory enumeration < 100 ms for 10k entries (cached).

All numbers are produced by the benchmark suite; none are hardcoded in the UI.
