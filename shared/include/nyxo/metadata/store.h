#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nyxo::metadata {

inline constexpr std::int64_t kRootId = 1;
inline constexpr int kSchemaVersion = 1;

enum class NodeType : std::uint8_t { File = 0, Directory = 1 };

// File state machine. A file is "Synced" only after every segment has been
// confirmed by Telegram and its message id recorded.
enum class SyncState : std::uint8_t {
    LocalPending = 0,   // bytes exist only locally (staging), upload not confirmed
    Uploading,
    Synced,
    Downloading,
    Cached,
    Failed,
    RecoveryRequired,
};

enum class SegmentState : std::uint8_t {
    Pending = 0,   // staged locally, not yet confirmed remotely
    Uploading,
    Confirmed,     // Telegram confirmed the message; remote_* fields are valid
    Failed,
};

enum class ChunkState : std::uint8_t { Missing = 0, Verified = 1, Corrupt = 2 };

std::string_view toString(NodeType type);
std::string_view toString(SyncState state);
std::string_view toString(SegmentState state);
std::string_view toString(ChunkState state);

// Windows-compatible attribute bits (FILE_ATTRIBUTE_*).
inline constexpr std::uint32_t kAttrReadOnly = 0x1;
inline constexpr std::uint32_t kAttrHidden = 0x2;
inline constexpr std::uint32_t kAttrSystem = 0x4;
inline constexpr std::uint32_t kAttrDirectory = 0x10;
inline constexpr std::uint32_t kAttrArchive = 0x20;
inline constexpr std::uint32_t kAttrNormal = 0x80;

struct Node {
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    std::string name;       // original UTF-8 name
    NodeType type = NodeType::File;
    std::uint64_t size = 0; // logical size in bytes
    std::uint32_t attributes = 0;
    std::int64_t createdAt = 0;   // unix milliseconds
    std::int64_t modifiedAt = 0;
    std::int64_t accessedAt = 0;
    SyncState sync = SyncState::LocalPending;
    std::uint64_t generation = 1; // bumped whenever content changes
    std::string hash;             // lower-case hex SHA-256 of whole content, "" if unknown
};

// One remote object. Files larger than the per-object limit are split into
// contiguous segments, each uploaded as its own Telegram message.
struct Segment {
    std::int64_t nodeId = 0;
    std::uint32_t index = 0;
    std::uint64_t fileOffset = 0;
    std::uint64_t length = 0;
    SegmentState state = SegmentState::Pending;
    // Durable Telegram file identifier (TDLib file.remote.id). A TDLib local
    // file id belongs to one session, so this must be the stable remote id.
    std::string remoteFileId;
    std::int64_t remoteChatId = 0;
    std::int64_t remoteMessageId = 0;
    std::uint64_t uploadedBytes = 0;
    std::string sha256;            // hex digest of the segment content
    std::string stagingPath;       // local staging file while unconfirmed
};

// Integrity block inside a segment.
struct ChunkRecord {
    std::int64_t nodeId = 0;
    std::uint32_t segmentIndex = 0;
    std::uint32_t blockIndex = 0;
    std::uint64_t fileOffset = 0;
    std::uint32_t length = 0;
    std::string sha256;
    ChunkState state = ChunkState::Verified;
};

// Crash-safe metadata index (SQLite, WAL + synchronous=FULL + foreign keys).
// The database holds references and recovery state, never file contents.
class MetadataStore {
public:
    MetadataStore();
    ~MetadataStore();
    MetadataStore(const MetadataStore&) = delete;
    MetadataStore& operator=(const MetadataStore&) = delete;

    bool open(const std::string& path, std::string* error);
    void close();
    bool isOpen() const;
    int schemaVersion() const;
    const std::string& path() const;

    // Runs SQLite integrity_check, foreign_key_check and logical consistency
    // checks (segment coverage, confirmed segments carry remote ids, name keys).
    bool checkIntegrity(std::string* report) const;

    // ---- nodes -----------------------------------------------------------
    std::optional<Node> node(std::int64_t id) const;
    std::optional<Node> child(std::int64_t parentId, std::string_view name) const;
    std::vector<Node> children(std::int64_t parentId) const;
    std::vector<Node> nodesInState(SyncState state) const;
    // Every node including the root, ordered by id. Used to build the
    // encrypted cross-device index snapshot.
    std::vector<Node> allNodes() const;

    // Returns the new id, or 0 on failure (see error).
    std::int64_t insertNode(const Node& node, std::string* error);
    // Inserts a node keeping an explicit id (used when restoring a snapshot
    // exported by another device). The parent must already exist.
    std::int64_t insertNodeWithId(const Node& node, std::string* error);
    bool updateNode(const Node& node, std::string* error);
    bool renameNode(std::int64_t id, std::int64_t newParentId, std::string_view newName,
                    std::string* error);
    // Deletes the node and, via cascading foreign keys, its whole subtree.
    bool deleteNodeTree(std::int64_t id, std::string* error);

    // ---- segments --------------------------------------------------------
    bool upsertSegment(const Segment& segment, std::string* error);
    // Deletes every segment and chunk record for one node, leaving the node
    // itself in place. Used when an existing file is overwritten by a new copy:
    // the old uploaded objects no longer describe the current content.
    bool deleteSegments(std::int64_t nodeId, std::string* error);
    std::vector<Segment> segments(std::int64_t nodeId) const;
    std::optional<Segment> segment(std::int64_t nodeId, std::uint32_t index) const;
    std::vector<Segment> segmentsInState(SegmentState state) const;

    // ---- chunks ----------------------------------------------------------
    bool upsertChunk(const ChunkRecord& chunk, std::string* error);
    std::vector<ChunkRecord> chunks(std::int64_t nodeId, std::uint32_t segmentIndex) const;
    std::vector<ChunkRecord> chunksForNode(std::int64_t nodeId) const;

    // ---- transactions (BEGIN IMMEDIATE) ---------------------------------
    bool beginTransaction(std::string* error);
    bool commitTransaction(std::string* error);
    bool rollbackTransaction(std::string* error);
    // Runs body() inside one transaction while holding the store lock, so no
    // other thread can slip a statement between BEGIN and COMMIT. body returns
    // true to commit; false rolls the whole batch back. *error is only set for
    // transaction-level failures, the body reports its own errors.
    bool runInTransaction(const std::function<bool()>& body, std::string* error);

    // ---- accounting ------------------------------------------------------
    std::uint64_t syncedBytes() const;   // sum of sizes in Synced state
    std::uint64_t pendingBytes() const;  // sum of sizes not yet Synced (files)
    // Bumped after every committed mutation, so callers can cache derived
    // aggregates (like the two SUMs above) and only recompute when the data
    // actually changed instead of on every UI poll.
    std::uint64_t mutationVersion() const;

    // True when name is legal for a Windows path component.
    static bool isValidName(std::string_view name);
    // ASCII-only case folding used for the uniqueness key.
    static std::string foldCase(std::string_view name);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nyxo::metadata
