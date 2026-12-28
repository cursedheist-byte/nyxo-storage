#include "nyxo/storage/engine.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <limits>
#include <system_error>
#include <utility>

#include "nyxo/security/hash.h"
#include "nyxo/storage/chunker.h"

namespace nyxo::storage {
namespace {

using metadata::ChunkRecord;
using metadata::ChunkState;
using metadata::Node;
using metadata::NodeType;
using metadata::Segment;
using metadata::SegmentState;
using metadata::SyncState;

// Every block starts with this magic. It lets a read reject an object that is
// not ours before touching the cipher, and it is covered by nothing (the AAD
// that authenticates the block is separate).
constexpr std::string_view kEnvelopeMagic = "NXB1";

constexpr std::string_view kAadPrefix = "NYXO-BLK1";

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void setError(std::string* error, std::string_view message) {
    if (error) *error = std::string(message);
}

void appendLe(std::vector<std::byte>& out, std::uint64_t value, std::size_t bytes) {
    for (std::size_t i = 0; i < bytes; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }
}

// Additional authenticated data for one block. Binding the node, segment, block
// and file offset means a ciphertext block cannot be moved to another file,
// another segment or another position and still authenticate.
std::vector<std::byte> blockAad(std::int64_t nodeId, std::uint32_t segmentIndex,
                                std::uint32_t blockIndex, std::uint64_t fileOffset,
                                std::uint32_t length) {
    std::vector<std::byte> aad;
    aad.reserve(kAadPrefix.size() + 8 + 4 + 4 + 8 + 4);
    for (const char c : kAadPrefix) aad.push_back(static_cast<std::byte>(c));
    appendLe(aad, static_cast<std::uint64_t>(nodeId), 8);
    appendLe(aad, segmentIndex, 4);
    appendLe(aad, blockIndex, 4);
    appendLe(aad, fileOffset, 8);
    appendLe(aad, length, 4);
    return aad;
}

std::uint64_t roundUp(std::uint64_t value, std::uint64_t alignment) {
    if (alignment == 0) return value;
    const std::uint64_t remainder = value % alignment;
    return remainder == 0 ? value : value + (alignment - remainder);
}

}  // namespace

// ---------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------
StorageEngine::StorageEngine(metadata::MetadataStore& store, telegram::TelegramBackend& backend)
    : store_(store), backend_(backend) {}

StorageEngine::~StorageEngine() { stop(); }

bool StorageEngine::start(const EngineConfig& config, std::string* error) {
    if (started_) {
        setError(error, "engine already started");
        return false;
    }
    if (config.stagingDir.empty()) {
        setError(error, "staging directory is required");
        return false;
    }
    if (config.key.isZero()) {
        setError(error, "a non-zero master key is required");
        return false;
    }
    if (!isValidBlockSize(config.blockSize)) {
        setError(error, std::format("invalid block size {} (expected a multiple of {} between {} and {})",
                                   config.blockSize, kRemoteAlignment, kMinBlockSize, kMaxBlockSize));
        return false;
    }
    if (config.segmentSize < config.blockSize) {
        setError(error, std::format("segment size {} is smaller than block size {}", config.segmentSize,
                                   config.blockSize));
        return false;
    }
    if (config.uploadConcurrency == 0) {
        setError(error, "upload concurrency must be at least 1");
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(config.stagingDir, ec);
    if (!std::filesystem::is_directory(config.stagingDir)) {
        setError(error, "staging directory cannot be created");
        return false;
    }

    config_ = config;
    cacheCapacity_ = config.ramCacheBytes;
    lastError_.clear();
    {
        // A fresh session must not trust a "this prefix is already downloaded"
        // note: TDLib's own file cache may have been cleared between runs.
        std::lock_guard lock(cacheMu_);
        knownPrefix_.clear();
    }

    {
        std::lock_guard lock(mu_);
        running_ = true;
    }
    workers_.reserve(config_.uploadConcurrency);
    for (std::size_t i = 0; i < config_.uploadConcurrency; ++i) {
        workers_.emplace_back([this] { workerLoop(); });
    }
    started_ = true;

    if (config_.autoRecover) {
        std::string recoverError;
        (void)recover(&recoverError);
    }
    return true;
}

void StorageEngine::stop() {
    if (!started_) return;
    {
        std::lock_guard lock(mu_);
        running_ = false;
    }
    queueCv_.notify_all();
    for (auto& worker : workers_) {
        if (worker.joinable()) worker.join();
    }
    workers_.clear();

    std::vector<std::shared_ptr<Entry>> entries;
    {
        std::lock_guard lock(mu_);
        for (auto& [id, entry] : entries_) entries.push_back(entry);
        entries_.clear();
        queue_.clear();
    }
    for (auto& entry : entries) {
        std::lock_guard lock(entry->mu);
        if (entry->partOpen) {
            entry->part.flush();
            entry->part.close();
            entry->partOpen = false;
        }
    }
    started_ = false;
}

// ---------------------------------------------------------------------------
// namespace
// ---------------------------------------------------------------------------
std::int64_t StorageEngine::createFile(std::int64_t parentId, std::string_view name,
                                       std::string* error) {
    Node node;
    node.parentId = parentId;
    node.name = std::string(name);
    node.type = NodeType::File;
    node.size = 0;
    node.attributes = metadata::kAttrArchive;
    node.createdAt = nowMs();
    node.modifiedAt = node.createdAt;
    node.accessedAt = node.createdAt;
    node.sync = SyncState::LocalPending;
    node.generation = 1;
    return store_.insertNode(node, error);
}

std::int64_t StorageEngine::createDirectory(std::int64_t parentId, std::string_view name,
                                            std::string* error) {
    Node node;
    node.parentId = parentId;
    node.name = std::string(name);
    node.type = NodeType::Directory;
    node.size = 0;
    node.attributes = metadata::kAttrDirectory;
    node.createdAt = nowMs();
    node.modifiedAt = node.createdAt;
    node.accessedAt = node.createdAt;
    node.sync = SyncState::LocalPending;
    node.generation = 1;
    return store_.insertNode(node, error);
}

// ---------------------------------------------------------------------------
// staging entry bookkeeping
// ---------------------------------------------------------------------------
std::filesystem::path StorageEngine::partPath(std::int64_t nodeId) const {
    return config_.stagingDir / ("node-" + std::to_string(nodeId) + ".part");
}

std::filesystem::path StorageEngine::segmentPath(std::int64_t nodeId, std::uint32_t index) const {
    return config_.stagingDir / ("node-" + std::to_string(nodeId) + ".seg" +
                                 std::to_string(index));
}

std::shared_ptr<StorageEngine::Entry> StorageEngine::entryFor(std::int64_t nodeId) {
    {
        std::lock_guard lock(mu_);
        if (const auto it = entries_.find(nodeId); it != entries_.end()) return it->second;
    }
    auto entry = std::make_shared<Entry>();
    // The part file holds the not-yet-sealed bytes. It is created empty so a
    // fresh file can be extended with SetFileSize before anything is written.
    std::error_code ec;
    if (!std::filesystem::exists(partPath(nodeId), ec)) {
        std::ofstream create(partPath(nodeId), std::ios::binary | std::ios::app);
    }
    std::lock_guard lock(mu_);
    const auto [it, inserted] = entries_.emplace(nodeId, entry);
    return inserted ? entry : it->second;
}

std::shared_ptr<StorageEngine::Entry> StorageEngine::findEntry(std::int64_t nodeId) {
    std::lock_guard lock(mu_);
    const auto it = entries_.find(nodeId);
    return it == entries_.end() ? nullptr : it->second;
}

// ---------------------------------------------------------------------------
// write path
// ---------------------------------------------------------------------------
bool StorageEngine::write(std::int64_t nodeId, std::uint64_t offset,
                          std::span<const std::byte> data, std::string* error) {
    auto node = store_.node(nodeId);
    if (!node) {
        setError(error, "no such file");
        return false;
    }
    if (node->type != NodeType::File) {
        setError(error, "not a file");
        return false;
    }
    if (data.empty()) return true;

    // A file whose content lives in sealed segments must be brought back into a
    // staging file before it can be edited, or the new bytes would be written
    // into an empty part file while reads still went to the old segments.
    if (needsReopen(*node, nodeId)) {
        if (!reopenForEdit(nodeId, error)) return false;
        node = store_.node(nodeId);
        if (!node) {
            setError(error, "no such file");
            return false;
        }
    }

    auto entry = entryFor(nodeId);
    std::lock_guard lock(entry->mu);
    if (!entry->partOpen) {
        entry->part.open(partPath(nodeId), std::ios::in | std::ios::out | std::ios::binary);
        entry->partOpen = entry->part.is_open();
        if (!entry->partOpen) {
            setError(error, "cannot open staging file for writing");
            return false;
        }
    }
    entry->part.clear();
    entry->part.seekp(static_cast<std::streamoff>(offset));
    entry->part.write(reinterpret_cast<const char*>(data.data()),
                      static_cast<std::streamsize>(data.size()));
    // No flush() per write: a streamed copy issues hundreds of 4 MiB writes and
    // each flush is a synchronous syscall. Readers go through the same
    // fstream and seekg (which flushes the output buffer), and seal() closes
    // the handle before re-reading the file, so buffered bytes are never lost.
    if (!entry->part) {
        setError(error, "staging write failed");
        return false;
    }

    // Only an explicit SetFileSize may shrink a file. A write always extends to
    // at least the end of the bytes it carries; it never truncates the tail.
    const std::uint64_t newSize = std::max<std::uint64_t>(node->size, offset + data.size());
    const bool sizeChanged = newSize != node->size;
    const bool stateChanged = node->sync != SyncState::LocalPending || !node->hash.empty();
    node->size = newSize;
    node->sync = SyncState::LocalPending;
    node->hash.clear();
    node->modifiedAt = nowMs();
    // SQLite runs with synchronous=FULL, so every updateNode commit is a real
    // disk flush. Overwriting an already-pending range at the same size (which
    // is what a streamed copy or an editor saving in place does for most
    // chunks) changes nothing the database needs to know yet; the row is
    // written when the size changes, a sealed file becomes pending again, or
    // seal() runs. The in-memory size stays authoritative for reads below.
    if (sizeChanged || stateChanged) {
        if (!store_.updateNode(*node, error)) return false;
    }
    return true;
}

bool StorageEngine::setEndOfFile(std::int64_t nodeId, std::uint64_t size, std::string* error) {
    auto node = store_.node(nodeId);
    if (!node) {
        setError(error, "no such file");
        return false;
    }
    if (node->type != NodeType::File) {
        setError(error, "not a file");
        return false;
    }
    if (needsReopen(*node, nodeId)) {
        if (!reopenForEdit(nodeId, error)) return false;
        node = store_.node(nodeId);
        if (!node) {
            setError(error, "no such file");
            return false;
        }
    }

    auto entry = entryFor(nodeId);
    std::lock_guard lock(entry->mu);
    // resize_file needs the handle closed on Windows.
    if (entry->partOpen) {
        entry->part.flush();
        entry->part.close();
        entry->partOpen = false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(partPath(nodeId), ec)) {
        std::ofstream create(partPath(nodeId), std::ios::binary | std::ios::app);
    }
    if (size != node->size) std::filesystem::resize_file(partPath(nodeId), size, ec);
    if (ec) {
        setError(error, "cannot resize staging file: " + ec.message());
        return false;
    }

    node->size = size;
    node->sync = SyncState::LocalPending;
    node->hash.clear();
    node->modifiedAt = nowMs();
    if (!store_.updateNode(*node, error)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// reopening a synchronized file for in-place editing
// ---------------------------------------------------------------------------
bool StorageEngine::needsReopen(const metadata::Node& node, std::int64_t nodeId) const {
    // Content that lives in segments is no longer backed by the part file, so
    // the first write has to materialise it again. Checking the segment records
    // (not only the sync state) also catches a sealed file whose upload has not
    // finished, and a failed upload whose bytes are still staged as segments.
    if (!store_.segments(nodeId).empty()) return true;
    switch (node.sync) {
        case SyncState::Synced:
        case SyncState::Uploading:
        case SyncState::Failed:
        case SyncState::RecoveryRequired:
            return true;
        default:
            return false;
    }
}

bool StorageEngine::reopenForEdit(std::int64_t nodeId, std::string* error) {
    auto node = store_.node(nodeId);
    if (!node) {
        setError(error, "no such file");
        return false;
    }
    if (node->type != NodeType::File) {
        setError(error, "not a file");
        return false;
    }
    if (!needsReopen(*node, nodeId)) return true;

    // Wait for any in-flight upload of this node before its staging files are
    // dropped; otherwise the worker would fail with an I/O error mid-save.
    const auto gate = entryFor(nodeId);
    std::lock_guard transition(gate->transitionMu);

    // Recover the bytes that are about to be discarded. Windows editors save by
    // truncating first (SetEndOfFile(0)) and only then writing, so by the time
    // we get here node->size is already 0 while the real content still lives in
    // the segment records. The recovery therefore has to be driven by those
    // records, not by node->size.
    const auto oldSegments = store_.segments(nodeId);
    std::uint64_t contentSize = 0;
    for (const auto& seg : oldSegments) {
        contentSize = std::max(contentSize, seg.fileOffset + seg.length);
    }
    std::vector<std::byte> content(static_cast<std::size_t>(contentSize));
    if (!content.empty()) {
        ReadResult rr;
        std::uint64_t pos = 0;
        while (pos < contentSize) {
            const metadata::Segment* seg = nullptr;
            for (const auto& candidate : oldSegments) {
                if (pos >= candidate.fileOffset &&
                    pos < candidate.fileOffset + candidate.length) {
                    seg = &candidate;
                    break;
                }
            }
            if (seg == nullptr) break;
            const std::uint64_t segEnd = std::min(contentSize, seg->fileOffset + seg->length);
            const std::size_t chunk = static_cast<std::size_t>(segEnd - pos);
            auto slice = std::span<std::byte>(content).subspan(static_cast<std::size_t>(pos), chunk);
            const bool ok = (seg->state == SegmentState::Confirmed && !seg->remoteFileId.empty())
                                ? readRemoteRange(*node, *seg, pos, chunk, slice, &rr)
                                : readLocalSegmentRange(*seg, pos, chunk, slice, &rr);
            if (!ok) {
                setError(error, rr.error);
                return false;
            }
            pos = segEnd;
        }
        if (pos != contentSize) {
            setError(error, "cannot re-stage the whole file");
            return false;
        }
    }

    // Drop the old remote objects and their segment records: they describe the
    // previous generation and must not be served for the new one.
    for (const auto& seg : store_.segments(nodeId)) {
        if (seg.state == SegmentState::Confirmed && seg.remoteMessageId != 0) {
            std::string ignored;
            (void)backend_.deleteRemote(seg.remoteChatId, seg.remoteMessageId, &ignored);
        }
        if (!seg.stagingPath.empty()) {
            std::error_code ec;
            std::filesystem::remove(seg.stagingPath, ec);
        }
    }
    {
        std::lock_guard lock(mu_);
        for (auto it = queue_.begin(); it != queue_.end();) {
            it = (it->nodeId == nodeId) ? queue_.erase(it) : std::next(it);
        }
    }
    std::string deleteError;
    if (!store_.deleteSegments(nodeId, &deleteError)) {
        setError(error, deleteError);
        return false;
    }

    auto entry = entryFor(nodeId);
    std::lock_guard lock(entry->mu);
    if (entry->partOpen) {
        entry->part.flush();
        entry->part.close();
        entry->partOpen = false;
    }
    entry->sealed = false;
    {
        std::ofstream truncate(partPath(nodeId), std::ios::binary | std::ios::trunc);
    }
    if (!content.empty()) {
        std::ofstream out(partPath(nodeId), std::ios::binary | std::ios::app);
        out.write(reinterpret_cast<const char*>(content.data()),
                  static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            setError(error, "cannot re-stage file content");
            return false;
        }
    }

    // The caller truncated the file before asking for an edit (that is how
    // Windows editors save), so node->size no longer describes the content we
    // just recovered. Put the real length back, otherwise the next resize would
    // drop bytes that the caller never asked to remove.
    if (contentSize > node->size) node->size = contentSize;

    node->sync = SyncState::LocalPending;
    node->generation += 1;
    node->hash.clear();
    node->modifiedAt = nowMs();
    if (!store_.updateNode(*node, error)) return false;
    return true;
}

bool StorageEngine::truncateForOverwrite(std::int64_t nodeId, std::uint64_t size,
                                         std::string* error) {
    auto node = store_.node(nodeId);
    if (!node) {
        setError(error, "no such file");
        return false;
    }
    if (node->type != NodeType::File) {
        setError(error, "not a file");
        return false;
    }

    // Best effort remote cleanup: the old objects are unreachable either way,
    // and a deletion failure must not block replacing the user's file.
    const auto gate = entryFor(nodeId);
    std::lock_guard transition(gate->transitionMu);

    for (const auto& seg : store_.segments(nodeId)) {
        if (seg.state == SegmentState::Confirmed && seg.remoteMessageId != 0) {
            std::string ignored;
            (void)backend_.deleteRemote(seg.remoteChatId, seg.remoteMessageId, &ignored);
        }
        if (!seg.stagingPath.empty()) {
            std::error_code ec;
            std::filesystem::remove(seg.stagingPath, ec);
        }
    }
    {
        std::lock_guard lock(mu_);
        for (auto it = queue_.begin(); it != queue_.end();) {
            it = (it->nodeId == nodeId) ? queue_.erase(it) : std::next(it);
        }
    }
    std::string deleteError;
    if (!store_.deleteSegments(nodeId, &deleteError)) {
        setError(error, deleteError);
        return false;
    }

    auto entry = entryFor(nodeId);
    std::lock_guard lock(entry->mu);
    if (entry->partOpen) {
        entry->part.flush();
        entry->part.close();
        entry->partOpen = false;
    }
    entry->sealed = false;
    {
        std::ofstream truncate(partPath(nodeId), std::ios::binary | std::ios::trunc);
    }
    std::error_code ec;
    if (size != 0) std::filesystem::resize_file(partPath(nodeId), size, ec);
    if (ec) {
        setError(error, "cannot prepare staging file: " + ec.message());
        return false;
    }

    node->size = size;

    node->sync = SyncState::LocalPending;
    node->generation += 1;
    node->hash.clear();
    node->modifiedAt = nowMs();
    if (!store_.updateNode(*node, error)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// seal: turn staged plaintext into encrypted segment objects
// ---------------------------------------------------------------------------
bool StorageEngine::seal(std::int64_t nodeId, std::string* error) {
    auto node = store_.node(nodeId);
    if (!node) {
        setError(error, "no such file");
        return false;
    }
    if (node->type != NodeType::File) {
        setError(error, "not a file");
        return false;
    }

    // Cached blocks are keyed by node/segment/block, which is only unique while
    // the content does not change. Sealing a new generation reuses those keys,
    // so the previous generation's decrypted blocks must not stay in RAM or
    // reads would return the old bytes.
    {
        const std::string prefix = std::to_string(nodeId) + ':';
        std::lock_guard lock(cacheMu_);
        for (auto it = cache_.begin(); it != cache_.end();) {
            if (it->first.rfind(prefix, 0) == 0) {
                cacheBytes_ -= it->second.data->size();
                lru_.erase(it->second.lru);
                it = cache_.erase(it);
            } else {
                ++it;
            }
        }
    }

    const auto entry = entryFor(nodeId);
    // Serialize with the upload worker: it reads segment files, seal rewrites
    // them, and the two must not overlap.
    std::lock_guard transition(entry->transitionMu);
    {
        std::lock_guard lock(entry->mu);
        if (entry->partOpen) {
            entry->part.flush();
            entry->part.close();
            entry->partOpen = false;
        }
    }

    const auto part = partPath(nodeId);
    std::error_code ec;
    const std::uint64_t fileSize = std::filesystem::exists(part, ec)
                                       ? std::filesystem::file_size(part, ec)
                                       : 0;
    if (ec) {
        setError(error, "cannot stat staging file: " + ec.message());
        return false;
    }

    if (fileSize == 0) {
        // Nothing staged. That means one of two very different things, and
        // conflating them destroyed every synced file the moment anything
        // reopened it:
        //   * a genuinely empty file, which has no segments -> size 0, Synced;
        //   * an already sealed file whose content lives in segments and whose
        //     staging file was removed after upload. seal() is called on every
        //     close, so zeroing here turned a 289 KB .exe into a 0-byte file
        //     just by opening and closing it for reading.
        auto existing = store_.segments(nodeId);
        const bool hasContent = !existing.empty();
        if (hasContent) {
            bool unsettled = false;
            for (const auto& seg : existing) {
                if (seg.state != SegmentState::Confirmed) unsettled = true;
            }
            if (!unsettled) {
                // Content is already remote: leave the file exactly as it is.
                if (node->sync != SyncState::Synced) {
                    node->sync = SyncState::Synced;
                    if (!store_.updateNode(*node, error)) return false;
                }
                notifySync();
                return true;
            }
            // Segments still uploading: not an error, just not finished yet.
            return true;
        }

        // An empty file has no remote object; it is synchronized by definition.
        std::string deleteError;
        (void)store_.deleteSegments(nodeId, &deleteError);
        node->size = 0;
        node->hash = security::sha256Hex(std::string_view{});
        node->sync = SyncState::Synced;
        node->modifiedAt = nowMs();
        if (!store_.updateNode(*node, error)) return false;
        std::filesystem::remove(part, ec);
        notifySync();
        return true;
    }

    std::ifstream in(part, std::ios::binary);
    if (!in) {
        setError(error, "cannot open staging file for sealing");
        return false;
    }

    // Any previous generation's records are replaced wholesale.
    std::string deleteError;
    if (!store_.deleteSegments(nodeId, &deleteError)) {
        setError(error, deleteError);
        return false;
    }

    const std::uint64_t generation = node->generation;
    security::Sha256 wholeHash;

    // The plaintext is processed one block at a time, never one segment at a
    // time. A segment is 1900 MiB by default, so buffering a whole segment
    // would make every seal() call -- that is, every close of every written
    // file -- reserve 1.9 GB of RAM. Two large files closing at once, or a PC
    // with 8 GB, would fail the allocation, and an uncaught std::bad_alloc
    // would take the whole app down. 4 MiB at a time is bounded and enough.
    std::vector<std::byte> blockPlain(static_cast<std::size_t>(config_.blockSize));
    std::vector<std::byte> envelope;
    std::array<std::uint8_t, security::kGcmNonceSize> nonce{};
    std::uint32_t segmentIndex = 0;
    std::uint64_t fileOffset = 0;

    while (fileOffset < fileSize) {
        const std::size_t segLength =
            static_cast<std::size_t>(std::min(config_.segmentSize, fileSize - fileOffset));

        const auto segFile = segmentPath(nodeId, segmentIndex);
        std::ofstream segOut(segFile, std::ios::binary | std::ios::trunc);
        if (!segOut) {
            setError(error, "cannot create segment file");
            return false;
        }

        // The segment hash covers the plaintext, so it is folded in block by
        // block as well; the file is read exactly once either way.
        security::Sha256 segHash;
        std::vector<ChunkRecord> chunks;
        std::size_t blockOffset = 0;
        std::uint32_t blockIndex = 0;
        while (blockOffset < segLength) {
            const std::size_t blockLength =
                static_cast<std::size_t>(std::min<std::uint64_t>(config_.blockSize,
                                                                 segLength - blockOffset));
            in.read(reinterpret_cast<char*>(blockPlain.data()),
                    static_cast<std::streamsize>(blockLength));
            if (static_cast<std::size_t>(in.gcount()) != blockLength) {
                setError(error, "staging file ended early while sealing");
                return false;
            }
            const auto blockSpan =
                std::span<const std::byte>(blockPlain.data(), blockLength);
            wholeHash.update(blockSpan);
            segHash.update(blockSpan);

            std::string nonceError;
            if (!security::randomBytes(std::span<std::uint8_t>(nonce), &nonceError)) {
                setError(error, nonceError.empty() ? "cannot generate a nonce" : nonceError);
                return false;
            }
            const std::uint64_t blockFileOffset = fileOffset + blockOffset;
            const auto aad =
                blockAad(nodeId, segmentIndex, blockIndex, blockFileOffset,
                         static_cast<std::uint32_t>(blockLength));
            envelope.clear();
            std::string sealError;
            if (!security::aesGcmSeal(config_.key, std::span<const std::uint8_t>(nonce), aad,
                                       blockSpan, envelope, &sealError)) {
                setError(error, sealError.empty() ? "block encryption failed" : sealError);
                return false;
            }

            segOut.write(kEnvelopeMagic.data(),
                         static_cast<std::streamsize>(kEnvelopeMagic.size()));
            segOut.write(reinterpret_cast<const char*>(nonce.data()),
                         static_cast<std::streamsize>(nonce.size()));
            segOut.write(reinterpret_cast<const char*>(envelope.data()),
                         static_cast<std::streamsize>(envelope.size()));

            ChunkRecord chunk;
            chunk.nodeId = nodeId;
            chunk.segmentIndex = segmentIndex;
            chunk.blockIndex = blockIndex;
            chunk.fileOffset = blockFileOffset;
            chunk.length = static_cast<std::uint32_t>(blockLength);
            chunk.sha256 = security::sha256Hex(blockSpan);
            chunk.state = ChunkState::Verified;
            chunks.push_back(std::move(chunk));

            blockOffset += blockLength;
            ++blockIndex;
        }
        segOut.flush();
        if (!segOut) {
            setError(error, "cannot write segment file");
            return false;
        }

        Segment seg;
        seg.nodeId = nodeId;
        seg.index = segmentIndex;
        seg.fileOffset = fileOffset;
        seg.length = segLength;
        seg.state = SegmentState::Pending;
        seg.uploadedBytes = 0;
        seg.sha256 = segHash.finishHex();
        seg.stagingPath = segFile.string();
        // One transaction per segment: with synchronous=FULL every autocommit
        // of a block row would flush the journal, so a 1.9 GB segment with
        // 475 blocks used to cost 475 fsyncs at close time on Android. The
        // rows are still durable before any upload job is queued; the commit
        // is simply batched. runInTransaction keeps the store lock for the
        // whole batch so another worker's write cannot land inside it.
        std::string segError;
        const bool stored = store_.runInTransaction(
            [&] {
                if (!store_.upsertSegment(seg, &segError)) return false;
                for (const auto& chunk : chunks) {
                    if (!store_.upsertChunk(chunk, &segError)) return false;
                }
                return true;
            },
            &segError);
        if (!stored) {
            setError(error, segError.empty() ? "cannot record segment metadata" : segError);
            return false;
        }

        fileOffset += segLength;
        ++segmentIndex;
    }

    // Every segment is staged; the node is not synchronized until Telegram
    // confirms each one.
    node->size = fileSize;
    node->hash = wholeHash.finishHex();
    node->sync = SyncState::Uploading;
    node->modifiedAt = nowMs();
    if (!store_.updateNode(*node, error)) return false;

    // The plaintext part file is no longer needed: the encrypted segment files
    // are the local copy until confirmation.
    in.close();
    std::filesystem::remove(part, ec);
    {
        std::lock_guard lock(entry->mu);
        entry->sealed = true;
    }

    for (std::uint32_t index = 0; index < segmentIndex; ++index) {
        Job job;
        job.nodeId = nodeId;
        job.segmentIndex = index;
        job.generation = generation;
        enqueue(job);
    }
    notifySync();
    return true;
}

// ---------------------------------------------------------------------------
// read path
// ---------------------------------------------------------------------------
bool StorageEngine::readPartLocked(Entry& entry, std::int64_t nodeId, std::uint64_t offset,
                                   std::span<std::byte> buffer, ReadResult* out) {
    out->ok = false;
    out->bytesRead = 0;
    if (!entry.partOpen) {
        entry.part.open(partPath(nodeId), std::ios::in | std::ios::out | std::ios::binary);
        entry.partOpen = entry.part.is_open();
        if (!entry.partOpen) {
            entry.part.clear();
            entry.part.open(partPath(nodeId), std::ios::in | std::ios::binary);
            entry.partOpen = entry.part.is_open();
        }
        if (!entry.partOpen) {
            out->error = "cannot open staging file for reading";
            return false;
        }
    }
    entry.part.clear();
    entry.part.seekg(static_cast<std::streamoff>(offset));
    entry.part.read(reinterpret_cast<char*>(buffer.data()),
                    static_cast<std::streamsize>(buffer.size()));
    out->bytesRead = static_cast<std::size_t>(entry.part.gcount());
    out->ok = true;
    return true;
}

bool StorageEngine::decryptBlock(std::string_view rawEnvelope, const metadata::Segment& seg,
                                 const metadata::ChunkRecord& chunk,
                                 std::vector<std::byte>& plaintext, ReadResult* result) const {
    (void)seg;
    const std::size_t expected = static_cast<std::size_t>(chunk.length) + kBlockEnvelopeOverhead;
    if (rawEnvelope.size() != expected) {
        result->ok = false;
        result->integrityFailure = true;
        result->error = std::format("block integrity check failed: envelope is {} bytes, expected {}",
                                    rawEnvelope.size(), expected);
        return false;
    }
    if (rawEnvelope.substr(0, kEnvelopeMagic.size()) != kEnvelopeMagic) {
        result->ok = false;
        result->integrityFailure = true;
        result->error = "block integrity check failed: bad envelope magic";
        return false;
    }

    const auto* bytes = reinterpret_cast<const std::uint8_t*>(rawEnvelope.data());
    const std::span<const std::uint8_t> nonce(bytes + kEnvelopeMagic.size(),
                                              security::kGcmNonceSize);
    const auto* ctBegin = reinterpret_cast<const std::byte*>(
        rawEnvelope.data() + kEnvelopeMagic.size() + security::kGcmNonceSize);
    const std::span<const std::byte> ciphertextWithTag(
        ctBegin, rawEnvelope.size() - kEnvelopeMagic.size() - security::kGcmNonceSize);

    const auto aad = blockAad(chunk.nodeId, chunk.segmentIndex, chunk.blockIndex, chunk.fileOffset,
                              chunk.length);
    plaintext.clear();
    std::string openError;
    if (!security::aesGcmOpen(config_.key, nonce, aad, ciphertextWithTag, plaintext, &openError)) {
        result->ok = false;
        result->integrityFailure = true;
        result->error = "block integrity check failed: authentication tag did not verify";
        return false;
    }
    if (plaintext.size() != chunk.length) {
        result->ok = false;
        result->integrityFailure = true;
        result->error = "block integrity check failed: plaintext length does not match the record";
        return false;
    }
    if (security::sha256Hex(std::span<const std::byte>(plaintext)) != chunk.sha256) {
        result->ok = false;
        result->integrityFailure = true;
        result->error = "block integrity check failed: SHA-256 does not match the record";
        return false;
    }
    return true;
}

std::shared_ptr<const std::vector<std::byte>> StorageEngine::cacheGetLocked(const std::string& key) {
    const auto it = cache_.find(key);
    if (it == cache_.end()) return nullptr;
    lru_.erase(it->second.lru);
    lru_.push_front(key);
    it->second.lru = lru_.begin();
    return it->second.data;
}

void StorageEngine::cachePutLocked(const std::string& key,
                                   std::shared_ptr<const std::vector<std::byte>> data) {
    if (cacheCapacity_ == 0 || !data) return;
    const std::size_t size = data->size();
    if (size > cacheCapacity_) return;
    if (const auto existing = cache_.find(key); existing != cache_.end()) {
        cacheBytes_ -= existing->second.data->size();
        lru_.erase(existing->second.lru);
        cache_.erase(existing);
    }
    while (!lru_.empty() && cacheBytes_ + size > cacheCapacity_) {
        const auto victim = cache_.find(lru_.back());
        if (victim != cache_.end()) {
            cacheBytes_ -= victim->second.data->size();
            cache_.erase(victim);
        }
        lru_.pop_back();
    }
    lru_.push_front(key);
    cacheBytes_ += size;
    cache_[key] = CacheItem{std::move(data), lru_.begin()};
}

bool StorageEngine::fetchBlock(const metadata::Segment& seg, const metadata::ChunkRecord& chunk,
                               std::shared_ptr<const std::vector<std::byte>>& data,
                               ReadResult* result) {
    const std::string key = std::to_string(chunk.nodeId) + ':' +
                            std::to_string(chunk.segmentIndex) + ':' +
                            std::to_string(chunk.blockIndex);
    {
        std::lock_guard lock(cacheMu_);
        if (auto hit = cacheGetLocked(key)) {
            ++cacheHits_;
            data = std::move(hit);
            return true;
        }
        ++cacheMisses_;
    }

    const std::size_t envelopeSize =
        static_cast<std::size_t>(chunk.length) + kBlockEnvelopeOverhead;
    std::string raw;
    raw.resize(envelopeSize);

    // Blocks are written consecutively from the start of the segment, so a
    // block's envelope offset is its plaintext offset within the segment plus
    // one envelope overhead per earlier block. The old code loaded every chunk
    // row of the segment and summed them for each block read: O(blocks²) rows
    // on a large file. Both the remote and staged layouts are identical.
    const std::uint64_t envelopeOffset =
        (chunk.fileOffset >= seg.fileOffset ? chunk.fileOffset - seg.fileOffset : 0) +
        static_cast<std::uint64_t>(chunk.blockIndex) * kBlockEnvelopeOverhead;

    if (seg.state == SegmentState::Confirmed && !seg.remoteFileId.empty()) {
        std::string readError;
        if (!backend_.readFile(seg.remoteFileId, static_cast<std::int64_t>(envelopeOffset),
                               static_cast<std::int64_t>(envelopeSize), raw, &readError)) {
            result->ok = false;
            result->integrityFailure = false;
            result->error = readError.empty() ? "cannot read the remote block" : readError;
            return false;
        }
    } else {
        std::ifstream in(seg.stagingPath, std::ios::binary);
        if (!in) {
            result->ok = false;
            result->error = "cannot open the staged segment";
            return false;
        }
        in.seekg(static_cast<std::streamoff>(envelopeOffset));
        in.read(raw.data(), static_cast<std::streamsize>(envelopeSize));
        if (static_cast<std::size_t>(in.gcount()) != envelopeSize) {
            result->ok = false;
            result->error = "the staged segment ended early";
            return false;
        }
    }

    auto plaintext = std::make_shared<std::vector<std::byte>>();
    if (!decryptBlock(raw, seg, chunk, *plaintext, result)) return false;
    {
        std::lock_guard lock(cacheMu_);
        cachePutLocked(key, plaintext);
    }
    data = std::move(plaintext);
    return true;
}

bool StorageEngine::readLocalSegmentRange(const metadata::Segment& seg, std::uint64_t filePos,
                                          std::size_t length, std::span<std::byte> out,
                                          ReadResult* result) {
    std::size_t written = 0;
    const std::uint64_t wantEnd = filePos + length;
    for (const auto& chunk : store_.chunks(seg.nodeId, seg.index)) {
        const std::uint64_t chunkBegin = chunk.fileOffset;
        const std::uint64_t chunkEnd = chunkBegin + chunk.length;
        if (chunkEnd <= filePos) continue;
        if (chunkBegin >= wantEnd) break;

        std::shared_ptr<const std::vector<std::byte>> block;
        if (!fetchBlock(seg, chunk, block, result)) return false;
        const std::uint64_t overlapBegin = std::max(chunkBegin, filePos);
        const std::uint64_t overlapEnd = std::min(chunkEnd, wantEnd);
        const std::size_t count = static_cast<std::size_t>(overlapEnd - overlapBegin);
        const auto* src = block->data() + (overlapBegin - chunkBegin);
        std::memcpy(out.data() + (overlapBegin - filePos), src, count);
        written += count;
        result->bytesRead = written;
    }
    result->ok = true;
    result->bytesRead = written;
    return true;
}

bool StorageEngine::readRemoteRange(const metadata::Node& node, const metadata::Segment& seg,
                                    std::uint64_t filePos, std::size_t length,
                                    std::span<std::byte> out, ReadResult* result) {
    (void)node;
    // TDLib only serves bytes inside the downloaded prefix, and download
    // offsets must be 4096-aligned. Extend the prefix to cover the last block
    // the request touches.
    const std::uint64_t wantEnd = filePos + length;
    std::uint64_t envelopeEnd = 0;
    for (const auto& c : store_.chunks(seg.nodeId, seg.index)) {
        const std::uint64_t chunkEnd = c.fileOffset + c.length;
        if (chunkEnd <= filePos) continue;
        // Same contiguous layout as fetchBlock: plaintext end within the
        // segment plus the envelope overhead of every block up to this one.
        const std::uint64_t chunkEndInSegment =
            chunkEnd >= seg.fileOffset ? chunkEnd - seg.fileOffset : chunkEnd;
        envelopeEnd = chunkEndInSegment +
                      static_cast<std::uint64_t>(c.blockIndex + 1) * kBlockEnvelopeOverhead;
        if (chunkEnd >= wantEnd) break;
    }
    if (envelopeEnd > 0) {
        const auto need = static_cast<std::int64_t>(roundUp(envelopeEnd, kRemoteAlignment));
        // knownPrefix_ is read here from several reader threads at once
        // (Explorer preview, antivirus and an editor all read concurrently), so
        // it is guarded by cacheMu_ like the block cache.
        bool needDownload = false;
        {
            std::lock_guard lock(cacheMu_);
            const auto it = knownPrefix_.find(seg.remoteFileId);
            const std::int64_t have =
                it == knownPrefix_.end() ? 0 : static_cast<std::int64_t>(it->second);
            needDownload = need > have;
            if (needDownload) knownPrefix_[seg.remoteFileId] = static_cast<std::uint64_t>(need);
        }
        if (needDownload) {
            // TDLib rejects priority 0 ("Priority must be between 1 and 32");
            // 16 is the neutral default used elsewhere in the client.
            auto dl = backend_.downloadRange(seg.remoteFileId, 0, need, 16, nullptr);
            if (!dl.ok()) {
                // The prefix was not actually extended, so do not remember it as
                // downloaded: otherwise every later read of this block would
                // skip the download and fail deep inside decryption instead.
                {
                    std::lock_guard lock(cacheMu_);
                    knownPrefix_.erase(seg.remoteFileId);
                }
                result->ok = false;
                if (dl.error == telegram::BackendError::RateLimited) {
                    // A read is synchronous: the caller is an Explorer preview or
                    // a program holding a file handle, so sleeping here for the
                    // flood wait would freeze that caller. Report the required
                    // wait instead; the read fails cleanly and succeeds once it
                    // has passed.
                    result->error = std::format(
                        "Telegram is rate limiting this account; retry the read in {} s ({})",
                        dl.retryAfterSeconds, dl.message);
                    return false;
                }
                result->error = dl.message.empty() ? "cannot download the remote block" : dl.message;
                return false;
            }
        }
    }
    return readLocalSegmentRange(seg, filePos, length, out, result);
}

ReadResult StorageEngine::read(std::int64_t nodeId, std::uint64_t offset,
                               std::span<std::byte> buffer) {
    ReadResult result;
    auto node = store_.node(nodeId);
    if (!node) {
        result.error = "no such file";
        return result;
    }
    if (node->type != NodeType::File) {
        result.error = "not a file";
        return result;
    }
    if (offset >= node->size || buffer.empty()) {
        result.ok = true;
        return result;
    }

    const std::size_t want =
        static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), node->size - offset));
    auto out = buffer.subspan(0, want);

    const auto segments = store_.segments(nodeId);
    if (segments.empty()) {
        // Content is still only in the part file.
        auto entry = entryFor(nodeId);
        std::lock_guard lock(entry->mu);
        ReadResult part;
        if (!readPartLocked(*entry, nodeId, offset, out, &part)) return part;
        part.ok = true;
        return part;
    }

    std::uint64_t pos = offset;
    const std::uint64_t end = offset + want;
    while (pos < end) {
        const metadata::Segment* seg = nullptr;
        for (const auto& candidate : segments) {
            if (pos >= candidate.fileOffset && pos < candidate.fileOffset + candidate.length) {
                seg = &candidate;
                break;
            }
        }
        if (seg == nullptr) {
            result.error = "file content is missing a segment";
            return result;
        }
        const std::uint64_t segEnd = std::min(end, seg->fileOffset + seg->length);
        const std::size_t chunk = static_cast<std::size_t>(segEnd - pos);
        auto slice = out.subspan(static_cast<std::size_t>(pos - offset), chunk);
        if (seg->state == SegmentState::Confirmed && !seg->remoteFileId.empty()) {
            if (!readRemoteRange(*node, *seg, pos, chunk, slice, &result)) return result;
        } else {
            if (!readLocalSegmentRange(*seg, pos, chunk, slice, &result)) return result;
        }
        pos = segEnd;
    }
    result.ok = true;
    result.bytesRead = want;
    return result;
}

// ---------------------------------------------------------------------------
// upload queue
// ---------------------------------------------------------------------------
void StorageEngine::enqueue(const Job& job) {
    {
        std::lock_guard lock(mu_);
        queue_.push_back(job);
    }
    queueCv_.notify_one();
}

bool StorageEngine::generationCurrent(std::int64_t nodeId, std::uint64_t generation) {
    // Generation 0 means "recovery job": it was queued from persisted state and
    // carries no edit generation to compare against.
    if (generation == 0) return true;
    const auto node = store_.node(nodeId);
    return node.has_value() && node->generation == generation;
}

void StorageEngine::notifySync() { syncCv_.notify_all(); }

bool StorageEngine::sleepUnlessStopping(std::chrono::milliseconds delay) {
    std::unique_lock lock(mu_);
    if (!running_) return false;
    if (delay <= std::chrono::milliseconds::zero()) return true;
    const auto deadline = std::chrono::steady_clock::now() + delay;
    // A plain sleep would keep stop() blocked for the whole wait; a flood wait
    // can legitimately be minutes long. Waiting on the queue condition with a
    // deadline wakes immediately when running_ goes false.
    queueCv_.wait_until(lock, deadline, [this] { return !running_; });
    return running_;
}

void StorageEngine::workerLoop() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(mu_);
            queueCv_.wait(lock, [this] { return !running_ || !queue_.empty(); });
            if (!running_) return;
            job = queue_.front();
            queue_.pop_front();
            ++activeUploads_;
            ++activeJobsByNode_[job.nodeId];
        }
        processJob(job);
        {
            std::lock_guard lock(mu_);
            if (activeUploads_ > 0) --activeUploads_;
            auto it = activeJobsByNode_.find(job.nodeId);
            if (it != activeJobsByNode_.end() && --it->second == 0) activeJobsByNode_.erase(it);
        }
        notifySync();
    }
}

void StorageEngine::processJob(const Job& job) {
    auto seg = store_.segment(job.nodeId, job.segmentIndex);
    if (!seg) return;
    if (seg->state == SegmentState::Confirmed) return;

    // Hold the node's transition gate for the whole upload so a concurrent save
    // cannot delete or re-stage the file while the backend is reading it.
    const auto entry = entryFor(job.nodeId);
    std::lock_guard transition(entry->transitionMu);

    // A job from an older generation must not upload, confirm or mark anything:
    // the file was saved again after this job was queued, and the bytes on disk
    // now belong to the newer generation.
    if (!generationCurrent(job.nodeId, job.generation)) return;

    seg->state = SegmentState::Uploading;
    seg->uploadedBytes = 0;
    std::string ignored;
    (void)store_.upsertSegment(*seg, &ignored);
    if (auto node = store_.node(job.nodeId)) {
        node->sync = SyncState::Uploading;
        (void)store_.updateNode(*node, &ignored);
    }
    notifySync();

    const auto progress = [this](const telegram::TransferProgress& p) {
        std::function<void(const telegram::TransferProgress&)> cb;
        {
            std::lock_guard lock(mu_);
            cb = progressCallback_;
        }
        if (cb) cb(p);
    };

    // Two independent budgets. Ordinary failures (transport, server) spend
    // uploadRetries. A 429 spends rateLimitRetries instead, because Telegram
    // answers a flood wait with "come back in N seconds" and failing the save
    // early would throw away an upload Telegram is about to accept.
    int ordinaryFailures = 0;
    int rateLimitFailures = 0;
    std::string lastMessage;
    for (;;) {
        if (!generationCurrent(job.nodeId, job.generation)) return;
        const auto current = store_.segment(job.nodeId, job.segmentIndex);
        if (!current) return;

        auto up = backend_.uploadFile(current->stagingPath, 16, progress);
        if (up.ok()) {
            (void)finishSegment(*current, up, job.generation);
            return;
        }
        lastMessage = up.message.empty() ? std::string(telegram::toString(up.error))
                                         : up.message;
        {
            std::lock_guard lock(mu_);
            lastError_ = lastMessage;
        }
        // Cancelled means the transfer was interrupted (shutdown, network drop,
        // user pause), not that Telegram rejected the bytes. The segment stays
        // Uploading and recover() re-queues it on the next start; it must not be
        // reported as a permanent failure.
        if (up.error == telegram::BackendError::Cancelled) {
            notifySync();
            return;
        }
        // A 429 is Telegram asking for time, not a broken transfer. Waiting the
        // requested interval (not a guessed one) is the only way to stay inside
        // the flood limits; retrying sooner is what escalates into a longer
        // wait. Flood waits spend their own retry budget so a rate-limited save
        // is not failed while Telegram is willing to accept it shortly.
        if (up.error == telegram::BackendError::RateLimited) {
            const auto wait = std::chrono::seconds(std::max<std::int64_t>(0, up.retryAfterSeconds));
            if (wait > config_.maxServerRetryAfter) {
                lastMessage = std::format(
                    "Telegram asked to wait {} s before retrying; that exceeds the {} s "
                    "worker limit, so the staged data is kept and can be retried later: {}",
                    wait.count(), config_.maxServerRetryAfter.count(), lastMessage);
                break;
            }
            ++rateLimitFailures;
            if (rateLimitFailures > std::max(0, config_.rateLimitRetries)) break;
            const auto delay = wait.count() > 0 ? wait : config_.uploadRetryDelay;
            if (!sleepUnlessStopping(delay)) return;
            continue;
        }
        ++ordinaryFailures;
        if (ordinaryFailures >= std::max(1, config_.uploadRetries + 1)) break;
        if (!sleepUnlessStopping(config_.uploadRetryDelay)) return;
    }

    // Out of retries. The staged bytes are kept: the user's data must never be
    // discarded because the network was down.
    if (auto failed = store_.segment(job.nodeId, job.segmentIndex)) {
        failed->state = SegmentState::Failed;
        (void)store_.upsertSegment(*failed, &ignored);
    }
    if (auto node = store_.node(job.nodeId)) {
        node->sync = SyncState::Failed;
        (void)store_.updateNode(*node, &ignored);
    }
    notifySync();
}

bool StorageEngine::finishSegment(const metadata::Segment& seg,
                                   const telegram::UploadResult& up,
                                   std::uint64_t generation) {
    // Re-check under the current state: a late upload for a generation that has
    // since been replaced must not confirm its segments nor mark the file
    // Synced, or the next save would be locked out by a "confirmed" record that
    // describes content the user already replaced.
    if (!generationCurrent(seg.nodeId, generation)) return false;

    auto confirmed = seg;
    confirmed.state = SegmentState::Confirmed;
    confirmed.remoteFileId = up.file.remoteId.empty() ? up.file.id : up.file.remoteId;
    confirmed.remoteChatId = up.chatId;
    confirmed.remoteMessageId = up.messageId;
    confirmed.uploadedBytes = seg.length;
    std::string error;
    if (!store_.upsertSegment(confirmed, &error)) {
        std::lock_guard lock(mu_);
        lastError_ = error;
        return false;
    }

    // Release the local segment copy only once Telegram has it.
    if (!confirmed.stagingPath.empty()) {
        std::error_code ec;
        std::filesystem::remove(confirmed.stagingPath, ec);
    }

    const auto segments = store_.segments(confirmed.nodeId);
    const bool allConfirmed =
        !segments.empty() &&
        std::all_of(segments.begin(), segments.end(),
                    [](const Segment& s) { return s.state == SegmentState::Confirmed; });
    if (allConfirmed) {
        if (auto node = store_.node(confirmed.nodeId)) {
            node->sync = SyncState::Synced;
            node->modifiedAt = nowMs();
            (void)store_.updateNode(*node, &error);
        }
    }
    notifySync();
    return true;
}

bool StorageEngine::waitForSync(std::int64_t nodeId, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock lock(mu_);
    const auto isPending = [this](std::int64_t id) {
        if (const auto it = activeJobsByNode_.find(id);
            it != activeJobsByNode_.end() && it->second > 0)
            return true;
        return std::any_of(queue_.begin(), queue_.end(),
                           [id](const Job& job) { return job.nodeId == id; });
    };
    const auto settled = [this, nodeId, &isPending] {
        const auto node = store_.node(nodeId);
        if (!node) return true;
        if (node->sync == SyncState::Synced) return true;
        // A failure is only final once nothing is waiting to retry it. Otherwise
        // waitForSync would return "failed" while the re-queued upload has not
        // even started yet.
        if (node->sync == SyncState::Failed || node->sync == SyncState::RecoveryRequired) {
            // A worker that popped the job but has not reached the point of
            // setting the node to Uploading yet leaves the queue empty while
            // work is in progress. Without this, the first wait after
            // retryFailed() could return "failed" for an upload that is about
            // to succeed (observed as an intermittent test failure).
            return !isPending(nodeId);
        }
        return false;
    };
    syncCv_.wait_until(lock, deadline, settled);
    const auto node = store_.node(nodeId);
    return node.has_value() && node->sync == SyncState::Synced;
}

// ---------------------------------------------------------------------------
// recovery
// ---------------------------------------------------------------------------
std::size_t StorageEngine::recover(std::string* error) {
    std::size_t requeued = 0;

    // Everything that never reached Confirmed is unfinished work. Pending and
    // Uploading both mean "the bytes are on this machine, Telegram does not
    // have them yet"; Failed means the retries were already exhausted once.
    std::vector<Segment> work = store_.segmentsInState(SegmentState::Pending);
    for (const auto& state : {SegmentState::Uploading, SegmentState::Failed}) {
        const auto more = store_.segmentsInState(state);
        work.insert(work.end(), more.begin(), more.end());
    }

    for (const auto& seg : work) {
        std::error_code ec;
        const bool haveBytes = !seg.stagingPath.empty() &&
                               std::filesystem::exists(seg.stagingPath, ec);
        if (haveBytes) {
            // Generation 0: this content came from the database after a restart,
            // so there is no in-memory edit generation to compare against.
            Job job;
            job.nodeId = seg.nodeId;
            job.segmentIndex = seg.index;
            job.generation = 0;
            enqueue(job);
            ++requeued;
            continue;
        }

        // The staged bytes are gone, so this segment can never be completed. Say
        // so instead of queueing an upload that is guaranteed to fail.
        if (auto failed = store_.segment(seg.nodeId, seg.index)) {
            failed->state = SegmentState::Failed;
            std::string ignored;
            (void)store_.upsertSegment(*failed, &ignored);
        }
        if (auto node = store_.node(seg.nodeId)) {
            node->sync = SyncState::RecoveryRequired;
            std::string ignored;
            (void)store_.updateNode(*node, &ignored);
        }
    }

    (void)error;
    notifySync();
    return requeued;
}

std::size_t StorageEngine::retryFailed(std::string* error) {
    (void)error;
    std::size_t requeued = 0;
    for (const auto& seg : store_.segmentsInState(SegmentState::Failed)) {
        std::error_code ec;
        if (!std::filesystem::exists(seg.stagingPath, ec)) continue;
        if (auto failed = store_.segment(seg.nodeId, seg.index)) {
            failed->state = SegmentState::Pending;
            std::string ignored;
            (void)store_.upsertSegment(*failed, &ignored);
        }
        Job job;
        job.nodeId = seg.nodeId;
        job.segmentIndex = seg.index;
        job.generation = 0;
        enqueue(job);
        ++requeued;
    }
    notifySync();
    return requeued;
}

// ---------------------------------------------------------------------------
// removal
// ---------------------------------------------------------------------------
bool StorageEngine::remove(std::int64_t nodeId, std::vector<std::string>* warnings,
                            std::string* error) {
    auto node = store_.node(nodeId);
    if (!node) {
        setError(error, "no such file");
        return false;
    }
    if (nodeId == metadata::kRootId) {
        setError(error, "the root directory cannot be removed");
        return false;
    }

    // Removing a directory removes its whole subtree. SQLite's foreign-key
    // cascade deletes the children's rows, but their remote Telegram messages,
    // staged segment files and cached blocks would be left behind as orphans
    // on the server and on disk unless the subtree is walked first.
    std::vector<std::int64_t> ids;
    {
        std::vector<std::int64_t> pending{nodeId};
        while (!pending.empty()) {
            const std::int64_t id = pending.back();
            pending.pop_back();
            ids.push_back(id);
            for (const auto& child : store_.children(id)) pending.push_back(child.id);
        }
    }

    std::vector<std::string> remoteFileIds;
    for (const std::int64_t id : ids) {
        // Best effort: a remote deletion failure is reported, never hidden, but
        // it must not leave the local namespace inconsistent.
        for (const auto& seg : store_.segments(id)) {
            if (!seg.remoteFileId.empty()) remoteFileIds.push_back(seg.remoteFileId);
            if (seg.state == SegmentState::Confirmed && seg.remoteMessageId != 0) {
                std::string remoteError;
                if (!backend_.deleteRemote(seg.remoteChatId, seg.remoteMessageId, &remoteError) &&
                    warnings) {
                    warnings->push_back(
                        std::format("segment {}: {}",
                                    seg.index,
                                    remoteError.empty() ? "remote deletion failed" : remoteError));
                }
            }
            if (!seg.stagingPath.empty()) {
                std::error_code ec;
                std::filesystem::remove(seg.stagingPath, ec);
            }
        }
    }

    {
        std::lock_guard lock(mu_);
        for (auto it = queue_.begin(); it != queue_.end();) {
            const bool drop = std::find(ids.begin(), ids.end(), it->nodeId) != ids.end();
            it = drop ? queue_.erase(it) : std::next(it);
        }
    }

    // Delete every staging artefact of the subtree: part files and every
    // node-<id>.seg<N>, including stale segment files whose row is already
    // gone. The dot after the id keeps "node-1." from matching "node-10.",
    // and a single directory pass avoids probing segment indices that never
    // existed.
    {
        std::vector<std::string> prefixes;
        prefixes.reserve(ids.size());
        for (const std::int64_t id : ids) prefixes.push_back("node-" + std::to_string(id) + ".");
        std::error_code ec;
        for (const auto& item : std::filesystem::directory_iterator(config_.stagingDir, ec)) {
            const std::string name = item.path().filename().string();
            for (const auto& prefix : prefixes) {
                if (name.rfind(prefix, 0) == 0) {
                    std::error_code rmEc;
                    std::filesystem::remove(item.path(), rmEc);
                    break;
                }
            }
        }
    }

    if (!store_.deleteNodeTree(nodeId, error)) return false;

    std::vector<std::shared_ptr<Entry>> entries;
    {
        std::lock_guard lock(mu_);
        for (const std::int64_t id : ids) {
            if (const auto it = entries_.find(id); it != entries_.end()) {
                entries.push_back(it->second);
                entries_.erase(it);
            }
        }
    }
    for (const auto& entry : entries) {
        std::lock_guard lock(entry->mu);
        if (entry->partOpen) {
            entry->part.close();
            entry->partOpen = false;
        }
    }

    // Drop any cached blocks that belonged to the removed nodes, and the
    // downloaded-prefix notes for their remote files.
    {
        std::lock_guard lock(cacheMu_);
        for (const std::int64_t id : ids) {
            const std::string prefix = std::to_string(id) + ':';
            for (auto it = cache_.begin(); it != cache_.end();) {
                if (it->first.rfind(prefix, 0) == 0) {
                    cacheBytes_ -= it->second.data->size();
                    lru_.erase(it->second.lru);
                    it = cache_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto& remoteId : remoteFileIds) knownPrefix_.erase(remoteId);
    }
    notifySync();
    return true;
}

// ---------------------------------------------------------------------------
// introspection
// ---------------------------------------------------------------------------
void StorageEngine::setProgressCallback(
    std::function<void(const telegram::TransferProgress&)> callback) {
    std::lock_guard lock(mu_);
    progressCallback_ = std::move(callback);
}

EngineStats StorageEngine::stats() const {
    EngineStats out;
    {
        // pendingBytes/syncedBytes are two full-table SUMs. The UI polls stats
        // every second on both platforms; recompute them only after the store
        // actually changed, so an idle screen costs no SQLite work.
        std::lock_guard lock(statsMu_);
        const std::uint64_t version = store_.mutationVersion();
        if (version != statsVersion_ || !statsValid_) {
            cachedPendingBytes_ = store_.pendingBytes();
            cachedSyncedBytes_ = store_.syncedBytes();
            statsVersion_ = version;
            statsValid_ = true;
        }
        out.pendingBytes = cachedPendingBytes_;
        out.syncedBytes = cachedSyncedBytes_;
    }
    {
        std::lock_guard lock(mu_);
        out.queuedSegments = queue_.size();
        out.activeUploads = activeUploads_;
        out.uploadError = lastError_;
    }
    {
        std::lock_guard lock(cacheMu_);
        out.cacheBytes = cacheBytes_;
        out.cacheHits = cacheHits_;
        out.cacheMisses = cacheMisses_;
    }
    return out;
}

}  // namespace nyxo::storage
