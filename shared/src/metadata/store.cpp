#include "nyxo/metadata/store.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <mutex>
#include <utility>

namespace nyxo::metadata {

std::string_view toString(NodeType type) {
    return type == NodeType::Directory ? "directory" : "file";
}

std::string_view toString(SyncState state) {
    switch (state) {
        case SyncState::LocalPending: return "local_pending";
        case SyncState::Uploading: return "uploading";
        case SyncState::Synced: return "synced";
        case SyncState::Downloading: return "downloading";
        case SyncState::Cached: return "cached";
        case SyncState::Failed: return "failed";
        case SyncState::RecoveryRequired: return "recovery_required";
    }
    return "unknown";
}

std::string_view toString(SegmentState state) {
    switch (state) {
        case SegmentState::Pending: return "pending";
        case SegmentState::Uploading: return "uploading";
        case SegmentState::Confirmed: return "confirmed";
        case SegmentState::Failed: return "failed";
    }
    return "unknown";
}

std::string_view toString(ChunkState state) {
    switch (state) {
        case ChunkState::Missing: return "missing";
        case ChunkState::Verified: return "verified";
        case ChunkState::Corrupt: return "corrupt";
    }
    return "unknown";
}

namespace {

constexpr const char* kNodeCols =
    "id, parent_id, name, type, size, attributes, created_at, modified_at, accessed_at, "
    "sync_state, generation, hash";
constexpr const char* kSegmentCols =
    "node_id, seg_index, file_offset, length, state, remote_file_id, remote_chat_id, "
    "remote_message_id, uploaded_bytes, sha256, staging_path";
constexpr const char* kChunkCols =
    "node_id, seg_index, block_index, file_offset, length, sha256, state";

class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) {
        ok_ = sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr) == SQLITE_OK;
    }
    ~Stmt() {
        if (stmt_ != nullptr) sqlite3_finalize(stmt_);
    }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    bool ok() const { return ok_; }
    sqlite3_stmt* raw() const { return stmt_; }
    void bindText(int index, std::string_view value) {
        sqlite3_bind_text(stmt_, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
    }
    void bindInt64(int index, std::int64_t value) { sqlite3_bind_int64(stmt_, index, value); }
    void bindInt(int index, int value) { sqlite3_bind_int(stmt_, index, value); }
    int step() { return sqlite3_step(stmt_); }
    bool row() { return step() == SQLITE_ROW; }
    std::string text(int col) const {
        const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt_, col));
        const int n = sqlite3_column_bytes(stmt_, col);
        return p != nullptr ? std::string(p, static_cast<std::size_t>(n)) : std::string();
    }
    std::int64_t i64(int col) const { return sqlite3_column_int64(stmt_, col); }
    int integer(int col) const { return sqlite3_column_int(stmt_, col); }

private:
    sqlite3_stmt* stmt_ = nullptr;
    bool ok_ = false;
};

Node readNode(Stmt& s) {
    Node n;
    n.id = s.i64(0);
    n.parentId = s.i64(1);
    n.name = s.text(2);
    n.type = s.integer(3) == 1 ? NodeType::Directory : NodeType::File;
    n.size = static_cast<std::uint64_t>(s.i64(4));
    n.attributes = static_cast<std::uint32_t>(s.i64(5));
    n.createdAt = s.i64(6);
    n.modifiedAt = s.i64(7);
    n.accessedAt = s.i64(8);
    n.sync = static_cast<SyncState>(s.integer(9));
    n.generation = static_cast<std::uint64_t>(s.i64(10));
    n.hash = s.text(11);
    return n;
}

Segment readSegment(Stmt& s) {
    Segment seg;
    seg.nodeId = s.i64(0);
    seg.index = static_cast<std::uint32_t>(s.i64(1));
    seg.fileOffset = static_cast<std::uint64_t>(s.i64(2));
    seg.length = static_cast<std::uint64_t>(s.i64(3));
    seg.state = static_cast<SegmentState>(s.integer(4));
    seg.remoteFileId = s.text(5);
    seg.remoteChatId = s.i64(6);
    seg.remoteMessageId = s.i64(7);
    seg.uploadedBytes = static_cast<std::uint64_t>(s.i64(8));
    seg.sha256 = s.text(9);
    seg.stagingPath = s.text(10);
    return seg;
}

ChunkRecord readChunk(Stmt& s) {
    ChunkRecord c;
    c.nodeId = s.i64(0);
    c.segmentIndex = static_cast<std::uint32_t>(s.i64(1));
    c.blockIndex = static_cast<std::uint32_t>(s.i64(2));
    c.fileOffset = static_cast<std::uint64_t>(s.i64(3));
    c.length = static_cast<std::uint32_t>(s.i64(4));
    c.sha256 = s.text(5);
    c.state = static_cast<ChunkState>(s.integer(6));
    return c;
}

constexpr const char* kSchemaSql = R"SQL(
CREATE TABLE nodes (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    parent_id    INTEGER NOT NULL REFERENCES nodes(id) ON DELETE CASCADE,
    name         TEXT    NOT NULL,
    name_key     TEXT    NOT NULL,
    type         INTEGER NOT NULL,
    size         INTEGER NOT NULL DEFAULT 0,
    attributes   INTEGER NOT NULL DEFAULT 0,
    created_at   INTEGER NOT NULL DEFAULT 0,
    modified_at  INTEGER NOT NULL DEFAULT 0,
    accessed_at  INTEGER NOT NULL DEFAULT 0,
    sync_state   INTEGER NOT NULL DEFAULT 0,
    generation   INTEGER NOT NULL DEFAULT 1,
    hash         TEXT    NOT NULL DEFAULT ''
);
CREATE UNIQUE INDEX nodes_parent_name ON nodes(parent_id, name_key);

CREATE TABLE segments (
    node_id           INTEGER NOT NULL REFERENCES nodes(id) ON DELETE CASCADE,
    seg_index         INTEGER NOT NULL,
    file_offset       INTEGER NOT NULL,
    length            INTEGER NOT NULL,
    state             INTEGER NOT NULL DEFAULT 0,
    remote_file_id    TEXT    NOT NULL DEFAULT '',
    remote_chat_id    INTEGER NOT NULL DEFAULT 0,
    remote_message_id INTEGER NOT NULL DEFAULT 0,
    uploaded_bytes    INTEGER NOT NULL DEFAULT 0,
    sha256            TEXT    NOT NULL DEFAULT '',
    staging_path      TEXT    NOT NULL DEFAULT '',
    PRIMARY KEY (node_id, seg_index)
);

CREATE TABLE chunks (
    node_id     INTEGER NOT NULL,
    seg_index   INTEGER NOT NULL,
    block_index INTEGER NOT NULL,
    file_offset INTEGER NOT NULL,
    length      INTEGER NOT NULL,
    sha256      TEXT    NOT NULL,
    state       INTEGER NOT NULL DEFAULT 1,
    PRIMARY KEY (node_id, seg_index, block_index),
    FOREIGN KEY (node_id, seg_index) REFERENCES segments(node_id, seg_index) ON DELETE CASCADE
);
)SQL";

}  // namespace

struct MetadataStore::Impl {
    sqlite3* db = nullptr;
    std::string path;
    mutable std::recursive_mutex mu;
    // Incremented by every mutation (and by open/close). Callers use it as a
    // cheap cache stamp for derived aggregates.
    std::uint64_t version = 1;

    void touch() { ++version; }

    std::string err() const { return db != nullptr ? sqlite3_errmsg(db) : "database is not open"; }

    bool exec(const char* sql, std::string* error) {
        char* message = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &message) != SQLITE_OK) {
            if (error) *error = message != nullptr ? message : "sqlite error";
            if (message != nullptr) sqlite3_free(message);
            return false;
        }
        return true;
    }

    bool fail(std::string* error, std::string_view what) const {
        if (error) *error = std::string(what) + ": " + err();
        return false;
    }

    bool migrate(std::string* error) {
        int schemaVersion = 0;
        {
            Stmt s(db, "PRAGMA user_version");
            if (s.row()) schemaVersion = s.integer(0);
        }
        if (schemaVersion > kSchemaVersion) {
            if (error) {
                *error = std::format("metadata schema version {} is newer than this build supports ({})",
                                     schemaVersion, kSchemaVersion);
            }
            return false;
        }
        if (schemaVersion == kSchemaVersion) return true;

        if (!exec("BEGIN IMMEDIATE", error)) return false;
        if (schemaVersion < 1) {
            if (!exec(kSchemaSql, error)) {
                exec("ROLLBACK", nullptr);
                return false;
            }
            if (!exec("PRAGMA user_version=1", error)) {
                exec("ROLLBACK", nullptr);
                return false;
            }
        }
        // The root directory is its own parent (kRootId). Its name is empty and
        // never exposed to the filesystem.
        if (!exec("INSERT OR IGNORE INTO nodes(id, parent_id, name, name_key, type, size, "
                  "attributes, created_at, modified_at, accessed_at, sync_state, generation, hash) "
                  "VALUES (1, 1, '', '', 1, 0, 16, 0, 0, 0, 0, 1, '')",
                  error)) {
            exec("ROLLBACK", nullptr);
            return false;
        }
        if (!exec("COMMIT", error)) {
            exec("ROLLBACK", nullptr);
            return false;
        }
        return true;
    }
};

MetadataStore::MetadataStore() : impl_(std::make_unique<Impl>()) {}
MetadataStore::~MetadataStore() { close(); }

bool MetadataStore::open(const std::string& path, std::string* error) {
    std::lock_guard lock(impl_->mu);
    close();
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(
        path.c_str(), &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK) {
        if (error) *error = db != nullptr ? sqlite3_errmsg(db) : "cannot open metadata database";
        if (db != nullptr) sqlite3_close(db);
        return false;
    }
    impl_->db = db;
    impl_->path = path;

    if (!impl_->exec("PRAGMA journal_mode=WAL", error)) {
        close();
        return false;
    }
    if (!impl_->exec("PRAGMA synchronous=FULL", error)) {
        close();
        return false;
    }
    if (!impl_->exec("PRAGMA foreign_keys=ON", error)) {
        close();
        return false;
    }
    if (!impl_->exec("PRAGMA busy_timeout=5000", error)) {
        close();
        return false;
    }
    if (!impl_->exec("PRAGMA wal_autocheckpoint=1000", error)) {
        close();
        return false;
    }
    if (!impl_->exec("PRAGMA temp_store=MEMORY", error)) {
        close();
        return false;
    }
    if (!impl_->migrate(error)) {
        if (error && error->empty()) *error = impl_->err();
        close();
        return false;
    }
    // Verify enforcement is actually on before handing the store out.
    bool fkOn = false;
    {
        Stmt fk(db, "PRAGMA foreign_keys");
        fkOn = fk.row() && fk.integer(0) == 1;
    }
    if (!fkOn) {
        if (error) *error = "foreign keys could not be enabled";
        close();
        return false;
    }
    impl_->touch();
    return true;
}

void MetadataStore::close() {
    std::lock_guard lock(impl_->mu);
    if (impl_->db != nullptr) {
        sqlite3_close(impl_->db);
        impl_->db = nullptr;
        impl_->path.clear();
        impl_->touch();
    }
}

bool MetadataStore::isOpen() const {
    std::lock_guard lock(impl_->mu);
    return impl_->db != nullptr;
}

int MetadataStore::schemaVersion() const {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return 0;
    Stmt s(impl_->db, "PRAGMA user_version");
    return s.row() ? s.integer(0) : 0;
}

const std::string& MetadataStore::path() const { return impl_->path; }

// ---------------------------------------------------------------------------
// integrity
// ---------------------------------------------------------------------------
bool MetadataStore::checkIntegrity(std::string* report) const {
    std::lock_guard lock(impl_->mu);
    std::string problems;
    if (impl_->db == nullptr) {
        if (report) *report = "database is not open";
        return false;
    }

    {
        Stmt s(impl_->db, "PRAGMA integrity_check");
        std::string last;
        while (s.row()) {
            last = s.text(0);
            if (last != "ok") problems += "sqlite: " + last + "\n";
        }
        if (last.empty()) problems += "sqlite: integrity_check returned nothing\n";
    }
    {
        Stmt s(impl_->db, "PRAGMA foreign_key_check");
        while (s.row()) {
            problems += std::format("foreign key violation in {} row {}\n", s.text(0), s.i64(1));
        }
    }
    {
        // name_key must always equal the ASCII-folded name.
        Stmt s(impl_->db, "SELECT id, name FROM nodes WHERE name_key != lower(name)");
        while (s.row()) {
            problems += std::format("node {}: name key does not match name\n", s.i64(0));
        }
    }
    {
        Stmt nodes(impl_->db,
                   "SELECT id, size FROM nodes WHERE type = 0 AND EXISTS "
                   "(SELECT 1 FROM segments s WHERE s.node_id = nodes.id) ORDER BY id");
        while (nodes.row()) {
            const std::int64_t nodeId = nodes.i64(0);
            const auto expectedSize = static_cast<std::uint64_t>(nodes.i64(1));
            Stmt segs(impl_->db,
                      "SELECT node_id, seg_index, file_offset, length, state, remote_file_id, "
                      "remote_chat_id, remote_message_id, uploaded_bytes, sha256, staging_path "
                      "FROM segments WHERE node_id = ? ORDER BY seg_index");
            segs.bindInt64(1, nodeId);
            std::uint64_t cursor = 0;
            std::uint32_t expectedIndex = 0;
            while (segs.row()) {
                const Segment seg = readSegment(segs);
                if (seg.index != expectedIndex) {
                    problems += std::format("node {}: missing segment index {} \n", nodeId, expectedIndex);
                }
                if (seg.fileOffset != cursor) {
                    problems += std::format("node {}: segment {} offset {} does not continue at {}\n",
                                            nodeId, seg.index, seg.fileOffset, cursor);
                }
                if (seg.state == SegmentState::Confirmed &&
                    (seg.remoteFileId.empty() || seg.remoteMessageId == 0 || seg.remoteChatId == 0)) {
                    problems += std::format("node {}: segment {} is confirmed without remote reference\n",
                                            nodeId, seg.index);
                }
                cursor = seg.fileOffset + seg.length;
                ++expectedIndex;
            }
            if (cursor != expectedSize) {
                problems += std::format("node {}: segments cover {} bytes but size is {}\n", nodeId,
                                        cursor, expectedSize);
            }
        }
    }

    if (report) *report = problems.empty() ? "ok" : problems;
    return problems.empty();
}

// ---------------------------------------------------------------------------
// nodes
// ---------------------------------------------------------------------------
bool MetadataStore::isValidName(std::string_view name) {
    if (name.empty() || name.size() > 255) return false;
    if (name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c < 0x20) return false;
        switch (c) {
            case '<': case '>': case ':': case '"': case '/': case '\\': case '|': case '?': case '*':
                return false;
            default:
                break;
        }
    }
    if (name.back() == ' ' || name.back() == '.') return false;
    return true;
}

std::string MetadataStore::foldCase(std::string_view name) {
    std::string out(name);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::optional<Node> MetadataStore::node(std::int64_t id) const {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return std::nullopt;
    const std::string sql = std::string("SELECT ") + kNodeCols + " FROM nodes WHERE id = ?";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt64(1, id);
    if (!s.row()) return std::nullopt;
    return readNode(s);
}

std::optional<Node> MetadataStore::child(std::int64_t parentId, std::string_view name) const {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return std::nullopt;
    const std::string sql = std::string("SELECT ") + kNodeCols +
                            " FROM nodes WHERE parent_id = ? AND name_key = ? AND id != 1";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt64(1, parentId);
    s.bindText(2, foldCase(name));
    if (!s.row()) return std::nullopt;
    return readNode(s);
}

std::vector<Node> MetadataStore::children(std::int64_t parentId) const {
    std::lock_guard lock(impl_->mu);
    std::vector<Node> out;
    if (impl_->db == nullptr) return out;
    // The root is its own parent to satisfy the foreign key; never list it as
    // a child of itself.
    const std::string sql = std::string("SELECT ") + kNodeCols +
                            " FROM nodes WHERE parent_id = ? AND id != 1 ORDER BY name_key";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt64(1, parentId);
    while (s.row()) out.push_back(readNode(s));
    return out;
}

std::vector<Node> MetadataStore::nodesInState(SyncState state) const {
    std::lock_guard lock(impl_->mu);
    std::vector<Node> out;
    if (impl_->db == nullptr) return out;
    const std::string sql =
        std::string("SELECT ") + kNodeCols + " FROM nodes WHERE sync_state = ? AND id != 1 ORDER BY id";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt(1, static_cast<int>(state));
    while (s.row()) out.push_back(readNode(s));
    return out;
}

std::vector<Node> MetadataStore::allNodes() const {
    std::lock_guard lock(impl_->mu);
    std::vector<Node> out;
    if (impl_->db == nullptr) return out;
    const std::string sql = std::string("SELECT ") + kNodeCols + " FROM nodes ORDER BY id";
    Stmt s(impl_->db, sql.c_str());
    while (s.row()) out.push_back(readNode(s));
    return out;
}

std::int64_t MetadataStore::insertNode(const Node& in, std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) {
        if (error) *error = "database is not open";
        return 0;
    }
    if (in.parentId <= 0 || !isValidName(in.name)) {
        if (error) *error = "invalid parent or name";
        return 0;
    }
    {
        Stmt parent(impl_->db, "SELECT type FROM nodes WHERE id = ?");
        parent.bindInt64(1, in.parentId);
        if (!parent.row() || parent.integer(0) != static_cast<int>(NodeType::Directory)) {
            if (error) *error = "parent directory does not exist";
            return 0;
        }
    }
    Stmt s(impl_->db,
           "INSERT INTO nodes(parent_id, name, name_key, type, size, attributes, created_at, "
           "modified_at, accessed_at, sync_state, generation, hash) "
           "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    s.bindInt64(1, in.parentId);
    s.bindText(2, in.name);
    s.bindText(3, foldCase(in.name));
    s.bindInt(4, static_cast<int>(in.type));
    s.bindInt64(5, static_cast<std::int64_t>(in.size));
    s.bindInt64(6, static_cast<std::int64_t>(in.attributes));
    s.bindInt64(7, in.createdAt);
    s.bindInt64(8, in.modifiedAt);
    s.bindInt64(9, in.accessedAt);
    s.bindInt(10, static_cast<int>(in.sync));
    s.bindInt64(11, static_cast<std::int64_t>(in.generation));
    s.bindText(12, in.hash);
    if (s.step() != SQLITE_DONE) {
        impl_->fail(error, "cannot create node");
        return 0;
    }
    impl_->touch();
    return sqlite3_last_insert_rowid(impl_->db);
}

std::int64_t MetadataStore::insertNodeWithId(const Node& in, std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) {
        if (error) *error = "database is not open";
        return 0;
    }
    if (in.id <= 1 || in.parentId <= 0 || !isValidName(in.name)) {
        if (error) *error = "invalid explicit node id, parent or name";
        return 0;
    }
    {
        Stmt parent(impl_->db, "SELECT type FROM nodes WHERE id = ?");
        parent.bindInt64(1, in.parentId);
        if (!parent.row() || parent.integer(0) != static_cast<int>(NodeType::Directory)) {
            if (error) *error = "parent directory does not exist";
            return 0;
        }
    }
    Stmt s(impl_->db,
           "INSERT INTO nodes(id, parent_id, name, name_key, type, size, attributes, created_at, "
           "modified_at, accessed_at, sync_state, generation, hash) "
           "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    s.bindInt64(1, in.id);
    s.bindInt64(2, in.parentId);
    s.bindText(3, in.name);
    s.bindText(4, foldCase(in.name));
    s.bindInt(5, static_cast<int>(in.type));
    s.bindInt64(6, static_cast<std::int64_t>(in.size));
    s.bindInt64(7, static_cast<std::int64_t>(in.attributes));
    s.bindInt64(8, in.createdAt);
    s.bindInt64(9, in.modifiedAt);
    s.bindInt64(10, in.accessedAt);
    s.bindInt(11, static_cast<int>(in.sync));
    s.bindInt64(12, static_cast<std::int64_t>(in.generation));
    s.bindText(13, in.hash);
    if (s.step() != SQLITE_DONE) {
        impl_->fail(error, "cannot restore node");
        return 0;
    }
    impl_->touch();
    return in.id;
}

bool MetadataStore::updateNode(const Node& in, std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    Stmt s(impl_->db,
           "UPDATE nodes SET size = ?, attributes = ?, created_at = ?, modified_at = ?, "
           "accessed_at = ?, sync_state = ?, generation = ?, hash = ? WHERE id = ?");
    s.bindInt64(1, static_cast<std::int64_t>(in.size));
    s.bindInt64(2, static_cast<std::int64_t>(in.attributes));
    s.bindInt64(3, in.createdAt);
    s.bindInt64(4, in.modifiedAt);
    s.bindInt64(5, in.accessedAt);
    s.bindInt(6, static_cast<int>(in.sync));
    s.bindInt64(7, static_cast<std::int64_t>(in.generation));
    s.bindText(8, in.hash);
    s.bindInt64(9, in.id);
    if (s.step() != SQLITE_DONE) return impl_->fail(error, "cannot update node");
    if (sqlite3_changes(impl_->db) != 1) {
        if (error) *error = "node does not exist";
        return false;
    }
    impl_->touch();
    return true;
}

bool MetadataStore::renameNode(std::int64_t id, std::int64_t newParentId,
                               std::string_view newName, std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    if (id == kRootId) {
        if (error) *error = "the root directory cannot be moved or renamed";
        return false;
    }
    if (!isValidName(newName)) {
        if (error) *error = "invalid name";
        return false;
    }
    {
        Stmt parent(impl_->db, "SELECT type FROM nodes WHERE id = ?");
        parent.bindInt64(1, newParentId);
        if (!parent.row() || parent.integer(0) != static_cast<int>(NodeType::Directory)) {
            if (error) *error = "target parent directory does not exist";
            return false;
        }
    }
    // Refuse to move a directory inside its own subtree (would orphan a cycle).
    {
        std::int64_t cursor = newParentId;
        for (int guard = 0; guard < 100000; ++guard) {
            if (cursor == id) {
                if (error) *error = "cannot move a directory into its own subtree";
                return false;
            }
            if (cursor == kRootId || cursor <= 0) break;
            Stmt up(impl_->db, "SELECT parent_id FROM nodes WHERE id = ?");
            up.bindInt64(1, cursor);
            if (!up.row()) break;
            cursor = up.i64(0);
        }
    }
    Stmt s(impl_->db, "UPDATE nodes SET parent_id = ?, name = ?, name_key = ? WHERE id = ?");
    s.bindInt64(1, newParentId);
    s.bindText(2, newName);
    s.bindText(3, foldCase(newName));
    s.bindInt64(4, id);
    if (s.step() != SQLITE_DONE) return impl_->fail(error, "cannot rename or move node");
    if (sqlite3_changes(impl_->db) != 1) {
        if (error) *error = "node does not exist";
        return false;
    }
    impl_->touch();
    return true;
}

bool MetadataStore::deleteNodeTree(std::int64_t id, std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    if (id == kRootId) {
        if (error) *error = "the root directory cannot be deleted";
        return false;
    }
    Stmt s(impl_->db, "DELETE FROM nodes WHERE id = ?");
    s.bindInt64(1, id);
    if (s.step() != SQLITE_DONE) return impl_->fail(error, "cannot delete node");
    if (sqlite3_changes(impl_->db) == 0) {
        if (error) *error = "node does not exist";
        return false;
    }
    impl_->touch();
    return true;
}

// ---------------------------------------------------------------------------
// segments
// ---------------------------------------------------------------------------
bool MetadataStore::upsertSegment(const Segment& seg, std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    Stmt s(impl_->db,
           "INSERT INTO segments(node_id, seg_index, file_offset, length, state, remote_file_id, "
           "remote_chat_id, remote_message_id, uploaded_bytes, sha256, staging_path) "
           "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
           "ON CONFLICT(node_id, seg_index) DO UPDATE SET file_offset = excluded.file_offset, "
           "length = excluded.length, state = excluded.state, "
           "remote_file_id = excluded.remote_file_id, remote_chat_id = excluded.remote_chat_id, "
           "remote_message_id = excluded.remote_message_id, "
           "uploaded_bytes = excluded.uploaded_bytes, sha256 = excluded.sha256, "
           "staging_path = excluded.staging_path");
    s.bindInt64(1, seg.nodeId);
    s.bindInt64(2, static_cast<std::int64_t>(seg.index));
    s.bindInt64(3, static_cast<std::int64_t>(seg.fileOffset));
    s.bindInt64(4, static_cast<std::int64_t>(seg.length));
    s.bindInt(5, static_cast<int>(seg.state));
    s.bindText(6, seg.remoteFileId);
    s.bindInt64(7, seg.remoteChatId);
    s.bindInt64(8, seg.remoteMessageId);
    s.bindInt64(9, static_cast<std::int64_t>(seg.uploadedBytes));
    s.bindText(10, seg.sha256);
    s.bindText(11, seg.stagingPath);
    if (s.step() != SQLITE_DONE) return impl_->fail(error, "cannot store segment");
    impl_->touch();
    return true;
}

std::vector<Segment> MetadataStore::segments(std::int64_t nodeId) const {
    std::lock_guard lock(impl_->mu);
    std::vector<Segment> out;
    if (impl_->db == nullptr) return out;
    const std::string sql = std::string("SELECT ") + kSegmentCols +
                            " FROM segments WHERE node_id = ? ORDER BY seg_index";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt64(1, nodeId);
    while (s.row()) out.push_back(readSegment(s));
    return out;
}

std::optional<Segment> MetadataStore::segment(std::int64_t nodeId, std::uint32_t index) const {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return std::nullopt;
    const std::string sql = std::string("SELECT ") + kSegmentCols +
                            " FROM segments WHERE node_id = ? AND seg_index = ?";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt64(1, nodeId);
    s.bindInt64(2, static_cast<std::int64_t>(index));
    if (!s.row()) return std::nullopt;
    return readSegment(s);
}

std::vector<Segment> MetadataStore::segmentsInState(SegmentState state) const {
    std::lock_guard lock(impl_->mu);
    std::vector<Segment> out;
    if (impl_->db == nullptr) return out;
    const std::string sql = std::string("SELECT ") + kSegmentCols +
                            " FROM segments WHERE state = ? ORDER BY node_id, seg_index";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt(1, static_cast<int>(state));
    while (s.row()) out.push_back(readSegment(s));
    return out;
}

// ---------------------------------------------------------------------------
// chunks
// ---------------------------------------------------------------------------
bool MetadataStore::upsertChunk(const ChunkRecord& c, std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    Stmt s(impl_->db,
           "INSERT INTO chunks(node_id, seg_index, block_index, file_offset, length, sha256, state) "
           "VALUES (?, ?, ?, ?, ?, ?, ?) "
           "ON CONFLICT(node_id, seg_index, block_index) DO UPDATE SET "
           "file_offset = excluded.file_offset, length = excluded.length, "
           "sha256 = excluded.sha256, state = excluded.state");
    s.bindInt64(1, c.nodeId);
    s.bindInt64(2, static_cast<std::int64_t>(c.segmentIndex));
    s.bindInt64(3, static_cast<std::int64_t>(c.blockIndex));
    s.bindInt64(4, static_cast<std::int64_t>(c.fileOffset));
    s.bindInt64(5, static_cast<std::int64_t>(c.length));
    s.bindText(6, c.sha256);
    s.bindInt(7, static_cast<int>(c.state));
    if (s.step() != SQLITE_DONE) return impl_->fail(error, "cannot store chunk record");
    impl_->touch();
    return true;
}

std::vector<ChunkRecord> MetadataStore::chunks(std::int64_t nodeId, std::uint32_t segmentIndex) const {
    std::lock_guard lock(impl_->mu);
    std::vector<ChunkRecord> out;
    if (impl_->db == nullptr) return out;
    const std::string sql = std::string("SELECT ") + kChunkCols +
                            " FROM chunks WHERE node_id = ? AND seg_index = ? ORDER BY block_index";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt64(1, nodeId);
    s.bindInt64(2, static_cast<std::int64_t>(segmentIndex));
    while (s.row()) out.push_back(readChunk(s));
    return out;
}

std::vector<ChunkRecord> MetadataStore::chunksForNode(std::int64_t nodeId) const {
    std::lock_guard lock(impl_->mu);
    std::vector<ChunkRecord> out;
    if (impl_->db == nullptr) return out;
    const std::string sql = std::string("SELECT ") + kChunkCols +
                            " FROM chunks WHERE node_id = ? ORDER BY seg_index, block_index";
    Stmt s(impl_->db, sql.c_str());
    s.bindInt64(1, nodeId);
    while (s.row()) out.push_back(readChunk(s));
    return out;
}

bool MetadataStore::deleteSegments(std::int64_t nodeId, std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    {
        Stmt s(impl_->db, "DELETE FROM chunks WHERE node_id = ?");
        s.bindInt64(1, nodeId);
        if (s.step() != SQLITE_DONE) return impl_->fail(error, "cannot delete chunks");
    }
    Stmt s(impl_->db, "DELETE FROM segments WHERE node_id = ?");
    s.bindInt64(1, nodeId);
    if (s.step() != SQLITE_DONE) return impl_->fail(error, "cannot delete segments");
    impl_->touch();
    return true;
}

// ---------------------------------------------------------------------------
// transactions
// ---------------------------------------------------------------------------
bool MetadataStore::beginTransaction(std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    return impl_->exec("BEGIN IMMEDIATE", error);
}

bool MetadataStore::commitTransaction(std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    return impl_->exec("COMMIT", error);
}

bool MetadataStore::rollbackTransaction(std::string* error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    return impl_->exec("ROLLBACK", error);
}

bool MetadataStore::runInTransaction(const std::function<bool()>& body, std::string* error) {
    // The lock is held for the whole transaction: the mutex is recursive, so
    // the body's own upsert calls re-enter on this thread while every other
    // thread waits until the COMMIT/ROLLBACK. Without this, another worker's
    // autocommit statement would be swept into this transaction and rolled
    // back with it.
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return impl_->fail(error, "database is not open");
    if (!impl_->exec("BEGIN IMMEDIATE", error)) return false;
    bool commit = false;
    try {
        commit = body();
    } catch (...) {
        (void)impl_->exec("ROLLBACK", nullptr);
        throw;
    }
    if (!commit) {
        (void)impl_->exec("ROLLBACK", nullptr);
        return false;
    }
    if (!impl_->exec("COMMIT", error)) {
        (void)impl_->exec("ROLLBACK", nullptr);
        return false;
    }
    impl_->touch();
    return true;
}

std::uint64_t MetadataStore::mutationVersion() const {
    std::lock_guard lock(impl_->mu);
    return impl_->version;
}

// ---------------------------------------------------------------------------
// accounting
// ---------------------------------------------------------------------------
std::uint64_t MetadataStore::syncedBytes() const {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return 0;
    Stmt s(impl_->db, "SELECT COALESCE(SUM(size), 0) FROM nodes WHERE type = 0 AND sync_state = ?");
    s.bindInt(1, static_cast<int>(SyncState::Synced));
    return s.row() ? static_cast<std::uint64_t>(s.i64(0)) : 0;
}

std::uint64_t MetadataStore::pendingBytes() const {
    std::lock_guard lock(impl_->mu);
    if (impl_->db == nullptr) return 0;
    Stmt s(impl_->db, "SELECT COALESCE(SUM(size), 0) FROM nodes WHERE type = 0 AND sync_state != ?");
    s.bindInt(1, static_cast<int>(SyncState::Synced));
    return s.row() ? static_cast<std::uint64_t>(s.i64(0)) : 0;
}

}  // namespace nyxo::metadata
