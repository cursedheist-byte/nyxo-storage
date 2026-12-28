// NYXO STORAGE benchmarks.
//
// Everything here measures the real code in nyxo_core on this machine. The
// storage-engine numbers use an in-memory fake Telegram backend (no network),
// so they describe local engine/cache/metadata cost, NOT Telegram throughput.
// Telegram network throughput requires an authorized account and is not
// measured by this executable.

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include "nyxo/env.h"
#include "nyxo/metadata/store.h"
#include "nyxo/security/hash.h"
#include "nyxo/storage/chunker.h"
#include "nyxo/storage/engine.h"
#include "nyxo/telegram/backend.h"

using namespace nyxo;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::uint64_t MiB = 1024 * 1024;
constexpr std::uint64_t GiB = 1024 * MiB;

double secondsSince(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

void removeDatabase(const std::filesystem::path& dbPath) {
    std::error_code ec;
    std::filesystem::remove(dbPath, ec);
    std::filesystem::remove(std::filesystem::path(dbPath.string() + "-wal"), ec);
    std::filesystem::remove(std::filesystem::path(dbPath.string() + "-shm"), ec);
}

void fillRandom(char* data, std::size_t size, std::uint64_t seed) {
    std::uint64_t s = seed | 1;
    std::size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        std::memcpy(data + i, &s, 8);
    }
    for (; i < size; ++i) data[i] = static_cast<char>(s >> ((i & 7) * 8));
}

// In-memory Telegram double for engine benchmarks.
class MemoryBackend final : public telegram::TelegramBackend {
public:
    mutable std::mutex mu;
    std::map<std::string, std::vector<char>> remote;
    std::map<std::string, std::int64_t> prefix;
    std::int64_t nextId = 1;

    bool start(const telegram::BackendConfig&, std::string*) override { return true; }
    void stop() override {}
    telegram::AuthState authState() const override { return telegram::AuthState::Ready; }
    telegram::BackendStatus status() const override {
        return {telegram::ConnectionState::Ready, telegram::BackendError::None, {}};
    }
    telegram::AccountInfo account() const override { return {}; }
    std::string lastError() const override { return {}; }
    bool submitPhoneNumber(std::string_view) override { return false; }
    bool submitCode(std::string_view) override { return false; }
    bool submitPassword(std::string_view) override { return false; }
    bool registerUser(std::string_view, std::string_view) override { return false; }
    bool submitEmail(std::string_view) override { return false; }
    bool submitEmailCode(std::string_view) override { return false; }
    bool resendCode() override { return false; }
    void requestQrLogin() override {}
    std::string qrLink() const override { return {}; }
    void logOut() override {}

    telegram::UploadResult uploadFile(const std::string& localPath, int,
                                      const ProgressFn&, std::string_view = {}) override {
        telegram::UploadResult r;
        std::ifstream in(localPath, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
        const std::string id = std::to_string(nextId++);
        {
            std::lock_guard lock(mu);
            r.file.size = static_cast<std::int64_t>(bytes.size());
            remote[id] = std::move(bytes);
            prefix[id] = 0;
        }
        r.error = telegram::BackendError::None;
        r.file.id = id;
        r.chatId = 1;
        r.messageId = nextId;
        return r;
    }
    telegram::DownloadResult downloadRange(const std::string& fileId, std::int64_t offset,
                                           std::int64_t limit, int, const ProgressFn&) override {
        telegram::DownloadResult r;
        std::lock_guard lock(mu);
        auto it = remote.find(fileId);
        if (it == remote.end()) {
            r.error = telegram::BackendError::NotFound;
            return r;
        }
        const auto size = static_cast<std::int64_t>(it->second.size());
        prefix[fileId] = std::max(prefix[fileId], std::min<std::int64_t>(size, offset + limit));
        r.error = telegram::BackendError::None;
        r.file.id = fileId;
        r.file.size = size;
        r.file.downloadedPrefix = prefix[fileId];
        return r;
    }
    bool readFile(const std::string& fileId, std::int64_t offset, std::int64_t count,
                  std::string& out, std::string* error) override {
        std::lock_guard lock(mu);
        auto it = remote.find(fileId);
        if (it == remote.end()) {
            if (error) *error = "missing";
            return false;
        }
        const auto size = static_cast<std::int64_t>(it->second.size());
        const auto end = std::min<std::int64_t>({size, prefix[fileId], offset + count});
        if (offset >= end) {
            if (error) *error = "outside prefix";
            return false;
        }
        out.assign(it->second.begin() + offset, it->second.begin() + end);
        return true;
    }
    std::vector<telegram::SavedDocument> findSavedDocuments(std::string_view, int) override {
        return {};
    }
    telegram::RemoteFile fileInfo(const std::string&) override { return {}; }
    bool deleteRemote(std::int64_t, std::int64_t messageId, std::string*) override {
        std::lock_guard lock(mu);
        remote.erase(std::to_string(messageId));
        return true;
    }
};

void benchHash() {
    constexpr std::size_t kBlock = 4 * MiB;
    std::vector<char> buffer(kBlock);
    fillRandom(buffer.data(), buffer.size(), 0x1234);
    const int iterations = 64;  // 256 MiB
    security::Sha256 h;
    const auto start = Clock::now();
    for (int i = 0; i < iterations; ++i) {
        h.update(std::span<const std::byte>(reinterpret_cast<const std::byte*>(buffer.data()), kBlock));
    }
    const std::string digest = h.finishHex();
    const double sec = secondsSince(start);
    const double mib = static_cast<double>(kBlock) * iterations / MiB;
    std::printf("%-38s %8.1f MiB/s  (%d MiB in %.3f s, digest %s)\n", "SHA-256 streaming (BCrypt)",
                mib / sec, static_cast<int>(mib), sec, digest.substr(0, 12).c_str());

    // AES-256-GCM one-shot seal of the same 256 MiB, one nonce per 4 MiB block.
    const security::MasterKey key = security::MasterKey::generate();
    std::array<std::uint8_t, security::kGcmNonceSize> nonce{};
    std::string err;
    if (security::randomBytes(nonce, &err)) {
        std::vector<std::byte> sealed;
        bool ok = true;
        const auto encStart = Clock::now();
        for (int i = 0; i < iterations && ok; ++i) {
            nonce[0] = static_cast<std::uint8_t>(i);
            ok = security::aesGcmSeal(key, nonce, {},
                                      std::as_bytes(std::span(buffer.data(), buffer.size())),
                                      sealed, &err);
        }
        const double encSec = secondsSince(encStart);
        if (ok) {
            std::printf("%-38s %8.1f MiB/s  (%d MiB in %.3f s, AES-256-GCM)\n",
                        "AES-256-GCM seal (BCrypt)", mib / encSec, static_cast<int>(mib), encSec);
        }
    }
}

void benchChunker() {
    const std::uint64_t fileSize = 8 * GiB;
    const std::uint64_t blockSize = 4 * MiB;
    std::mt19937_64 rng(42);
    const int ops = 200000;
    std::uint64_t spans = 0;
    std::uint64_t bytes = 0;
    const auto start = Clock::now();
    for (int i = 0; i < ops; ++i) {
        const std::uint64_t off = (rng() % (fileSize / 4096)) * 4096;
        const auto spansOut = storage::planFetch(fileSize, blockSize, off, 65536);
        spans += spansOut.size();
        bytes += 65536;
    }
    const double sec = secondsSince(start);
    std::printf("%-38s %8.0f kops/s (%d plans, %.3f s, avg %.2f spans)\n",
                "planFetch 64 KiB random on 8 GiB", ops / 1000.0 / sec, ops, sec,
                static_cast<double>(spans) / ops);
    std::printf("%-38s 12 GiB -> %llu objects; 1 PB -> %llu objects (1900 MiB each)\n",
                "segmentCount", static_cast<unsigned long long>(storage::segmentCount(12ull * GiB, 1900 * MiB)),
                static_cast<unsigned long long>(storage::segmentCount(1000000000000000ull, 1900 * MiB)));
}

void benchMetadata(const std::filesystem::path& root) {
    const auto dbPath = root / "bench-meta.db";
    metadata::MetadataStore store;
    std::string err;
    if (!store.open(dbPath.string(), &err)) {
        std::printf("metadata benchmark skipped: %s\n", err.c_str());
        return;
    }
    constexpr int kFiles = 5000;
    metadata::Node dir;
    dir.parentId = metadata::kRootId;
    dir.name = "bench";
    dir.type = metadata::NodeType::Directory;
    dir.attributes = metadata::kAttrDirectory;
    const auto dirId = store.insertNode(dir, &err);
    if (dirId == 0) {
        std::printf("metadata benchmark skipped: %s\n", err.c_str());
        return;
    }

    auto t0 = Clock::now();
    if (!store.beginTransaction(&err)) {
        std::printf("metadata benchmark skipped: %s\n", err.c_str());
        return;
    }
    std::vector<std::int64_t> ids;
    ids.reserve(kFiles);
    for (int i = 0; i < kFiles; ++i) {
        metadata::Node n;
        n.parentId = dirId;
        n.name = "file-" + std::to_string(i) + ".dat";
        n.type = metadata::NodeType::File;
        n.size = 4096 + static_cast<std::uint64_t>(i) * 37;
        n.sync = metadata::SyncState::Synced;
        const auto id = store.insertNode(n, &err);
        if (id == 0) break;
        ids.push_back(id);
    }
    const double insertSecBeforeCommit = secondsSince(t0);
    if (!store.commitTransaction(&err)) {
        std::printf("metadata benchmark commit failed: %s\n", err.c_str());
        return;
    }
    const double commitSec = secondsSince(t0) - insertSecBeforeCommit;
    std::printf("%-38s %8.0f ops/s (%zu files; %.3f s total, commit %.3f s, WAL+FULL)\n",
                "SQLite insert (single transaction)", ids.size() / (insertSecBeforeCommit + commitSec),
                ids.size(), insertSecBeforeCommit + commitSec, commitSec);

    // Point lookups by name and by id.
    std::mt19937_64 rng(7);
    t0 = Clock::now();
    const int lookups = 20000;
    for (int i = 0; i < lookups; ++i) {
        const auto idx = static_cast<int>(rng() % ids.size());
        auto n = store.child(dirId, "FILE-" + std::to_string(idx) + ".DAT");
        if (!n) break;
    }
    double sec = secondsSince(t0);
    std::printf("%-38s %8.0f ops/s (%d case-insensitive name lookups)\n",
                "SQLite node lookup by name", lookups / sec, lookups);

    t0 = Clock::now();
    const int listings = 50;
    std::size_t entries = 0;
    for (int i = 0; i < listings; ++i) entries += store.children(dirId).size();
    sec = secondsSince(t0);
    std::printf("%-38s %8.1f ms per listing (%zu entries each)\n",
                "SQLite directory listing", sec * 1000.0 / listings, entries / listings);

    // Autocommit updates (one fsync each with synchronous=FULL).
    for (int i = 0; i < 300 && i < static_cast<int>(ids.size()); ++i) {
        auto n = store.node(ids[i]);
        if (!n) break;
        n->accessedAt += 1;
        store.updateNode(*n, &err);
    }
    t0 = Clock::now();
    const int updates = 300;
    for (int i = 0; i < updates; ++i) {
        auto n = store.node(ids[i]);
        n->size += 1;  // size/attributes/... only; updateNode writes the changed row
        store.updateNode(*n, &err);
    }
    sec = secondsSince(t0);
    std::printf("%-38s %8.1f ms per commit (autocommit, synchronous=FULL)\n",
                "SQLite durable single-row update", sec * 1000.0 / updates);

    store.close();
    removeDatabase(dbPath);
}

void benchEngine(const std::filesystem::path& root) {
    const auto dbPath = root / "bench-engine.db";
    const auto staging = root / "bench-staging";
    metadata::MetadataStore store;
    std::string err;
    if (!store.open(dbPath.string(), &err)) {
        std::printf("engine benchmark skipped: %s\n", err.c_str());
        return;
    }
    MemoryBackend backend;
    storage::StorageEngine engine(store, backend);
    storage::EngineConfig cfg;
    cfg.stagingDir = staging;
    cfg.key = security::MasterKey::generate();
    cfg.blockSize = 4 * MiB;
    cfg.segmentSize = 64 * MiB;  // small segments so a 256 MiB file crosses 4 of them
    cfg.uploadConcurrency = 2;
    cfg.ramCacheBytes = 128 * MiB;
    cfg.uploadRetries = 1;
    if (!engine.start(cfg, &err)) {
        std::printf("engine benchmark skipped: %s\n", err.c_str());
        return;
    }

    // ---- large file: 256 MiB ----
    constexpr std::uint64_t kLarge = 256 * MiB;
    std::vector<char> chunk(4 * MiB);
    fillRandom(chunk.data(), chunk.size(), 0xabcdef);
    const auto id = engine.createFile(metadata::kRootId, "large.bin", &err);
    auto t0 = Clock::now();
    for (std::uint64_t off = 0; off < kLarge; off += chunk.size()) {
        if (!engine.write(id, off,
                          std::span<const std::byte>(reinterpret_cast<const std::byte*>(chunk.data()),
                                                     chunk.size()),
                          &err)) {
            std::printf("engine write failed: %s\n", err.c_str());
            break;
        }
    }
    double writeSec = secondsSince(t0);
    std::printf("%-38s %8.1f MiB/s (%llu MiB staged in %.3f s)\n", "Engine write (staging, 4 MiB calls)",
                static_cast<double>(kLarge) / MiB / writeSec,
                static_cast<unsigned long long>(kLarge / MiB), writeSec);

    t0 = Clock::now();
    engine.seal(id, &err);
    const double sealSec = secondsSince(t0);
    std::printf("%-38s %8.1f MiB/s (SHA-256 + AES-GCM, 4 segments, %.3f s)\n",
                "Engine seal (hash + encrypt)", static_cast<double>(kLarge) / MiB / sealSec, sealSec);

    t0 = Clock::now();
    const bool synced = engine.waitForSync(id, std::chrono::seconds(120));
    const double syncSec = secondsSince(t0);
    std::printf("%-38s %8.1f MiB/s (in-memory fake backend, %s, %.3f s)\n",
                "Engine upload confirm", static_cast<double>(kLarge) / MiB / syncSec,
                synced ? "synced" : "NOT SYNCED", syncSec);

    // Cold read of the whole file through the block verification path (the
    // in-memory backend makes this CPU/hash+cache bound, not disk/network).
    std::vector<char> readBuf(1 * MiB);
    t0 = Clock::now();
    std::uint64_t got = 0;
    while (got < kLarge) {
        const auto r = engine.read(id, got, std::span<std::byte>(reinterpret_cast<std::byte*>(readBuf.data()),
                                                                 readBuf.size()));
        if (!r.ok) {
            std::printf("engine read failed at %llu: %s\n", static_cast<unsigned long long>(got), r.error.c_str());
            break;
        }
        if (r.bytesRead == 0) break;
        got += r.bytesRead;
    }
    double coldSec = secondsSince(t0);
    std::printf("%-38s %8.1f MiB/s (%llu MiB verified, cache misses, %.3f s)\n",
                "Engine read cold (hash verified)", static_cast<double>(got) / MiB / coldSec,
                static_cast<unsigned long long>(got / MiB), coldSec);

    // Cache-resident read: repeatedly read the first 64 MiB (all blocks stay
    // resident in the 128 MiB RAM cache).
    constexpr std::uint64_t kResident = 64 * MiB;
    for (std::uint64_t off = 0; off < kResident; off += readBuf.size()) {
        engine.read(id, off, std::span<std::byte>(reinterpret_cast<std::byte*>(readBuf.data()), readBuf.size()));
    }
    const auto hitsBefore = engine.stats().cacheHits;
    t0 = Clock::now();
    const int passes = 8;
    for (int p = 0; p < passes; ++p) {
        for (std::uint64_t off = 0; off < kResident; off += readBuf.size()) {
            engine.read(id, off, std::span<std::byte>(reinterpret_cast<std::byte*>(readBuf.data()), readBuf.size()));
        }
    }
    double cacheSec = secondsSince(t0);
    const auto st = engine.stats();
    std::printf("%-38s %8.1f MiB/s (%d x 64 MiB cache hits, +%llu hits, %.3f s)\n",
                "Engine read RAM-cache resident", static_cast<double>(kResident) * passes / MiB / cacheSec,
                passes, static_cast<unsigned long long>(st.cacheHits - hitsBefore), cacheSec);

    // ---- small files ----
    constexpr int kSmall = 60;
    constexpr std::size_t kSmallSize = 4096;
    std::vector<char> small(kSmallSize);
    fillRandom(small.data(), small.size(), 0x5555);
    std::string smallData(small.begin(), small.end());
    t0 = Clock::now();
    for (int i = 0; i < kSmall; ++i) {
        const auto fid = engine.createFile(metadata::kRootId, "small-" + std::to_string(i) + ".bin", &err);
        engine.write(fid, 0, std::span<const std::byte>(reinterpret_cast<const std::byte*>(smallData.data()), smallData.size()), &err);
        engine.seal(fid, &err);
        engine.waitForSync(fid, std::chrono::seconds(10));
        std::vector<char> back(kSmallSize);
        const auto r = engine.read(fid, 0, std::span<std::byte>(reinterpret_cast<std::byte*>(back.data()), back.size()));
        if (!r.ok || r.bytesRead != kSmallSize || std::memcmp(back.data(), smallData.data(), kSmallSize) != 0) {
            std::printf("small-file benchmark mismatch at %d\n", i);
            break;
        }
    }
    double smallSec = secondsSince(t0);
    std::printf("%-38s %8.1f files/s (%.2f ms each: create+write+seal+upload+read, fake backend)\n",
                "Engine small files (4 KiB)", kSmall / smallSec, smallSec * 1000.0 / kSmall);

    engine.stop();
    store.close();
    std::error_code ec;
    std::filesystem::remove_all(staging, ec);
    removeDatabase(dbPath);
}

}  // namespace

// Single-binary integration: nyxo.exe dispatches here (see src/app/main.cpp).
namespace nyxo::app {
int runBench(int argc, char** argv);
}

#ifndef NYXO_MONOLITH
int main() { return nyxo::app::runBench(0, nullptr); }
#endif

namespace nyxo::app {

int runBench(int argc, char** argv) {
    (void)argc;
    (void)argv;
    auto root = std::filesystem::path(envVar("NYXO_BENCH_DIR"));
    if (root.empty()) root = std::filesystem::temp_directory_path() / "nyxo-bench";
    std::error_code ec;
    // Start from a clean scratch directory. A previous run that was interrupted
    // (Ctrl+C, closed console) would otherwise leave a populated metadata store
    // behind, and re-creating the same benchmark file names would fail.
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    std::printf("NYXO STORAGE benchmark suite (Release build, real nyxo_core)\n");
    std::printf("Note: engine rates use an in-memory fake Telegram backend and real\n");
    std::printf("      AES-256-GCM encryption; they are not Telegram network throughput.\n\n");
    benchHash();
    benchChunker();
    benchMetadata(root);
    benchEngine(root);

    std::filesystem::remove_all(root, ec);
    return 0;
}

}  // namespace nyxo::app
