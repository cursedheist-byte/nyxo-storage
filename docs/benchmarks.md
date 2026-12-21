# NYXO STORAGE — Local Benchmarks (Phase 2 snapshot)

Measured on 2026-12-19 with `E:\NYXO-build\nyxo.exe bench` (MSVC 14.51, Release,
C++23) on the development host:

- Intel Core i7-3770 @ 3.40 GHz (4 cores / 8 threads, no AVX2, no SHA-NI)
- 16 GB RAM, Windows 10 Pro 22H2
- Build and data directories on `E:\` (C: left untouched)

Reproduce:

```bat
scripts\build.bat
set NYXO_BENCH_DIR=E:\NYXO-bench
E:\NYXO-build\nyxo.exe bench
```

## Results

| Benchmark | Result | What it measures |
|---|---|---|
| SHA-256 streaming (Windows CNG / BCrypt) | **221.4 MiB/s** | Real hash throughput, 256 MiB in 1.156 s |
| AES-256-GCM seal (Windows CNG / BCrypt) | **840.8 MiB/s** | Real authenticated encryption throughput, 256 MiB in 0.304 s |
| `planFetch` 64 KiB random reads on an 8 GiB file | **8,261 k plans/s** | Pure block math; 200,000 plans in 0.024 s, avg 1.01 spans |
| `segmentCount` | 12 GiB → **7** objects; 1 PB → **501,934** objects (1900 MiB each) | Computed, never materialised |
| SQLite insert, single transaction | **35,470 files/s** | 5,000 nodes in 0.141 s (WAL, `synchronous=FULL`), commit 0.047 s |
| SQLite node lookup by name (case-insensitive) | **41,893 lookups/s** | 20,000 lookups |
| SQLite directory listing | **5.3 ms** | 50 listings of a 5,000-entry directory |
| SQLite durable single-row update | **27.1 ms/commit** | Autocommit, `synchronous=FULL` — this is the fsync cost |
| Engine write (staging, 4 MiB calls) | **129.9 MiB/s** | 256 MiB appended to the staging file |
| Engine seal (SHA-256 blocks + AES-256-GCM + split into 4 segments) | **53.5 MiB/s** | 256 MiB plaintext in 4.783 s |
| Engine upload confirmation | **129.9 MiB/s** | In-memory fake backend, 4 segments, 1.971 s |
| Engine read, cold (AES-GCM decrypt + hash verified per 4 MiB block) | **145.8 MiB/s** | 256 MiB read through 64 verified blocks, cache misses |
| Engine read, RAM-cache resident | **5,780.7 MiB/s** | 8 passes × 64 MiB, 512 cache hits, 0.089 s |
| Engine small files (4 KiB each) | **6.0 files/s** (≈168 ms each) | create + write + seal + encrypt + upload confirm + verified read |

Raw run:

```text
NYXO STORAGE benchmark suite (Release build, real nyxo_core)
Note: engine rates use an in-memory fake Telegram backend and real
      AES-256-GCM encryption; they are not Telegram network throughput.

SHA-256 streaming (BCrypt)                221.4 MiB/s  (256 MiB in 1.156 s, digest 13bb919bc5e8)
AES-256-GCM seal (BCrypt)                 840.8 MiB/s  (256 MiB in 0.304 s, AES-256-GCM)
planFetch 64 KiB random on 8 GiB           8261 kops/s (200000 plans, 0.024 s, avg 1.01 spans)
segmentCount                           12 GiB -> 7 objects; 1 PB -> 501934 objects (1900 MiB each)
SQLite insert (single transaction)        35470 ops/s (5000 files; 0.141 s total, commit 0.047 s, WAL+FULL)
SQLite node lookup by name                41893 ops/s (20000 case-insensitive name lookups)
SQLite directory listing                    5.3 ms per listing (5000 entries each)
SQLite durable single-row update           27.1 ms per commit (autocommit, synchronous=FULL)
Engine write (staging, 4 MiB calls)       129.9 MiB/s (256 MiB staged in 1.970 s)
Engine seal (hash + encrypt)               53.5 MiB/s (SHA-256 + AES-GCM, 4 segments, 4.783 s)
Engine upload confirm                     129.9 MiB/s (in-memory fake backend, synced, 1.971 s)
Engine read cold (hash verified)          145.8 MiB/s (256 MiB verified, cache misses, 1.756 s)
Engine read RAM-cache resident           5780.7 MiB/s (8 x 64 MiB cache hits, +512 hits, 0.089 s)
Engine small files (4 KiB)                  6.0 files/s (167.78 ms each: create+write+seal+upload+read, fake backend)
```

## Honest interpretation

- **These are local-engine numbers, not Telegram throughput.** The engine benchmarks use an
  in-memory fake `TelegramBackend`: no network, no Telegram servers, no rate limits. Telegram
  upload/download speed depends on the account, region and Telegram's servers and has **not**
  been measured yet (blocked on the owner's phone/code login).
- **Encryption is real, not simulated.** Every engine write, seal, upload and read in these
  benchmarks runs the same Windows CNG AES-256-GCM path as production. Each 4 MiB block gains
  a 32-byte envelope (4-byte magic, 12-byte nonce, 16-byte GCM tag), so the uploaded object is
  `plaintext + 32 × block count` bytes.
- **Reads are decrypted and hash-verified.** The 145.8 MiB/s cold read runs AES-256-GCM
  decryption plus SHA-256 over every block that enters the cache; unverified or unauthenticated
  bytes are never served. Cached reads skip both and measure pure RAM/copy cost.
- **Seal speed is bound by SHA-256 and AES-GCM on this CPU** (no SHA-NI, no AES-NI on the
  i7-3770): hashing the file once per block for chunk records, per segment for the segment
  digest, once for the whole-file digest, plus one AES-GCM pass. AES-GCM alone is ~841 MiB/s;
  combined with hashing the measured seal rate is 53.5 MiB/s. This is honest CPU work and a
  future optimization target (single-pass multi-level hashing, BLAKE3 with SIMD).
- **Small-file latency is dominated by SQLite `synchronous=FULL` commits** (~27 ms each). The
  engine performs several durable commits per small file (create, write, seal metadata,
  segment confirmation). Batching/group commit is a known optimization for Phase 5; the
  current behaviour favours crash safety.
- **The 1 PB figure is virtual.** Uploading 501,934 × 1900 MiB would exceed Telegram's real
  limits for any account; `segmentCount` only shows the layout math is computed, not
  materialised.
- No real Telegram upload/download benchmark has been run yet; that requires the owner to
  authorize once with `scripts\login.bat`.
