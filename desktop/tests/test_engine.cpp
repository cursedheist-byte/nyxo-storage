#include <gtest/gtest.h>

// Winsock/windows.h define min/max as macros unless asked not to, which breaks
// every std::min/std::max in this file. NOMINMAX must come first.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "nyxo/env.h"
#include "nyxo/metadata/store.h"
#include "nyxo/security/hash.h"
#include "nyxo/storage/engine.h"
#include "nyxo/vault/vault.h"

using namespace nyxo::metadata;
using namespace nyxo::storage;
using namespace nyxo::telegram;

namespace {

constexpr std::uint64_t KiB = 1024;

std::filesystem::path testRoot() {
    if (const auto env = nyxo::envVar("NYXO_TEST_DIR"); !env.empty()) return env;
    return std::filesystem::temp_directory_path() / "nyxo-tests";
}

// In-memory Telegram double. Stores uploaded payloads and serves downloads
// with real prefix semantics, so the engine's chunking/caching/verification is
// exercised without network access.
class FakeBackend final : public TelegramBackend {
public:
    mutable std::mutex mu;
    std::map<std::string, std::string> remote;
    std::map<std::string, std::int64_t> prefix;
    std::atomic<int> nextId{1000};
    std::atomic<int> uploadCalls{0};
    std::atomic<int> downloadCalls{0};
    std::atomic<int> readCalls{0};
    std::atomic<int> deleteCalls{0};
    std::atomic<int> failNextUploads{0};
    // Telegram's flood control: the next N uploads answer RateLimited with the
    // server's own retry_after, exactly as TdlibClient does for a 429.
    std::atomic<int> rateLimitNextUploads{0};
    std::atomic<int> rateLimitSeconds{2};
    std::atomic<int> failNextDownloads{0};
    bool deferUploads = false;
    bool failDeletes = false;
    std::int64_t chatId = 4242;

    bool start(const BackendConfig&, std::string*) override { return true; }
    void stop() override {}
    AuthState authState() const override { return AuthState::Ready; }
    BackendStatus status() const override { return BackendStatus{ConnectionState::Ready, BackendError::None, {}}; }
    AccountInfo account() const override { return AccountInfo{}; }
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

    std::map<std::int64_t, std::string> captions;

    UploadResult uploadFile(const std::string& localPath, int, const ProgressFn& onProgress,
                            std::string_view caption = {}) override {
        ++uploadCalls;
        UploadResult r;
        {
            std::lock_guard lock(mu);
            if (deferUploads) {
                r.error = BackendError::Cancelled;
                r.message = "deferred by test";
                return r;
            }
        }
        if (failNextUploads.load() > 0) {
            --failNextUploads;
            r.error = BackendError::Remote;
            r.message = "simulated upload failure";
            return r;
        }
        if (rateLimitNextUploads.load() > 0) {
            --rateLimitNextUploads;
            r.error = BackendError::RateLimited;
            r.retryAfterSeconds = rateLimitSeconds.load();
            r.message = std::format("Too Many Requests: retry after {} (retry after {} s)",
                                    r.retryAfterSeconds, r.retryAfterSeconds);
            return r;
        }
        std::ifstream in(localPath, std::ios::binary);
        if (!in) {
            r.error = BackendError::Io;
            r.message = "staging file unreadable in fake backend";
            return r;
        }
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::string id = std::to_string(nextId.fetch_add(1));
        {
            std::lock_guard lock(mu);
            remote[id] = bytes;
            prefix[id] = 0;
        }
        if (onProgress) onProgress(TransferProgress{id, static_cast<std::int64_t>(bytes.size()), static_cast<std::int64_t>(bytes.size())});
        r.error = BackendError::None;
        r.file.id = id;
        r.file.size = static_cast<std::int64_t>(bytes.size());
        r.chatId = chatId;
        r.messageId = std::stoll(id);
        if (!caption.empty()) {
            std::lock_guard lock(mu);
            captions[r.messageId] = std::string(caption);
        }
        return r;
    }

    std::vector<SavedDocument> findSavedDocuments(std::string_view captionPrefix,
                                                   int limit) override {
        std::vector<SavedDocument> out;
        std::lock_guard lock(mu);
        for (auto it = captions.rbegin(); it != captions.rend() && static_cast<int>(out.size()) < limit;
             ++it) {
            if (!it->second.starts_with(captionPrefix)) continue;
            auto remoteIt = remote.find(std::to_string(it->first));
            if (remoteIt == remote.end()) continue;
            SavedDocument doc;
            doc.chatId = chatId;
            doc.messageId = it->first;
            doc.caption = it->second;
            doc.file.id = std::to_string(it->first);
            doc.file.size = static_cast<std::int64_t>(remoteIt->second.size());
            doc.date = it->first;
            out.push_back(std::move(doc));
        }
        return out;
    }

    DownloadResult downloadRange(const std::string& fileId, std::int64_t offset, std::int64_t limit,
                                 int, const ProgressFn&) override {
        ++downloadCalls;
        DownloadResult r;
        std::lock_guard lock(mu);
        if (failNextDownloads.load() > 0) {
            --failNextDownloads;
            r.error = BackendError::RateLimited;
            r.retryAfterSeconds = rateLimitSeconds.load();
            r.message = std::format("Too Many Requests: retry after {} s", r.retryAfterSeconds);
            return r;
        }
        auto it = remote.find(fileId);
        if (it == remote.end()) {
            r.error = BackendError::NotFound;
            r.message = "no such remote file in fake";
            return r;
        }
        const auto size = static_cast<std::int64_t>(it->second.size());
        const auto target = std::min<std::int64_t>(size, offset + limit);
        prefix[fileId] = std::max(prefix[fileId], target);
        r.error = BackendError::None;
        r.file.id = fileId;
        r.file.size = size;
        r.file.downloadedPrefix = prefix[fileId];
        r.file.downloadComplete = prefix[fileId] >= size;
        return r;
    }

    bool readFile(const std::string& fileId, std::int64_t offset, std::int64_t count, std::string& out,
                  std::string* error) override {
        ++readCalls;
        out.clear();
        std::lock_guard lock(mu);
        auto it = remote.find(fileId);
        if (it == remote.end()) {
            if (error) *error = "no such remote file in fake";
            return false;
        }
        const auto size = static_cast<std::int64_t>(it->second.size());
        const auto start = std::max<std::int64_t>(0, offset);
        const auto end = std::min<std::int64_t>({size, prefix[fileId], offset + count});
        if (start >= end) {
            if (error) *error = "requested range is not in the downloaded prefix";
            return false;
        }
        out.assign(it->second.begin() + start, it->second.begin() + end);
        return true;
    }

    RemoteFile fileInfo(const std::string& fileId) override {
        RemoteFile rf;
        std::lock_guard lock(mu);
        auto it = remote.find(fileId);
        if (it != remote.end()) {
            rf.id = fileId;
            rf.size = static_cast<std::int64_t>(it->second.size());
        }
        return rf;
    }

    bool deleteRemote(std::int64_t, std::int64_t messageId, std::string* error) override {
        ++deleteCalls;
        std::lock_guard lock(mu);
        if (failDeletes) {
            if (error) *error = "simulated delete failure";
            return false;
        }
        remote.erase(std::to_string(messageId));
        captions.erase(messageId);
        return true;
    }

    // Test hooks.
    void corrupt(const std::string& fileId, std::size_t pos) {
        std::lock_guard lock(mu);
        auto& s = remote.at(fileId);
        s[pos] = static_cast<char>(s[pos] ^ 0x5a);
    }
    void setDefer(bool v) {
        std::lock_guard lock(mu);
        deferUploads = v;
    }
    std::size_t remoteCount() {
        std::lock_guard lock(mu);
        return remote.size();
    }
    std::vector<std::string> remoteIds() {
        std::lock_guard lock(mu);
        std::vector<std::string> ids;
        for (const auto& [id, _] : remote) ids.push_back(id);
        return ids;
    }
};

struct Fixture {
    std::filesystem::path dir;
    std::filesystem::path dbPath;
    std::filesystem::path staging;
    MetadataStore store;
    FakeBackend fake;
    std::unique_ptr<StorageEngine> engine;
    nyxo::security::MasterKey key = nyxo::security::MasterKey::generate();

    Fixture() {
        std::random_device rd;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = testRoot() / ("engine-" + std::to_string(stamp) + "-" + std::to_string(rd() % 100000));
        staging = dir / "staging";
        std::filesystem::create_directories(staging);
        dbPath = dir / "nyxo.db";
        std::string err;
        if (!store.open(dbPath.string(), &err)) throw std::runtime_error("open: " + err);
    }
    ~Fixture() {
        if (engine) engine->stop();
        store.close();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    EngineConfig smallConfig() {
        EngineConfig cfg;
        cfg.stagingDir = staging;
        cfg.key = key;
        cfg.blockSize = 64 * KiB;
        cfg.segmentSize = 128 * KiB;
        cfg.uploadConcurrency = 2;
        cfg.ramCacheBytes = 4 * 1024 * KiB;
        cfg.uploadRetries = 2;
        cfg.uploadRetryDelay = std::chrono::milliseconds(5);
        return cfg;
    }

    void start(const EngineConfig& cfg) {
        engine = std::make_unique<StorageEngine>(store, fake);
        std::string err;
        ASSERT_TRUE(engine->start(cfg, &err)) << err;
    }

    std::string payload(std::size_t size, std::uint32_t seed) const {
        std::string out(size, '\0');
        std::mt19937 rng(seed);
        for (std::size_t i = 0; i < size; ++i) out[i] = static_cast<char>(rng() & 0xff);
        return out;
    }
};

std::string readAll(StorageEngine& engine, std::int64_t nodeId, std::uint64_t offset, std::size_t length) {
    std::string out;
    std::vector<std::byte> buf(length);
    const auto r = engine.read(nodeId, offset, std::span<std::byte>(buf));
    if (!r.ok) return {};
    return std::string(reinterpret_cast<const char*>(buf.data()), r.bytesRead);
}

bool waitFor(const std::function<bool()>& pred, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

}  // namespace

TEST(Engine, WriteReadAndTruncateBeforeSeal) {
    Fixture f;
    f.start(f.smallConfig());
    std::string err;
    const auto id = f.engine->createFile(kRootId, "note.txt", &err);
    ASSERT_NE(id, 0) << err;

    const std::string data = "hello world, this is a staged file";
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err)) << err;
    EXPECT_EQ(f.store.node(id)->size, data.size());
    EXPECT_EQ(f.store.node(id)->sync, SyncState::LocalPending);

    EXPECT_EQ(readAll(*f.engine, id, 0, data.size()), data);
    EXPECT_EQ(readAll(*f.engine, id, 6, 5), "world");
    EXPECT_EQ(readAll(*f.engine, id, data.size(), 10), "");

    // Random-access overwrite in the middle does not shift other bytes.
    const std::string patch = "THERE";
    ASSERT_TRUE(f.engine->write(id, 6, std::as_bytes(std::span(patch)), &err)) << err;
    std::string expected = data;
    expected.replace(6, patch.size(), patch);
    EXPECT_EQ(readAll(*f.engine, id, 0, expected.size()), expected);

    // Truncate down.
    ASSERT_TRUE(f.engine->setEndOfFile(id, 11, &err)) << err;
    EXPECT_EQ(f.store.node(id)->size, 11u);
    EXPECT_EQ(readAll(*f.engine, id, 0, 100), expected.substr(0, 11));

    // Extend: the gap reads back as zero bytes.
    ASSERT_TRUE(f.engine->setEndOfFile(id, 40, &err)) << err;
    std::string ext = readAll(*f.engine, id, 0, 40);
    ASSERT_EQ(ext.size(), 40u);
    EXPECT_EQ(ext.substr(0, 11), expected.substr(0, 11));
    EXPECT_EQ(ext.substr(11), std::string(29, '\0'));
    EXPECT_EQ(f.fake.uploadCalls.load(), 0);  // nothing uploaded before seal
}

TEST(Engine, SealUploadsThenReadsFromVerifiedRemoteBlocks) {
    Fixture f;
    auto cfg = f.smallConfig();
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "photo.raw", &err);
    ASSERT_NE(id, 0);

    // 300 KiB > segmentSize (128 KiB) => 3 segments; 5 blocks (64 KiB each).
    const std::string data = f.payload(300 * 1024, 7);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));

    const auto node = f.store.node(id);
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->sync, SyncState::Synced);
    EXPECT_EQ(node->size, data.size());
    EXPECT_EQ(node->hash, nyxo::security::sha256Hex(data));

    const auto segs = f.store.segments(id);
    ASSERT_EQ(segs.size(), 3u);
    for (const auto& s : segs) {
        EXPECT_EQ(s.state, SegmentState::Confirmed);
        EXPECT_FALSE(s.remoteFileId.empty());
        EXPECT_EQ(s.remoteChatId, f.fake.chatId);
        EXPECT_NE(s.remoteMessageId, 0);
        EXPECT_EQ(s.uploadedBytes, s.length);
    }
    EXPECT_EQ(segs[0].length, 128 * KiB);
    EXPECT_EQ(segs[1].length, 128 * KiB);
    EXPECT_EQ(segs[2].length, 44 * KiB);

    EXPECT_EQ(f.fake.uploadCalls.load(), 3);
    EXPECT_EQ(f.fake.remoteCount(), 3u);
    EXPECT_EQ(f.store.chunksForNode(id).size(), 5u);

    // Staging files are released only after confirmation.
    EXPECT_FALSE(std::filesystem::exists(f.staging / ("node-" + std::to_string(id) + ".part")));
    for (const auto& s : segs) EXPECT_FALSE(std::filesystem::exists(s.stagingPath));

    EXPECT_EQ(f.engine->stats().syncedBytes, data.size());
    EXPECT_EQ(f.engine->stats().pendingBytes, 0u);

    // Whole-file read, spanning all segments.
    EXPECT_EQ(readAll(*f.engine, id, 0, data.size()), data);

    // Unaligned reads across block and segment boundaries.
    EXPECT_EQ(readAll(*f.engine, id, 65530, 20), data.substr(65530, 20));
    EXPECT_EQ(readAll(*f.engine, id, 128 * KiB - 10, 40), data.substr(128 * KiB - 10, 40));
    EXPECT_EQ(readAll(*f.engine, id, 128 * KiB + 17, 3 * 1024), data.substr(128 * KiB + 17, 3 * 1024));
    EXPECT_EQ(readAll(*f.engine, id, 0, 1), data.substr(0, 1));
    EXPECT_EQ(readAll(*f.engine, id, data.size() - 1, 1), data.substr(data.size() - 1, 1));

    // Second pass over cached blocks hits the RAM cache and does not re-read
    // the backend for blocks already verified.
    const auto readsBefore = f.fake.readCalls.load();
    EXPECT_EQ(readAll(*f.engine, id, 0, 300 * 1024), data);
    EXPECT_EQ(f.fake.readCalls.load(), readsBefore);
    EXPECT_GT(f.engine->stats().cacheHits, 0u);

    // A synchronized file can be edited in place: the engine re-stages its
    // content on the first Write/SetFileSize after the upload completed, which
    // is exactly how Notepad, Word and any other in-place editor saves. This
    // replaced an assertion that a Synced file could not be modified at all -
    // that refusal was the bug behind "every second save asks for a location".
    EXPECT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(std::string_view("x"))), &err))
        << err;
    EXPECT_TRUE(f.engine->setEndOfFile(id, 1, &err)) << err;
    const auto edited = f.store.node(id);
    ASSERT_TRUE(edited.has_value());
    EXPECT_EQ(edited->sync, SyncState::LocalPending);
    EXPECT_EQ(edited->size, 1U);
}

TEST(Engine, IntegrityFailureIsDetectedAndNotServed) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.ramCacheBytes = 0;
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "corrupt.bin", &err);
    const std::string data = f.payload(150 * 1024, 11);  // 3 blocks: 64K, 64K, 22K
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
    ASSERT_TRUE(f.engine->seal(id, &err));
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));

    // Block 2 is the first block of segment 1 (segments are 128 KiB). Corrupt
    // a byte inside that block on the remote side.
    const auto seg1 = *f.store.segment(id, 1);
    f.fake.corrupt(seg1.remoteFileId, 5);

    // Block 0 is intact and verifies.
    std::vector<std::byte> buf(1024);
    const auto ok = f.engine->read(id, 0, std::span<std::byte>(buf));
    ASSERT_TRUE(ok.ok) << ok.error;
    EXPECT_EQ(std::memcmp(buf.data(), data.data(), 1024), 0);

    // Block 1 is intact too.
    const auto ok1 = f.engine->read(id, 64 * 1024 + 17, std::span<std::byte>(buf));
    ASSERT_TRUE(ok1.ok) << ok1.error;
    EXPECT_EQ(std::memcmp(buf.data(), data.data() + 64 * 1024 + 17, 1024), 0);

    // Block 2 contains the corrupted byte: the whole block is rejected, even a
    // read that does not overlap the byte itself (verification is per block).
    const auto bad = f.engine->read(id, 2 * 64 * 1024, std::span<std::byte>(buf));
    EXPECT_FALSE(bad.ok);
    EXPECT_TRUE(bad.integrityFailure);
    EXPECT_NE(bad.error.find("integrity"), std::string::npos) << bad.error;
}

TEST(Engine, UploadFailureNeverReportsSynced) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadRetries = 1;
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "fail.bin", &err);
    const std::string data = f.payload(50 * 1024, 3);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));

    f.fake.failNextUploads.store(100);
    ASSERT_TRUE(f.engine->seal(id, &err));
    EXPECT_FALSE(f.engine->waitForSync(id, std::chrono::seconds(10)));

    const auto node = f.store.node(id);
    EXPECT_EQ(node->sync, SyncState::Failed);
    const auto seg = *f.store.segment(id, 0);
    EXPECT_EQ(seg.state, SegmentState::Failed);
    EXPECT_TRUE(seg.remoteFileId.empty());
    EXPECT_EQ(f.engine->stats().syncedBytes, 0u);
    EXPECT_EQ(f.engine->stats().pendingBytes, data.size());
    EXPECT_EQ(f.fake.uploadCalls.load(), 2);  // initial + 1 retry
    // Staging is preserved so the bytes are not lost on failure.
    EXPECT_TRUE(std::filesystem::exists(seg.stagingPath));

    std::string integrity;
    EXPECT_TRUE(f.store.checkIntegrity(&integrity)) << integrity;
}

TEST(Engine, TransientUploadFailureIsRetriedThenSynced) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadRetries = 3;
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "retry.bin", &err);
    const std::string data = f.payload(80 * 1024, 5);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
    f.fake.failNextUploads.store(1);
    ASSERT_TRUE(f.engine->seal(id, &err));
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(f.fake.uploadCalls.load(), 2);
    EXPECT_EQ(readAll(*f.engine, id, 0, data.size()), data);
}

TEST(Engine, EmptyFileBecomesSyncedWithoutUpload) {
    Fixture f;
    f.start(f.smallConfig());
    std::string err;
    const auto id = f.engine->createFile(kRootId, "empty.txt", &err);
    ASSERT_TRUE(f.engine->seal(id, &err));
    EXPECT_TRUE(f.engine->waitForSync(id, std::chrono::milliseconds(500)));
    const auto node = f.store.node(id);
    EXPECT_EQ(node->sync, SyncState::Synced);
    EXPECT_EQ(node->size, 0u);
    EXPECT_EQ(node->hash, nyxo::security::sha256Hex(std::string_view{}));
    EXPECT_EQ(f.fake.uploadCalls.load(), 0);
    EXPECT_TRUE(f.store.segments(id).empty());
    EXPECT_EQ(readAll(*f.engine, id, 0, 16), "");
}

TEST(Engine, CacheIsBoundedAndEvictsLeastRecentlyUsed) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.blockSize = 64 * KiB;
    cfg.segmentSize = 128 * KiB;
    cfg.ramCacheBytes = 64 * KiB;  // room for exactly one block
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "cache.bin", &err);
    const std::string data = f.payload(256 * 1024, 13);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
    ASSERT_TRUE(f.engine->seal(id, &err));
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));

    for (std::uint64_t i = 0; i < 4; ++i) {
        const auto part = readAll(*f.engine, id, i * 64 * KiB, 64 * KiB);
        ASSERT_EQ(part.size(), 64 * KiB);
        EXPECT_EQ(std::memcmp(part.data(), data.data() + i * 64 * KiB, 64 * KiB), 0);
        EXPECT_LE(f.engine->stats().cacheBytes, 64 * KiB);
    }
    const auto s1 = f.engine->stats();
    EXPECT_EQ(s1.cacheBytes, 64 * KiB);
    EXPECT_EQ(s1.cacheMisses, 4u);

    // Last block is still cached => hit, no backend read.
    const auto reads = f.fake.readCalls.load();
    (void)readAll(*f.engine, id, 3 * 64 * KiB, 64 * KiB);
    EXPECT_EQ(f.fake.readCalls.load(), reads);
    EXPECT_EQ(f.engine->stats().cacheHits, 1u);

    // Earliest block was evicted => cache miss, must be fetched again.
    (void)readAll(*f.engine, id, 0, 64 * KiB);
    EXPECT_GT(f.fake.readCalls.load(), reads);
    EXPECT_EQ(f.engine->stats().cacheMisses, 5u);
    EXPECT_EQ(f.engine->stats().cacheBytes, 64 * KiB);
}

TEST(Engine, InterruptedUploadsAreRecoveredAfterRestart) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadConcurrency = 1;
    const std::string data = f.payload(200 * 1024, 17);  // 2 segments
    std::int64_t id = 0;
    {
        f.start(cfg);
        std::string err;
        id = f.engine->createFile(kRootId, "resume.bin", &err);
        ASSERT_NE(id, 0);
        ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
        f.fake.setDefer(true);
        ASSERT_TRUE(f.engine->seal(id, &err));
        // Worker marks the segment Uploading and gets Cancelled from the fake.
        ASSERT_TRUE(waitFor([&] {
            auto s = f.store.segment(id, 0);
            return s && s->state == SegmentState::Uploading;
        }));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        f.engine->stop();
    }

    // Node is not synced and nothing was confirmed remotely.
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Uploading);
    EXPECT_EQ(f.store.segment(id, 0)->state, SegmentState::Uploading);
    // Depending on thread timing the second segment may still be queued; either
    // way it is unconfirmed and nothing was accepted by Telegram.
    const auto s1 = f.store.segment(id, 1)->state;
    EXPECT_TRUE(s1 == SegmentState::Pending || s1 == SegmentState::Uploading);
    EXPECT_EQ(f.fake.remoteCount(), 0u);
    EXPECT_EQ(f.store.syncedBytes(), 0u);

    // Restart: recover() requeues both segments and the upload completes.
    f.fake.setDefer(false);
    auto engine2 = std::make_unique<StorageEngine>(f.store, f.fake);
    std::string err;
    ASSERT_TRUE(engine2->start(cfg, &err)) << err;
    ASSERT_TRUE(engine2->waitForSync(id, std::chrono::seconds(10)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(f.fake.remoteCount(), 2u);
    for (const auto& s : f.store.segments(id)) {
        EXPECT_EQ(s.state, SegmentState::Confirmed);
        EXPECT_FALSE(std::filesystem::exists(s.stagingPath));
    }
    std::vector<std::byte> buf(200 * 1024);
    auto rr = engine2->read(id, 0, std::span<std::byte>(buf.data(), buf.size()));
    ASSERT_TRUE(rr.ok) << rr.error;
    EXPECT_EQ(std::memcmp(buf.data(), data.data(), data.size()), 0);
    engine2->stop();
}

TEST(Engine, MissingStagingAfterRestartRequiresRecovery) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadConcurrency = 1;
    std::int64_t id = 0;
    {
        f.start(cfg);
        std::string err;
        id = f.engine->createFile(kRootId, "lost.bin", &err);
        const std::string data = f.payload(100 * 1024, 19);
        ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
        f.fake.setDefer(true);
        ASSERT_TRUE(f.engine->seal(id, &err));
        ASSERT_TRUE(waitFor([&] {
            auto s = f.store.segment(id, 0);
            return s && s->state == SegmentState::Uploading;
        }));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        f.engine->stop();
    }
    f.fake.setDefer(false);
    const auto seg = *f.store.segment(id, 0);
    std::filesystem::remove(seg.stagingPath);

    auto engine2 = std::make_unique<StorageEngine>(f.store, f.fake);
    std::string err;
    ASSERT_TRUE(engine2->start(cfg, &err)) << err;
    EXPECT_EQ(f.store.node(id)->sync, SyncState::RecoveryRequired);
    EXPECT_EQ(f.store.segment(id, 0)->state, SegmentState::Failed);
    EXPECT_FALSE(engine2->waitForSync(id, std::chrono::milliseconds(300)));
    EXPECT_EQ(f.fake.uploadCalls.load(), 1);  // only the deferred attempt, none after recovery
    EXPECT_EQ(f.store.syncedBytes(), 0u);
    engine2->stop();
}

TEST(Engine, RemoveDeletesRemoteObjectsAndReportsWarnings) {
    Fixture f;
    f.start(f.smallConfig());
    std::string err;
    const auto id = f.engine->createFile(kRootId, "remove.bin", &err);
    const std::string data = f.payload(150 * 1024, 23);  // 2 segments
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
    ASSERT_TRUE(f.engine->seal(id, &err));
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    ASSERT_EQ(f.fake.remoteCount(), 2u);

    // First attempt: Telegram refuses deletions. Metadata goes away, but the
    // failure is surfaced as a warning instead of being hidden.
    f.fake.failDeletes = true;
    std::vector<std::string> warnings;
    ASSERT_TRUE(f.engine->remove(id, &warnings, &err)) << err;
    EXPECT_EQ(warnings.size(), 2u);
    EXPECT_FALSE(f.store.node(id).has_value());
    EXPECT_EQ(f.store.syncedBytes(), 0u);
    EXPECT_EQ(f.fake.remoteCount(), 2u);

    // Normal removal cleans up remote too.
    std::string err2;
    const auto id2 = f.engine->createFile(kRootId, "remove2.bin", &err2);
    ASSERT_TRUE(f.engine->write(id2, 0, std::as_bytes(std::span(std::string_view("abc"))), &err2));
    ASSERT_TRUE(f.engine->seal(id2, &err2));
    ASSERT_TRUE(f.engine->waitForSync(id2, std::chrono::seconds(10)));
    f.fake.failDeletes = false;
    warnings.clear();
    ASSERT_TRUE(f.engine->remove(id2, &warnings, &err2)) << err2;
    EXPECT_TRUE(warnings.empty());
    EXPECT_FALSE(f.store.node(id2).has_value());
    EXPECT_EQ(f.fake.remoteCount(), 2u);  // only the first file's two remain

    std::string integrity;
    EXPECT_TRUE(f.store.checkIntegrity(&integrity)) << integrity;
}

TEST(Engine, PendingFileSurvivesRestartAndCanBeReadAndSealed) {
    Fixture f;
    auto cfg = f.smallConfig();
    const std::string data = f.payload(70 * 1024, 29);
    std::int64_t id = 0;
    {
        f.start(cfg);
        std::string err;
        id = f.engine->createFile(kRootId, "pending.bin", &err);
        ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
        f.engine->stop();
    }
    // Nothing was sealed, so the part file remains and the node is local.
    EXPECT_EQ(f.store.node(id)->sync, SyncState::LocalPending);
    f.engine.reset();

    auto engine2 = std::make_unique<StorageEngine>(f.store, f.fake);
    std::string err;
    ASSERT_TRUE(engine2->start(cfg, &err)) << err;
    // Read straight from the surviving part file without writing first.
    {
        std::vector<std::byte> buf(data.size());
        auto rr = engine2->read(id, 0, std::span<std::byte>(buf));
        ASSERT_TRUE(rr.ok) << rr.error;
        ASSERT_EQ(rr.bytesRead, data.size());
        EXPECT_EQ(std::memcmp(buf.data(), data.data(), data.size()), 0);
    }
    // Sealing after restart uploads the pre-restart bytes.
    ASSERT_TRUE(engine2->seal(id, &err)) << err;
    ASSERT_TRUE(engine2->waitForSync(id, std::chrono::seconds(10)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    std::vector<std::byte> buf(data.size());
    auto rr = engine2->read(id, 0, std::span<std::byte>(buf));
    ASSERT_TRUE(rr.ok) << rr.error;
    EXPECT_EQ(std::memcmp(buf.data(), data.data(), data.size()), 0);
    engine2->stop();
}

TEST(Engine, ReadsStillWorkAfterBlockSizeSettingChanges) {
    Fixture f;
    auto cfg = f.smallConfig();
    const std::string data = f.payload(150 * 1024, 31);  // 3 blocks at 64 KiB
    std::int64_t id = 0;
    {
        f.start(cfg);
        std::string err;
        id = f.engine->createFile(kRootId, "resized-blocks.bin", &err);
        ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
        ASSERT_TRUE(f.engine->seal(id, &err));
        ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
        f.engine.reset();
    }
    // Reopen with a different block size and a cold cache. Chunk records were
    // written at 64 KiB; reads must locate them by offset, not by recomputing
    // an index from the new setting.
    cfg.blockSize = 128 * KiB;
    cfg.segmentSize = 256 * KiB;
    auto engine2 = std::make_unique<StorageEngine>(f.store, f.fake);
    std::string err;
    ASSERT_TRUE(engine2->start(cfg, &err)) << err;
    const auto whole = readAll(*engine2, id, 0, data.size());
    EXPECT_EQ(whole, data);
    EXPECT_EQ(readAll(*engine2, id, 70 * 1024, 1000), data.substr(70 * 1024, 1000));
    engine2->stop();
}

TEST(Engine, RejectsBadConfigurationAndMissingFiles) {
    Fixture f;
    StorageEngine engine(f.store, f.fake);
    EngineConfig bad;
    bad.stagingDir = f.staging;
    bad.blockSize = 1000;
    std::string err;
    EXPECT_FALSE(engine.start(bad, &err));

    bad = f.smallConfig();
    bad.segmentSize = 64 * KiB;  // smaller than default block size
    bad.blockSize = 256 * KiB;
    EXPECT_FALSE(engine.start(bad, &err));

    bad = f.smallConfig();
    bad.uploadConcurrency = 0;
    EXPECT_FALSE(engine.start(bad, &err));

    bad = f.smallConfig();
    bad.key = nyxo::security::MasterKey{};
    EXPECT_FALSE(engine.start(bad, &err));

    f.start(f.smallConfig());
    EXPECT_FALSE(f.engine->seal(987654, &err));
    EXPECT_FALSE(f.engine->setEndOfFile(987654, 10, &err));
    const auto rr = f.engine->read(987654, 0, std::span<std::byte>());
    EXPECT_FALSE(rr.ok);
    EXPECT_FALSE(f.engine->write(987654, 0, std::as_bytes(std::span(std::string_view("x"))), &err));
}

TEST(Engine, EncryptsBlocksAtRestAndRejectsWrongKey) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.ramCacheBytes = 0;  // always read/decrypt from the (fake) remote
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "secret.txt", &err);
    ASSERT_NE(id, 0);
    // Highly repetitive plaintext: if encryption were skipped it would appear verbatim.
    const std::string marker = "NYXO-PLAINTEXT-MARKER-0123456789";
    std::string data;
    while (data.size() < 150 * 1024) data += marker;
    data.resize(150 * 1024);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));

    {
        std::lock_guard lock(f.fake.mu);
        ASSERT_EQ(f.fake.remote.size(), 2u);
        for (const auto& [fid, blob] : f.fake.remote) {
            EXPECT_EQ(blob.find(marker), std::string::npos)
                << "plaintext leaked into remote object " << fid;
        }
    }
    // Remote object = plaintext length + envelope overhead per block (3 blocks).
    const auto segs = f.store.segments(id);
    ASSERT_EQ(segs.size(), 2u);
    const auto chunks = f.store.chunksForNode(id);
    ASSERT_EQ(chunks.size(), 3u);
    for (const auto& s : segs) {
        std::size_t blocks = 0;
        for (const auto& c : chunks) {
            if (c.segmentIndex == s.index) ++blocks;
        }
        std::lock_guard lock(f.fake.mu);
        EXPECT_EQ(f.fake.remote.at(s.remoteFileId).size(), s.length + blocks * kBlockEnvelopeOverhead);
    }
    {
        std::lock_guard lock(f.fake.mu);
        EXPECT_EQ(f.fake.remote.at(segs[0].remoteFileId).substr(0, 4), "NXB1");
    }
    // Correct key still reads everything back (cache disabled => decrypt remote).
    EXPECT_EQ(readAll(*f.engine, id, 0, data.size()), data);
    f.engine->stop();
    f.engine.reset();

    // A different key cannot read the remote objects: AEAD fails, nothing is served.
    auto wrongCfg = cfg;
    wrongCfg.key = nyxo::security::MasterKey::generate();
    auto wrongEngine = std::make_unique<StorageEngine>(f.store, f.fake);
    ASSERT_TRUE(wrongEngine->start(wrongCfg, &err)) << err;
    std::vector<std::byte> buf(4096);
    const auto bad = wrongEngine->read(id, 0, std::span<std::byte>(buf));
    EXPECT_FALSE(bad.ok);
    EXPECT_TRUE(bad.integrityFailure);
    EXPECT_NE(bad.error.find("integrity"), std::string::npos) << bad.error;
    wrongEngine->stop();

    // Same key after restart reads fine.
    auto okEngine = std::make_unique<StorageEngine>(f.store, f.fake);
    ASSERT_TRUE(okEngine->start(cfg, &err)) << err;
    EXPECT_EQ(readAll(*okEngine, id, 0, data.size()), data);
    okEngine->stop();
}

TEST(Engine, StagedSealedSegmentIsEncryptedOnDiskAndReadableBeforeUpload) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadConcurrency = 1;
    f.start(cfg);
    f.fake.setDefer(true);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "staged.bin", &err);
    const std::string marker = "STAGED-PLAINTEXT-MARKER-0123456789";
    std::string data;
    while (data.size() < 70 * 1024) data += marker;
    data.resize(70 * 1024);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;

    // Wait until the worker picked the segment up and got Cancelled (deferred).
    ASSERT_TRUE(waitFor([&] {
        auto s = f.store.segment(id, 0);
        return s && s->state == SegmentState::Uploading;
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto seg = *f.store.segment(id, 0);
    {
        std::ifstream in(seg.stagingPath, std::ios::binary);
        ASSERT_TRUE(in.good());
        std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(raw.find(marker), std::string::npos);
        EXPECT_EQ(raw.substr(0, 4), "NXB1");
        EXPECT_EQ(raw.size(), data.size() + 2 * kBlockEnvelopeOverhead);
    }
    // The pending upload's bytes are still readable: the local staging
    // envelope is decrypted and hash-verified on read.
    EXPECT_EQ(readAll(*f.engine, id, 10, data.size() - 20), data.substr(10, data.size() - 20));
    EXPECT_EQ(readAll(*f.engine, id, 64 * 1024 - 5, 10), data.substr(64 * 1024 - 5, 10));
    EXPECT_EQ(f.fake.remoteCount(), 0u);
}

// A failed upload must never lose the user's bytes. This is the "user went
// offline while copying" case: the upload gives up, the machine is restarted,
// and the data is still there and still recoverable.
TEST(Engine, FailedUploadIsRetriedAfterRestartWithoutDataLoss) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadRetries = 1;
    cfg.uploadConcurrency = 1;
    const std::string data = f.payload(90 * 1024, 23);
    std::int64_t id = 0;
    std::string stagedPath;
    {
        f.start(cfg);
        std::string err;
        id = f.engine->createFile(kRootId, "offline.bin", &err);
        ASSERT_NE(id, 0);
        ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
        f.fake.failNextUploads.store(100);
        ASSERT_TRUE(f.engine->seal(id, &err));
        EXPECT_FALSE(f.engine->waitForSync(id, std::chrono::seconds(10)));
        ASSERT_EQ(f.store.node(id)->sync, SyncState::Failed);
        const auto seg = *f.store.segment(id, 0);
        ASSERT_EQ(seg.state, SegmentState::Failed);
        stagedPath = seg.stagingPath;
        // The bytes still exist on this machine. The staging file is padded to
        // the block size, so it is at least as large as the payload.
        ASSERT_TRUE(std::filesystem::exists(stagedPath));
        ASSERT_GE(std::filesystem::file_size(stagedPath), data.size());
        f.engine->stop();
    }

    // Restart with the network back: recover() must re-queue the failed segment.
    f.fake.failNextUploads.store(0);
    auto engine2 = std::make_unique<StorageEngine>(f.store, f.fake);
    std::string err;
    ASSERT_TRUE(engine2->start(cfg, &err)) << err;
    ASSERT_TRUE(engine2->waitForSync(id, std::chrono::seconds(10)));

    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(f.store.segment(id, 0)->state, SegmentState::Confirmed);
    EXPECT_FALSE(std::filesystem::exists(stagedPath));  // cleaned up only once safe

    std::vector<std::byte> buf(data.size());
    auto rr = engine2->read(id, 0, std::span<std::byte>(buf.data(), buf.size()));
    ASSERT_TRUE(rr.ok) << rr.error;
    EXPECT_EQ(std::memcmp(buf.data(), data.data(), data.size()), 0);
    engine2->stop();
}

// The same guarantee through the explicit retry entry point, without a restart.
TEST(Engine, RetryFailedRequeuesStagedSegments) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadRetries = 1;
    cfg.uploadConcurrency = 1;
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "retry-manual.bin", &err);
    const std::string data = f.payload(70 * 1024, 29);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
    f.fake.failNextUploads.store(100);
    ASSERT_TRUE(f.engine->seal(id, &err));
    ASSERT_FALSE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    ASSERT_EQ(f.store.node(id)->sync, SyncState::Failed);

    // Nothing is requeued while the staging file is still the only copy but the
    // upload is still failing.
    f.fake.failNextUploads.store(0);
    const std::size_t requeued = f.engine->retryFailed(&err);
    EXPECT_GE(requeued, 1u);
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);

    std::vector<std::byte> buf(data.size());
    auto rr = f.engine->read(id, 0, std::span<std::byte>(buf.data(), buf.size()));
    ASSERT_TRUE(rr.ok) << rr.error;
    EXPECT_EQ(std::memcmp(buf.data(), data.data(), data.size()), 0);
}

// Regression: a write that arrives at a lower offset after a higher offset was
// already written must not shrink the file. Windows dispatches concurrent
// Writes, and the old code called setEndOfFile(offset+len) after every write,
// so the trailing data was discarded. That truncated every file above 64 KiB
// written through the mounted drive (a plain `cat big > N:\out` came back short).
TEST(Engine, WriteAtLowerOffsetAfterHigherOffsetNeverShrinksFile) {
    Fixture f;
    auto cfg = f.smallConfig();   // 64 KiB blocks, 128 KiB segments
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "out-of-order.bin", &err);
    ASSERT_NE(id, 0);
    ASSERT_TRUE(f.engine->setEndOfFile(id, 0, &err)) << err;

    const std::string tail = f.payload(200 * 1024, 11);   // whole content
    // Write the high half first, exactly like two overlapping kernel writes.
    ASSERT_TRUE(f.engine->write(id, 100 * 1024,
                                std::as_bytes(std::span(tail).subspan(100 * 1024)), &err)) << err;
    // Then the low half. The file must still report 200 KiB afterwards.
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(tail).subspan(0, 100 * 1024)),
                                &err)) << err;

    const auto node = f.store.node(id);
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->size, tail.size());

    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    EXPECT_EQ(readAll(*f.engine, id, 0, tail.size()), tail);
}

// Regression: every in-place editor saves by opening the existing file,
// truncating it (SetFileSize 0) and writing the new body. Both setEndOfFile and
// write used to refuse a file that had already been uploaded ("modifying a
// synchronized file is not supported yet"), so the first Notepad save worked
// and every later save failed - which Notepad reported as needing a new
// location even though the document already had one. Re-saving a synced file
// must re-stage its content and accept the new generation.
TEST(Engine, InPlaceSaveOfSyncedFileKeepsWorking) {
    Fixture f;
    auto cfg = f.smallConfig();
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "notes.txt", &err);
    ASSERT_NE(id, 0);

    const std::string first = "hello world";
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(first)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    ASSERT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(readAll(*f.engine, id, 0, first.size()), first);

    // Second save: truncate to 0 (as every editor does), then write a new body.
    ASSERT_TRUE(f.engine->setEndOfFile(id, 0, &err)) << err;
    EXPECT_EQ(f.store.node(id)->size, 0U);
    const std::string second = "edited content that is longer than before";
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(second)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(f.store.node(id)->size, second.size());
    EXPECT_EQ(readAll(*f.engine, id, 0, second.size()), second);

    // Third save, without truncating to 0 first: an overwrite from a lower
    // offset must not be refused either.
    const std::string third = "third generation";
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(third)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(readAll(*f.engine, id, 0, third.size()), third);
}

// Growing a synced file through SetFileSize (append-style save) must also work.
TEST(Engine, SetFileSizeOnSyncedFileReopensForEdit) {
    Fixture f;
    auto cfg = f.smallConfig();
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "grow.bin", &err);
    ASSERT_NE(id, 0);

    // Named `tiny`, not `small`: rpcndr.h (pulled in by windows.h) defines a
    // `small` macro, which silently mangles the declaration.
    const std::string tiny = f.payload(1000, 2);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(tiny)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    ASSERT_EQ(f.store.node(id)->sync, SyncState::Synced);

    const std::string grown = f.payload(5000, 4);
    ASSERT_TRUE(f.engine->setEndOfFile(id, grown.size(), &err)) << err;
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(grown)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(f.store.node(id)->size, grown.size());
    EXPECT_EQ(readAll(*f.engine, id, 0, grown.size()), grown);
}

// Regression: Windows uses FILE_OVERWRITE for "copy over an existing file".
// That path used to call setEndOfFile, which refuses an already-Synced node, so
// every overwrite failed with STATUS_ACCESS_DENIED ("Permission denied") and the
// copy stopped at 128 KiB. Overwriting must replace the content and re-upload.
TEST(Engine, OverwriteOfSyncedFileReplacesContentAndReuploads) {
    Fixture f;
    auto cfg = f.smallConfig();
    f.start(cfg);
    std::string err;
    const auto id = f.engine->createFile(kRootId, "replace-me.dll", &err);
    ASSERT_NE(id, 0);

    const std::string first = f.payload(300 * 1024, 3);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(first)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    ASSERT_EQ(f.store.node(id)->sync, SyncState::Synced);
    const std::uint64_t objectsAfterFirst = f.fake.remoteCount();

    // A second, larger generation overwrites the file in place.
    const std::string second = f.payload(500 * 1024, 9);
    ASSERT_TRUE(f.engine->truncateForOverwrite(id, second.size(), &err)) << err;
    ASSERT_EQ(f.store.node(id)->sync, SyncState::LocalPending);
    EXPECT_TRUE(f.store.segments(id).empty());

    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(second)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));

    const auto node = f.store.node(id);
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->sync, SyncState::Synced);
    EXPECT_EQ(node->size, second.size());
    EXPECT_EQ(node->hash, nyxo::security::sha256Hex(second));
    EXPECT_EQ(readAll(*f.engine, id, 0, second.size()), second);
    // The replacement was actually uploaded, not served from the old objects.
    EXPECT_GT(f.fake.remoteCount(), objectsAfterFirst);
}

// Sealing must not need memory proportional to the segment size. It used to
// read a whole segment into one std::vector, which is 1900 MiB with the
// production configuration -- so closing a file reserved ~2 GB of RAM, and on
// a smaller machine (or with two files closing together) the allocation threw
// std::bad_alloc inside the upload thread and killed the app.
//
// The check is behavioural rather than a code inspection: seal a file whose
// segments are deliberately large relative to the block size, and require that
// peak memory stays near the block size instead of near the segment size.
TEST(Engine, SealUsesMemoryProportionalToBlockSizeNotSegmentSize) {
    Fixture f;
    auto cfg = f.smallConfig();
    // 8 MiB segments, 64 KiB blocks, one 8 MiB file: the old implementation
    // would allocate the whole 8 MiB segment, the new one 64 KiB + one block's
    // envelope. On the production profile the same ratio is 1900 MiB versus
    // 4 MiB.
    cfg.segmentSize = 8 * 1024 * KiB;
    cfg.blockSize = 64 * KiB;
    f.start(cfg);

    std::string err;
    const auto id = f.engine->createFile(kRootId, "big.bin", &err);
    ASSERT_NE(id, 0);
    const std::string payload = f.payload(8 * 1024 * KiB, 11);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(payload)), &err)) << err;

    PROCESS_MEMORY_COUNTERS_EX before{};
    ASSERT_TRUE(GetProcessMemoryInfo(GetCurrentProcess(),
                                     reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&before),
                                     sizeof(before)));

    ASSERT_TRUE(f.engine->seal(id, &err)) << err;

    PROCESS_MEMORY_COUNTERS_EX after{};
    ASSERT_TRUE(GetProcessMemoryInfo(GetCurrentProcess(),
                                     reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&after),
                                     sizeof(after)));

    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(30)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(readAll(*f.engine, id, 0, payload.size()), payload);

    // The staging buffer, the fixture's own copy of the payload and the
    // backend's copy are all counted, so the bound is generous. What it rules
    // out is a jump of about the segment size (8 MiB here).
    const std::uint64_t growth =
        after.PeakWorkingSetSize > before.PeakWorkingSetSize
            ? after.PeakWorkingSetSize - before.PeakWorkingSetSize
            : 0;
    EXPECT_LT(growth, 8 * 1024 * 1024)
        << "peak working set grew by " << growth << " bytes while sealing";
}

// ---------------------------------------------------------------------------
// Telegram flood control (429 + retry_after)
// ---------------------------------------------------------------------------
// Telegram does not merely reject a 429: it states how long to wait. The engine
// used to retry after a fixed 500 ms regardless, which is how a rate-limited
// account gets rate-limited harder. The tests below pin the required behaviour:
// the server's own interval is waited out, the wait does not consume the
// ordinary retry budget, and a wait too long for a worker fails the segment
// without blocking it.
TEST(Engine, RateLimitWaitsTheServerIntervalThenSucceeds) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadConcurrency = 1;
    cfg.uploadRetries = 1;
    // A deliberately slow ordinary retry: if the engine ignored retry_after it
    // would come back after this delay instead, and the test would record it.
    cfg.uploadRetryDelay = std::chrono::milliseconds(500);
    f.start(cfg);

    std::string err;
    const auto id = f.engine->createFile(kRootId, "flood.bin", &err);
    const std::string data = f.payload(40 * 1024, 31);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));

    f.fake.rateLimitSeconds.store(1);
    f.fake.rateLimitNextUploads.store(1);
    const auto began = std::chrono::steady_clock::now();
    ASSERT_TRUE(f.engine->seal(id, &err));
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(20)));
    const auto elapsed = std::chrono::steady_clock::now() - began;

    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(f.store.segment(id, 0)->state, SegmentState::Confirmed);
    EXPECT_GE(elapsed, std::chrono::milliseconds(950)) << "the server's wait was ignored";
    // Everything else stays the same: two real upload attempts (one rejected,
    // one accepted), and the flood wait did not eat the retry budget.
    EXPECT_EQ(f.fake.uploadCalls.load(), 2);
    EXPECT_EQ(readAll(*f.engine, id, 0, data.size()), data);
}

TEST(Engine, RateLimitDoesNotConsumeOrdinaryRetries) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadConcurrency = 1;
    cfg.uploadRetries = 1;      // exactly one ordinary retry
    cfg.rateLimitRetries = 3;
    cfg.uploadRetryDelay = std::chrono::milliseconds(5);
    f.start(cfg);

    std::string err;
    const auto id = f.engine->createFile(kRootId, "flood-budget.bin", &err);
    const std::string data = f.payload(30 * 1024, 33);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));

    // Three flood waits (no delay leaked from retry_after to keep the test
    // quick: the fake reports 0 s, so the engine falls back to its own delay),
    // then a transport failure, then success. With one shared budget this could
    // not complete.
    f.fake.rateLimitSeconds.store(0);
    f.fake.rateLimitNextUploads.store(3);
    ASSERT_TRUE(f.engine->seal(id, &err));
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(20)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
    EXPECT_EQ(f.fake.uploadCalls.load(), 4);
    EXPECT_EQ(readAll(*f.engine, id, 0, data.size()), data);
}

TEST(Engine, AbsurdRateLimitFailsWithoutBlockingTheWorker) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.uploadConcurrency = 1;
    cfg.maxServerRetryAfter = std::chrono::seconds(2);
    f.start(cfg);

    std::string err;
    const auto id = f.engine->createFile(kRootId, "flood-long.bin", &err);
    const std::string data = f.payload(20 * 1024, 35);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));

    // Telegram sometimes demands hours. A worker must not sit on that: it would
    // stall every other transfer behind it.
    f.fake.rateLimitSeconds.store(3600);
    f.fake.rateLimitNextUploads.store(1);
    const auto began = std::chrono::steady_clock::now();
    ASSERT_TRUE(f.engine->seal(id, &err));
    EXPECT_FALSE(f.engine->waitForSync(id, std::chrono::seconds(15)));
    const auto elapsed = std::chrono::steady_clock::now() - began;

    EXPECT_LT(elapsed, std::chrono::seconds(10)) << "the worker slept on an hour-long wait";
    ASSERT_EQ(f.store.node(id)->sync, SyncState::Failed);
    const auto seg = *f.store.segment(id, 0);
    EXPECT_EQ(seg.state, SegmentState::Failed);
    // The message names the required wait, and the staged bytes are kept.
    const std::string uploadError = f.engine->stats().uploadError;
    EXPECT_NE(uploadError.find("3600"), std::string::npos) << uploadError;
    EXPECT_NE(uploadError.find("retry"), std::string::npos) << uploadError;
    EXPECT_TRUE(std::filesystem::exists(seg.stagingPath));

    // And once the flood wait has expired on Telegram's side, the kept data is
    // recoverable through the ordinary retry path.
    f.fake.rateLimitNextUploads.store(0);
    std::size_t requeued = 0;
    for (int i = 0; i < 50 && requeued == 0; ++i) {
        requeued = f.engine->retryFailed(&err);
        if (requeued == 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_GE(requeued, 1u);
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(20)));
    EXPECT_EQ(f.store.node(id)->sync, SyncState::Synced);
}

TEST(Engine, RateLimitedReadFailsFastInsteadOfSleeping) {
    Fixture f;
    auto cfg = f.smallConfig();
    cfg.ramCacheBytes = 0;  // force the read to reach the backend
    f.start(cfg);

    std::string err;
    const auto id = f.engine->createFile(kRootId, "flood-read.bin", &err);
    const std::string data = f.payload(40 * 1024, 37);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err));
    ASSERT_TRUE(f.engine->seal(id, &err));
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(20)));

    f.fake.rateLimitSeconds.store(3600);
    f.fake.failNextDownloads.store(1);
    std::vector<std::byte> buf(1024);
    const auto began = std::chrono::steady_clock::now();
    const auto rr = f.engine->read(id, 0, std::span<std::byte>(buf.data(), buf.size()));
    const auto elapsed = std::chrono::steady_clock::now() - began;

    EXPECT_FALSE(rr.ok);
    EXPECT_LT(elapsed, std::chrono::seconds(5)) << "a synchronous read blocked on a flood wait";
    // The read names the wait and is not reported as data corruption.
    EXPECT_FALSE(rr.integrityFailure);
    EXPECT_NE(rr.error.find("rate limiting"), std::string::npos) << rr.error;
    EXPECT_NE(rr.error.find("3600"), std::string::npos) << rr.error;

    // The failed prefix bookkeeping is not poisoned: a later read works.
    const auto again = f.engine->read(id, 0, std::span<std::byte>(buf.data(), buf.size()));
    ASSERT_TRUE(again.ok) << again.error;
    EXPECT_EQ(std::memcmp(buf.data(), data.data(), buf.size()), 0);
}

// ---------------------------------------------------------------------------
// Performance/recovery changes: recursive remove, stats cache and encrypted vault
// ---------------------------------------------------------------------------
TEST(Engine, RecursiveRemoveDeletesWholeSubtreeAndRemoteMessages) {
    Fixture f;
    f.start(f.smallConfig());
    std::string err;
    const auto dir = f.engine->createDirectory(kRootId, "projects", &err);
    ASSERT_NE(dir, 0) << err;
    const auto nested = f.engine->createDirectory(dir, "2026", &err);
    ASSERT_NE(nested, 0) << err;
    const auto file = f.engine->createFile(nested, "report.bin", &err);
    ASSERT_NE(file, 0) << err;
    const std::string data = f.payload(40 * 1024, 91);
    ASSERT_TRUE(f.engine->write(file, 0, std::as_bytes(std::span(data)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(file, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(file, std::chrono::seconds(10)));
    ASSERT_EQ(f.engine->stats().syncedBytes, data.size());
    const auto remoteBefore = f.fake.remoteCount();
    ASSERT_GE(remoteBefore, 1u);

    // Removing the root must be refused instead of wiping the whole volume.
    std::vector<std::string> warnings;
    std::string rootError;
    EXPECT_FALSE(f.engine->remove(kRootId, &warnings, &rootError));
    EXPECT_FALSE(rootError.empty());

    ASSERT_TRUE(f.engine->remove(dir, &warnings, &err)) << err;
    EXPECT_FALSE(f.store.node(dir).has_value());
    EXPECT_FALSE(f.store.node(nested).has_value());
    EXPECT_FALSE(f.store.node(file).has_value());
    EXPECT_TRUE(f.store.children(kRootId).empty());
    EXPECT_EQ(f.engine->stats().syncedBytes, 0u);
    EXPECT_EQ(f.engine->stats().pendingBytes, 0u);
    EXPECT_LT(f.fake.remoteCount(), remoteBefore);
}

TEST(Engine, StatsCacheTracksMutationsWithoutRecomputing) {
    Fixture f;
    f.start(f.smallConfig());
    std::string err;
    const auto id = f.engine->createFile(kRootId, "stats.bin", &err);
    ASSERT_NE(id, 0) << err;
    const std::string data = f.payload(32 * 1024, 92);
    ASSERT_TRUE(f.engine->write(id, 0, std::as_bytes(std::span(data)), &err)) << err;
    const auto pending1 = f.engine->stats();
    const auto pending2 = f.engine->stats();
    EXPECT_EQ(pending1.pendingBytes, data.size());
    EXPECT_EQ(pending2.pendingBytes, data.size());
    EXPECT_EQ(pending1.syncedBytes, 0u);

    ASSERT_TRUE(f.engine->seal(id, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(id, std::chrono::seconds(10)));
    const auto synced = f.engine->stats();
    EXPECT_EQ(synced.pendingBytes, 0u);
    EXPECT_EQ(synced.syncedBytes, data.size());

    std::vector<std::string> warnings;
    ASSERT_TRUE(f.engine->remove(id, &warnings, &err)) << err;
    const auto empty = f.engine->stats();
    EXPECT_EQ(empty.pendingBytes, 0u);
    EXPECT_EQ(empty.syncedBytes, 0u);
}

TEST(Vault, ArchiveRoundTripRejectsWrongPassphraseTamperAndAccount) {
    const std::string snapshot = R"({"v":1,"account":424242,"created_at":1,"nodes":[]})";
    nyxo::security::MasterKey key = nyxo::security::MasterKey::generate();
    std::vector<std::byte> archive;
    std::string err;
    ASSERT_TRUE(nyxo::vault::sealArchive(snapshot, key, 424242, "correct horse battery staple",
                                         archive, &err, 1000))
        << err;
    ASSERT_FALSE(archive.empty());

    nyxo::security::MasterKey opened;
    std::string json;
    nyxo::vault::ArchiveInfo info;
    ASSERT_TRUE(nyxo::vault::openArchive(archive, "correct horse battery staple", 424242, opened,
                                         json, &info, &err))
        << err;
    EXPECT_EQ(json, snapshot);
    EXPECT_EQ(opened.toHex(), key.toHex());
    EXPECT_EQ(info.accountId, 424242u);
    EXPECT_EQ(info.iterations, 1000u);
    opened.wipe();
    json.clear();

    // Wrong passphrase must fail and wipe any partial key.
    EXPECT_FALSE(nyxo::vault::openArchive(archive, "wrong passphrase", 424242, opened, json, &info,
                                          &err));
    EXPECT_TRUE(opened.isZero());

    // Wrong account must fail even with the right passphrase.
    EXPECT_FALSE(nyxo::vault::openArchive(archive, "correct horse battery staple", 999999, opened,
                                          json, &info, &err));
    EXPECT_TRUE(opened.isZero());

    // Flipping any byte of the wrapped key, snapshot ciphertext or header must
    // be detected by AES-GCM authentication.
    for (const std::size_t offset : {std::size_t{20}, std::size_t{50}, archive.size() - 20}) {
        auto tampered = archive;
        tampered[offset] = static_cast<std::byte>(std::to_integer<unsigned char>(tampered[offset]) ^ 0x01);
        EXPECT_FALSE(nyxo::vault::openArchive(tampered, "correct horse battery staple", 424242,
                                              opened, json, &info, &err))
            << "tampering at offset " << offset << " was accepted";
        EXPECT_TRUE(opened.isZero());
    }
    key.wipe();
}

TEST(Vault, BackupAndRestoreIntoFreshStoreRebuildsReadableFiles) {
    Fixture f;
    f.start(f.smallConfig());
    std::string err;
    const auto docs = f.engine->createDirectory(kRootId, "Documents", &err);
    ASSERT_NE(docs, 0) << err;
    const auto emptyDir = f.engine->createDirectory(docs, "Empty", &err);
    ASSERT_NE(emptyDir, 0) << err;
    const auto file = f.engine->createFile(docs, "photo.bin", &err);
    ASSERT_NE(file, 0) << err;
    const std::string data = f.payload(200 * 1024, 93);
    ASSERT_TRUE(f.engine->write(file, 0, std::as_bytes(std::span(data)), &err)) << err;
    ASSERT_TRUE(f.engine->seal(file, &err)) << err;
    ASSERT_TRUE(f.engine->waitForSync(file, std::chrono::seconds(10)));

    // An unsealed file has no remote copy; it must not be exported as if it did.
    const auto pending = f.engine->createFile(kRootId, "still-uploading.bin", &err);
    ASSERT_NE(pending, 0) << err;
    const std::string draft = "draft";
    ASSERT_TRUE(f.engine->write(pending, 0, std::as_bytes(std::span(draft)), &err));

    constexpr std::uint64_t kAccount = 5150;
    const std::string pass = "vault-passphrase-test";
    const auto work = f.dir / "vault-work";
    const auto backup = nyxo::vault::backupToTelegram(f.fake, f.store, f.key, kAccount, pass, work);
    ASSERT_TRUE(backup.ok) << backup.error;
    EXPECT_GT(backup.messageId, 0);
    EXPECT_EQ(backup.nodes, 3u);  // Documents, Empty and photo.bin; not the pending file
    EXPECT_FALSE(backup.caption.empty());
    EXPECT_EQ(backup.caption.rfind("NYXOVAULT1", 0), 0u);
    // The temporary encrypted archive is gone from disk.
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::is_empty(work, ec));

    // A second backup rotates the single snapshot and removes the older one.
    const auto second = nyxo::vault::backupToTelegram(f.fake, f.store, f.key, kAccount, pass, work);
    ASSERT_TRUE(second.ok) << second.error;
    EXPECT_GE(second.deletedOld, 1u);
    EXPECT_EQ(f.fake.findSavedDocuments("NYXOVAULT1", 20).size(), 1u);

    // Fresh device: empty metadata store, wrong passphrase is rejected before
    // anything is changed.
    const auto freshDb = f.dir / "fresh.db";
    MetadataStore fresh;
    ASSERT_TRUE(fresh.open(freshDb.string(), &err)) << err;
    auto wrong = nyxo::vault::restoreLatestVault(f.fake, fresh, kAccount, "not the passphrase");
    EXPECT_TRUE(wrong.found);
    EXPECT_FALSE(wrong.ok);
    EXPECT_TRUE(wrong.key.isZero());
    EXPECT_EQ(fresh.allNodes().size(), 1u);

    auto restored = nyxo::vault::restoreLatestVault(f.fake, fresh, kAccount, pass);
    ASSERT_TRUE(restored.ok) << restored.error;
    EXPECT_EQ(restored.key.toHex(), f.key.toHex());
    EXPECT_FALSE(restored.hadLocalNodes);
    EXPECT_EQ(restored.nodesRestored, 3u);

    // The tree and remote segment references are restored; the pending file is
    // absent by design.
    const auto rDocs = fresh.child(kRootId, "Documents");
    ASSERT_TRUE(rDocs.has_value());
    EXPECT_EQ(rDocs->type, NodeType::Directory);
    EXPECT_TRUE(fresh.child(rDocs->id, "Empty").has_value());
    EXPECT_FALSE(fresh.child(kRootId, "still-uploading.bin").has_value());
    const auto rFile = fresh.child(rDocs->id, "photo.bin");
    ASSERT_TRUE(rFile.has_value());
    EXPECT_EQ(rFile->sync, SyncState::Synced);
    EXPECT_EQ(rFile->size, data.size());
    EXPECT_EQ(rFile->hash, nyxo::security::sha256Hex(data));
    const auto segs = fresh.segments(rFile->id);
    ASSERT_EQ(segs.size(), 2u);
    for (const auto& seg : segs) {
        EXPECT_EQ(seg.state, SegmentState::Confirmed);
        EXPECT_FALSE(seg.remoteFileId.empty());
        EXPECT_TRUE(seg.stagingPath.empty());
    }

    // The restored index drives a real engine read against the same fake
    // Telegram, proving the file's bytes are actually reachable again.
    StorageEngine freshEngine(fresh, f.fake);
    auto cfg = f.smallConfig();
    cfg.ramCacheBytes = 0;  // force a remote fetch rather than a local cache hit
    ASSERT_TRUE(freshEngine.start(cfg, &err)) << err;
    EXPECT_EQ(readAll(freshEngine, rFile->id, 0, data.size()), data);
    freshEngine.stop();

    // Restoring the same snapshot again is a no-op merge: no duplicates, local
    // nodes win, and the root stays unique.
    auto again = nyxo::vault::restoreLatestVault(f.fake, fresh, kAccount, pass);
    ASSERT_TRUE(again.ok) << again.error;
    EXPECT_TRUE(again.hadLocalNodes);
    EXPECT_EQ(again.nodesRestored, 0u);
    EXPECT_EQ(fresh.allNodes().size(), 4u);
    EXPECT_EQ(fresh.children(kRootId).size(), 1u);
    restored.key.wipe();
    again.key.wipe();
    f.key.wipe();
}
