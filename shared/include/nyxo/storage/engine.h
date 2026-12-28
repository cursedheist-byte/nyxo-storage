#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nyxo/metadata/store.h"
#include "nyxo/security/crypto.h"
#include "nyxo/telegram/backend.h"

namespace nyxo::storage {

struct EngineConfig {
    // Staging area for pending writes and per-segment upload files. Lives on
    // the SSD cache location (not C: by default); never a hidden second copy.
    std::filesystem::path stagingDir;
    // Required. Every block written to a segment (and therefore sent to
    // Telegram) is encrypted with AES-256-GCM under this key. start() fails
    // when the key is all-zero. The key also decrypts previously uploaded
    // segments, so losing it makes remote data unreadable.
    security::MasterKey key{};
    std::uint64_t blockSize = 4ull * 1024 * 1024;        // integrity + cache granularity
    std::uint64_t segmentSize = 1900ull * 1024 * 1024;   // max bytes per Telegram object
    std::size_t uploadConcurrency = 2;
    std::size_t ramCacheBytes = 64ull * 1024 * 1024;
    int uploadRetries = 3;
    std::chrono::milliseconds uploadRetryDelay{500};
    // Telegram's 429 answers carry their own required wait (retry_after). That
    // wait is honoured exactly instead of uploadRetryDelay. A wait longer
    // than this is not slept through inside a worker, because a flood wait of
    // hours would stall the whole queue: the segment is failed with the
    // required delay in its message and retryFailed() re-queues it later.
    std::chrono::seconds maxServerRetryAfter{300};
    // A flood wait is not a transient transport failure, so it has its own
    // retry budget; spending the ordinary retry count on a 429 would fail a
    // save that Telegram is willing to accept a minute later.
    int rateLimitRetries = 5;
    bool autoRecover = true;
};

struct ReadResult {
    bool ok = false;
    std::size_t bytesRead = 0;
    bool integrityFailure = false;
    std::string error;
};

struct EngineStats {
    std::uint64_t pendingBytes = 0;
    std::uint64_t syncedBytes = 0;
    std::size_t queuedSegments = 0;
    std::size_t activeUploads = 0;
    std::size_t cacheBytes = 0;
    std::uint64_t cacheHits = 0;
    std::uint64_t cacheMisses = 0;
    // Most recent upload failure reported by the backend (empty when none).
    // Surfaced so a failed file is diagnosable instead of just "failed".
    std::string uploadError;
};

// StorageEngine
//
// Encryption at rest: every block written to a segment (and therefore every
// block uploaded to Telegram) is sealed with AES-256-GCM under
// EngineConfig::key, with a fresh random 96-bit nonce and AAD binding the node
// id, segment index, block index, file offset and plaintext length. Each block
// is stored as: "NXB1" (4) + nonce (12) + ciphertext + GCM tag (16). Only
// encrypted bytes are handed to Telegram; the remote object is always larger
// than the logical segment length by this per-block envelope.
//
// Not covered by this layer: unsealed pending .part files (plaintext until
// seal), the metadata database (names, sizes, hashes), and TDLib's own local
// cache/session database.
//
// Write path: bytes are appended at arbitrary offsets into a per-file staging
// part file (bounded by actual file size), then seal() hashes the plaintext in
// blocks, encrypts and writes the envelopes into remote-sized segment files,
// records chunks and segments in SQLite and queues asynchronous uploads. A
// file only becomes Synced after Telegram confirmed every segment; only then
// is the local staging released.
//
// Read path: a sealed file is read from its verified blocks. Remote blocks are
// fetched on demand (prefix download + readFile + AES-GCM open + SHA-256
// verification) and kept in a bounded LRU RAM cache. Nothing downloads a whole
// file up front.
//
// Known limitation (deliberate, tracked for the next phase): modifying,
// truncating or re-sealing a file that has already been sealed/synced is
// rejected rather than silently diverging from the remote copy.

// Bytes added around each plaintext block by the AES-GCM envelope.
inline constexpr std::size_t kBlockEnvelopeOverhead =
    4 + security::kGcmNonceSize + security::kGcmTagSize;

class StorageEngine {
public:
    StorageEngine(metadata::MetadataStore& store, telegram::TelegramBackend& backend);
    ~StorageEngine();
    StorageEngine(const StorageEngine&) = delete;
    StorageEngine& operator=(const StorageEngine&) = delete;

    bool start(const EngineConfig& config, std::string* error);
    // Stops worker threads. In-flight backend calls are allowed to return; any
    // segment not confirmed stays recorded as Pending/Uploading for recover().
    void stop();

    // ---- namespace -------------------------------------------------------
    std::int64_t createFile(std::int64_t parentId, std::string_view name, std::string* error);
    std::int64_t createDirectory(std::int64_t parentId, std::string_view name, std::string* error);

    // ---- data ------------------------------------------------------------
    bool write(std::int64_t nodeId, std::uint64_t offset, std::span<const std::byte> data,
               std::string* error);
    bool setEndOfFile(std::int64_t nodeId, std::uint64_t size, std::string* error);
    // Brings an already-uploaded file back into an editable state: its content
    // is materialised into a staging file and the node returns to LocalPending
    // so an ordinary editor can keep writing into it. Idempotent - a file that
    // is not Synced is left alone. Needed because Windows editors save in place
    // (SetFileSize + Write at offset 0 on the existing file), which used to be
    // refused once the file was Synced.
    bool reopenForEdit(std::int64_t nodeId, std::string* error);
    // Truncates a file that is about to be overwritten by a new copy. Unlike
    // setEndOfFile it accepts an already-Synced file: it discards the old
    // segment records (and their staged objects) and puts the node back into
    // LocalPending so the replacement bytes are staged and uploaded normally.
    // Windows uses FILE_OVERWRITE for every "copy over an existing file", so
    // without this the second write to any uploaded path failed with
    // STATUS_ACCESS_DENIED and the copy stopped early.
    bool truncateForOverwrite(std::int64_t nodeId, std::uint64_t size, std::string* error);
    // Flushes the current staging content into segments and queues uploads.
    bool seal(std::int64_t nodeId, std::string* error);
    ReadResult read(std::int64_t nodeId, std::uint64_t offset, std::span<std::byte> buffer);

    // Waits until the file is Synced or Failed (or timeout). True only if Synced.
    bool waitForSync(std::int64_t nodeId, std::chrono::milliseconds timeout);
    // Re-queues interrupted uploads after a restart. Returns re-queued segments.
    std::size_t recover(std::string* error);
    // Re-queues segments that previously exhausted their retries (network drop,
    // machine offline). Staged bytes are never discarded, so nothing is lost.
    std::size_t retryFailed(std::string* error);

    // Deletes local staging and metadata, and best-effort deletes remote
    // messages. Remote cleanup failures are reported as warnings, not hidden.
    bool remove(std::int64_t nodeId, std::vector<std::string>* warnings, std::string* error);

    void setProgressCallback(std::function<void(const telegram::TransferProgress&)> callback);
    EngineStats stats() const;

private:
    struct Entry {
        std::mutex mu;
        // Serializes the upload worker with a content transition (reopen, seal,
        // overwrite) for this node. The worker reads a staging file while it
        // uploads; a save that re-stages the file must wait for that read to
        // finish instead of deleting the file underneath it, which surfaced as
        // a random "I/O device error" on the seventh consecutive in-place save.
        std::mutex transitionMu;
        std::fstream part;
        bool partOpen = false;
        bool sealed = false;
    };
    struct CacheItem {
        std::shared_ptr<const std::vector<std::byte>> data;
        std::list<std::string>::iterator lru;
    };
    struct Job {
        std::int64_t nodeId = 0;
        std::uint32_t segmentIndex = 0;
        // The generation the segments were sealed from. An upload that finishes
        // after the file was saved again must not confirm the old generation's
        // segments or mark the new content Synced.
        std::uint64_t generation = 0;
    };

    std::shared_ptr<Entry> entryFor(std::int64_t nodeId);
    std::shared_ptr<Entry> findEntry(std::int64_t nodeId);
    std::filesystem::path partPath(std::int64_t nodeId) const;
    std::filesystem::path segmentPath(std::int64_t nodeId, std::uint32_t index) const;

    bool readPartLocked(Entry& entry, std::int64_t nodeId, std::uint64_t offset,
                        std::span<std::byte> buffer, ReadResult* out);
    // True when the file's content lives in sealed segments (or its entry is
    // sealed), so a Write/SetFileSize must re-stage it before it can be edited.
    // Covers Synced, Uploading and Failed: any of them has segment records that
    // the staging file no longer backs.
    bool needsReopen(const metadata::Node& node, std::int64_t nodeId) const;
    bool readRemoteRange(const metadata::Node& node, const metadata::Segment& seg,
                         std::uint64_t filePos, std::size_t length, std::span<std::byte> out,
                         ReadResult* result);
    bool readLocalSegmentRange(const metadata::Segment& seg, std::uint64_t filePos,
                               std::size_t length, std::span<std::byte> out, ReadResult* result);
    bool decryptBlock(std::string_view rawEnvelope, const metadata::Segment& seg,
                      const metadata::ChunkRecord& chunk, std::vector<std::byte>& plaintext,
                      ReadResult* result) const;
    bool fetchBlock(const metadata::Segment& seg, const metadata::ChunkRecord& chunk,
                    std::shared_ptr<const std::vector<std::byte>>& data, ReadResult* result);

    void enqueue(const Job& job);
    // True when the node's generation still equals `generation`, i.e. the
    // content being confirmed belongs to the current edit and not to a
    // generation that has since been replaced by an in-place save.
    bool generationCurrent(std::int64_t nodeId, std::uint64_t generation);
    void workerLoop();
    // Sleeps for `delay`, returning early with false when the engine is
    // stopping. Used instead of a bare sleep so a shutdown or a flood wait does
    // not keep stop() blocked for the whole interval.
    bool sleepUnlessStopping(std::chrono::milliseconds delay);
    void processJob(const Job& job);
    bool finishSegment(const metadata::Segment& seg, const telegram::UploadResult& up,
                       std::uint64_t generation);
    void notifySync();

    // cache helpers (caller holds cacheMu_)
    std::shared_ptr<const std::vector<std::byte>> cacheGetLocked(const std::string& key);
    void cachePutLocked(const std::string& key, std::shared_ptr<const std::vector<std::byte>> data);

    metadata::MetadataStore& store_;
    telegram::TelegramBackend& backend_;
    EngineConfig config_;
    bool started_ = false;

    mutable std::mutex mu_;
    std::condition_variable queueCv_;
    std::condition_variable syncCv_;
    std::deque<Job> queue_;
    std::unordered_map<std::int64_t, std::shared_ptr<Entry>> entries_;
    std::unordered_map<std::string, std::uint64_t> knownPrefix_;
    std::vector<std::thread> workers_;
    bool running_ = false;
    std::size_t activeUploads_ = 0;
    // Jobs popped off queue_ but not finished yet, counted per node, so
    // waitForSync can tell "failed and idle" from "failed but a worker is
    // already retrying it behind an empty queue".
    std::unordered_map<std::int64_t, std::size_t> activeJobsByNode_;
    std::function<void(const telegram::TransferProgress&)> progressCallback_;
    std::string lastError_;

    mutable std::mutex cacheMu_;
    std::list<std::string> lru_;
    std::map<std::string, CacheItem> cache_;
    std::size_t cacheBytes_ = 0;
    std::uint64_t cacheHits_ = 0;
    std::uint64_t cacheMisses_ = 0;
    std::size_t cacheCapacity_ = 0;

    // Cached store aggregates keyed by MetadataStore::mutationVersion().
    mutable std::mutex statsMu_;
    mutable std::uint64_t statsVersion_ = 0;
    mutable bool statsValid_ = false;
    mutable std::uint64_t cachedPendingBytes_ = 0;
    mutable std::uint64_t cachedSyncedBytes_ = 0;
};

}  // namespace nyxo::storage
