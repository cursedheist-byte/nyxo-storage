#include <gtest/gtest.h>

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <random>
#include <string>

#include "nyxo/env.h"
#include "nyxo/metadata/store.h"

using namespace nyxo::metadata;

namespace {

std::filesystem::path testRoot() {
    if (const auto env = nyxo::envVar("NYXO_TEST_DIR"); !env.empty()) return env;
    return std::filesystem::temp_directory_path() / "nyxo-tests";
}

struct TempDb {
    std::filesystem::path dir;
    std::filesystem::path file;

    TempDb() {
        std::random_device rd;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = testRoot() / ("meta-" + std::to_string(stamp) + "-" + std::to_string(rd() % 100000));
        std::filesystem::create_directories(dir);
        file = dir / "nyxo.db";
    }
    ~TempDb() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    std::string path() const { return file.string(); }
};

Node fileNode(std::int64_t parent, std::string name, std::uint64_t size = 0) {
    Node n;
    n.parentId = parent;
    n.name = std::move(name);
    n.type = NodeType::File;
    n.size = size;
    n.attributes = kAttrArchive;
    n.createdAt = 1000;
    n.modifiedAt = 2000;
    n.accessedAt = 3000;
    n.sync = SyncState::LocalPending;
    return n;
}

Node dirNode(std::int64_t parent, std::string name) {
    Node n;
    n.parentId = parent;
    n.name = std::move(name);
    n.type = NodeType::Directory;
    n.attributes = kAttrDirectory;
    n.sync = SyncState::Synced;
    return n;
}

std::string err;

}  // namespace

TEST(Metadata, OpenCreatesSchemaAndRoot) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;
    EXPECT_TRUE(store.isOpen());
    EXPECT_EQ(store.schemaVersion(), kSchemaVersion);

    const auto root = store.node(kRootId);
    ASSERT_TRUE(root.has_value());
    EXPECT_EQ(root->type, NodeType::Directory);
    EXPECT_EQ(root->parentId, kRootId);
    EXPECT_TRUE(store.children(kRootId).empty());

    std::string report;
    EXPECT_TRUE(store.checkIntegrity(&report)) << report;
}

TEST(Metadata, ChildLookupIsCaseInsensitiveAndDuplicatesRejected) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    const auto id = store.insertNode(fileNode(kRootId, "Report.txt", 11), &err);
    ASSERT_NE(id, 0) << err;

    const auto found = store.child(kRootId, "report.TXT");
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->id, id);
    EXPECT_EQ(found->name, "Report.txt");  // original casing preserved

    EXPECT_EQ(store.insertNode(fileNode(kRootId, "REPORT.TXT"), &err), 0);
    EXPECT_FALSE(err.empty());
}

TEST(Metadata, RejectsInvalidNames) {
    EXPECT_TRUE(MetadataStore::isValidName("normal name.txt"));
    EXPECT_TRUE(MetadataStore::isValidName("файл 日本語 😀.bin"));
    EXPECT_FALSE(MetadataStore::isValidName(""));
    EXPECT_FALSE(MetadataStore::isValidName("."));
    EXPECT_FALSE(MetadataStore::isValidName(".."));
    EXPECT_FALSE(MetadataStore::isValidName("a/b"));
    EXPECT_FALSE(MetadataStore::isValidName("a\\b"));
    EXPECT_FALSE(MetadataStore::isValidName("bad:name"));
    EXPECT_FALSE(MetadataStore::isValidName("trailing "));
    EXPECT_FALSE(MetadataStore::isValidName("trailing."));
    EXPECT_FALSE(MetadataStore::isValidName(std::string("ctrl\x01name")));
    EXPECT_FALSE(MetadataStore::isValidName(std::string(256, 'a')));

    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;
    EXPECT_EQ(store.insertNode(fileNode(kRootId, "bad/name"), &err), 0);
}

TEST(Metadata, UnicodeNamesRoundTrip) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    const std::string name = "документ_日本語_😀.txt";
    const auto id = store.insertNode(fileNode(kRootId, name), &err);
    ASSERT_NE(id, 0) << err;

    const auto found = store.child(kRootId, name);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->name, name);
}

TEST(Metadata, RenameAndMoveWithCycleProtection) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    const auto a = store.insertNode(dirNode(kRootId, "A"), &err);
    const auto b = store.insertNode(dirNode(kRootId, "B"), &err);
    const auto sub = store.insertNode(dirNode(a, "sub"), &err);
    const auto f = store.insertNode(fileNode(a, "note.txt"), &err);
    ASSERT_NE(f, 0);

    // Rename in place.
    ASSERT_TRUE(store.renameNode(f, a, "renamed.txt", &err)) << err;
    EXPECT_FALSE(store.child(a, "note.txt").has_value());
    EXPECT_TRUE(store.child(a, "renamed.txt").has_value());

    // Move to another directory.
    ASSERT_TRUE(store.renameNode(f, b, "renamed.txt", &err)) << err;
    ASSERT_EQ(store.child(b, "renamed.txt")->id, f);
    EXPECT_FALSE(store.child(a, "renamed.txt").has_value());

    // Name collision in the target directory.
    ASSERT_NE(store.insertNode(fileNode(b, "other.txt"), &err), 0);
    EXPECT_FALSE(store.renameNode(f, b, "OTHER.TXT", &err));
    EXPECT_FALSE(err.empty());

    // Moving a directory into its own subtree must be refused.
    err.clear();
    EXPECT_FALSE(store.renameNode(a, sub, "A", &err));
    EXPECT_NE(err.find("subtree"), std::string::npos);

    // The root cannot be renamed.
    EXPECT_FALSE(store.renameNode(kRootId, kRootId, "x", &err));
}

TEST(Metadata, DeleteNodeTreeCascades) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    const auto dir = store.insertNode(dirNode(kRootId, "victim"), &err);
    const auto sub = store.insertNode(dirNode(dir, "sub"), &err);
    const auto f = store.insertNode(fileNode(sub, "data.bin", 8), &err);
    ASSERT_NE(f, 0);

    Segment seg;
    seg.nodeId = f;
    seg.index = 0;
    seg.fileOffset = 0;
    seg.length = 8;
    seg.state = SegmentState::Confirmed;
    seg.remoteFileId = "123";
    seg.remoteChatId = 42;
    seg.remoteMessageId = 7;
    seg.sha256 = "abc";
    ASSERT_TRUE(store.upsertSegment(seg, &err)) << err;

    ChunkRecord c;
    c.nodeId = f;
    c.segmentIndex = 0;
    c.blockIndex = 0;
    c.fileOffset = 0;
    c.length = 8;
    c.sha256 = "abc";
    ASSERT_TRUE(store.upsertChunk(c, &err)) << err;

    ASSERT_TRUE(store.deleteNodeTree(dir, &err)) << err;
    EXPECT_FALSE(store.node(dir).has_value());
    EXPECT_FALSE(store.node(sub).has_value());
    EXPECT_FALSE(store.node(f).has_value());
    EXPECT_TRUE(store.segments(f).empty());
    EXPECT_TRUE(store.chunksForNode(f).empty());

    EXPECT_FALSE(store.deleteNodeTree(kRootId, &err));
    EXPECT_FALSE(store.deleteNodeTree(999999, &err));
}

TEST(Metadata, SegmentsAndChunksRoundTrip) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    constexpr std::uint64_t MiB = 1024 * 1024;
    const auto f = store.insertNode(fileNode(kRootId, "big.bin", 10 * MiB), &err);
    ASSERT_NE(f, 0);

    for (std::uint32_t i = 0; i < 3; ++i) {
        Segment seg;
        seg.nodeId = f;
        seg.index = i;
        seg.fileOffset = i * 4 * MiB;
        seg.length = (i == 2) ? 2 * MiB : 4 * MiB;
        seg.state = SegmentState::Pending;
        seg.sha256 = "hash" + std::to_string(i);
        ASSERT_TRUE(store.upsertSegment(seg, &err)) << err;
    }
    EXPECT_EQ(store.segments(f).size(), 3u);
    EXPECT_EQ(store.segment(f, 2)->length, 2 * MiB);
    EXPECT_FALSE(store.segment(f, 3).has_value());

    // Upsert updates in place.
    auto last = *store.segment(f, 2);
    last.state = SegmentState::Confirmed;
    last.remoteFileId = "987654";
    last.remoteChatId = 42;
    last.remoteMessageId = 100;
    last.uploadedBytes = last.length;
    ASSERT_TRUE(store.upsertSegment(last, &err)) << err;
    EXPECT_EQ(store.segments(f).size(), 3u);
    EXPECT_EQ(store.segmentsInState(SegmentState::Confirmed).size(), 1u);
    EXPECT_EQ(store.segment(f, 2)->remoteFileId, "987654");

    ChunkRecord c;
    c.nodeId = f;
    c.segmentIndex = 2;
    c.blockIndex = 1;
    c.fileOffset = 8 * MiB;
    c.length = 2 * MiB;
    c.sha256 = "blockhash";
    ASSERT_TRUE(store.upsertChunk(c, &err)) << err;
    const auto chunks = store.chunks(f, 2);
    ASSERT_EQ(chunks.size(), 1u);
    EXPECT_EQ(chunks[0].sha256, "blockhash");
    EXPECT_EQ(chunks[0].state, ChunkState::Verified);

    // Chunk for a segment that does not exist is rejected by the foreign key.
    ChunkRecord orphan = c;
    orphan.segmentIndex = 9;
    EXPECT_FALSE(store.upsertChunk(orphan, &err));

    // Segment for a node that does not exist is rejected too.
    Segment bad;
    bad.nodeId = 999999;
    bad.length = 1;
    EXPECT_FALSE(store.upsertSegment(bad, &err));

    std::string report;
    EXPECT_TRUE(store.checkIntegrity(&report)) << report;
}

TEST(Metadata, IntegrityDetectsUnconfirmedRemoteReference) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    const auto f = store.insertNode(fileNode(kRootId, "liar.bin", 4096), &err);
    Segment seg;
    seg.nodeId = f;
    seg.index = 0;
    seg.fileOffset = 0;
    seg.length = 4096;
    seg.state = SegmentState::Confirmed;  // but no remote id / message id!
    ASSERT_TRUE(store.upsertSegment(seg, &err)) << err;

    std::string report;
    EXPECT_FALSE(store.checkIntegrity(&report));
    EXPECT_NE(report.find("confirmed without remote reference"), std::string::npos) << report;
}

TEST(Metadata, IntegrityDetectsSegmentGap) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    constexpr std::uint64_t MiB = 1024 * 1024;
    const auto f = store.insertNode(fileNode(kRootId, "gap.bin", 10 * MiB), &err);

    Segment a;
    a.nodeId = f;
    a.index = 0;
    a.fileOffset = 0;
    a.length = 4 * MiB;
    ASSERT_TRUE(store.upsertSegment(a, &err)) << err;

    Segment b;
    b.nodeId = f;
    b.index = 2;  // index 1 is missing, and offset has a hole
    b.fileOffset = 8 * MiB;
    b.length = 2 * MiB;
    ASSERT_TRUE(store.upsertSegment(b, &err)) << err;

    std::string report;
    EXPECT_FALSE(store.checkIntegrity(&report));
    EXPECT_NE(report.find("missing segment"), std::string::npos) << report;
    EXPECT_NE(report.find("does not continue"), std::string::npos) << report;
}

TEST(Metadata, TransactionsRollBackAndCommit) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    ASSERT_TRUE(store.beginTransaction(&err)) << err;
    const auto rolledBack = store.insertNode(fileNode(kRootId, "ghost.txt"), &err);
    ASSERT_NE(rolledBack, 0);
    ASSERT_TRUE(store.rollbackTransaction(&err)) << err;
    EXPECT_FALSE(store.node(rolledBack).has_value());

    ASSERT_TRUE(store.beginTransaction(&err)) << err;
    const auto kept = store.insertNode(fileNode(kRootId, "kept.txt"), &err);
    ASSERT_TRUE(store.commitTransaction(&err)) << err;
    EXPECT_TRUE(store.node(kept).has_value());
}

TEST(Metadata, AccountingSeparatesSyncedAndPending) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    Node synced = fileNode(kRootId, "synced.bin", 1000);
    synced.sync = SyncState::Synced;
    ASSERT_NE(store.insertNode(synced, &err), 0);
    ASSERT_NE(store.insertNode(fileNode(kRootId, "pending.bin", 250), &err), 0);
    Node uploading = fileNode(kRootId, "uploading.bin", 500);
    uploading.sync = SyncState::Uploading;
    ASSERT_NE(store.insertNode(uploading, &err), 0);
    ASSERT_NE(store.insertNode(dirNode(kRootId, "folder"), &err), 0);

    EXPECT_EQ(store.syncedBytes(), 1000u);
    EXPECT_EQ(store.pendingBytes(), 750u);
}

TEST(Metadata, ReopenPersistsAndIntegrityHolds) {
    const TempDb tmp;
    {
        MetadataStore store;
        ASSERT_TRUE(store.open(tmp.path(), &err)) << err;
        ASSERT_NE(store.insertNode(fileNode(kRootId, "persist.txt", 5), &err), 0);
        store.close();
        EXPECT_FALSE(store.isOpen());
    }
    {
        MetadataStore store;
        ASSERT_TRUE(store.open(tmp.path(), &err)) << err;
        EXPECT_TRUE(store.child(kRootId, "persist.txt").has_value());
        std::string report;
        EXPECT_TRUE(store.checkIntegrity(&report)) << report;
    }
}

TEST(Metadata, NewerSchemaVersionIsRejected) {
    TempDb tmp;
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(tmp.path().c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "PRAGMA user_version=99", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(raw);

    MetadataStore store;
    err.clear();
    EXPECT_FALSE(store.open(tmp.path(), &err));
    EXPECT_NE(err.find("newer"), std::string::npos) << err;
    EXPECT_FALSE(store.isOpen());
}

TEST(Metadata, UpdateNodePersistsFields) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;

    const auto id = store.insertNode(fileNode(kRootId, "doc.txt", 10), &err);
    auto n = *store.node(id);
    n.size = 20;
    n.sync = SyncState::Synced;
    n.generation = 2;
    n.hash = "deadbeef";
    n.modifiedAt = 9999;
    ASSERT_TRUE(store.updateNode(n, &err)) << err;

    const auto reread = *store.node(id);
    EXPECT_EQ(reread.size, 20u);
    EXPECT_EQ(reread.sync, SyncState::Synced);
    EXPECT_EQ(reread.generation, 2u);
    EXPECT_EQ(reread.hash, "deadbeef");
    EXPECT_EQ(reread.modifiedAt, 9999);

    n.id = 999999;
    EXPECT_FALSE(store.updateNode(n, &err));
}

TEST(Metadata, RunInTransactionCommitsAndRollsBackAtomically) {
    TempDb tmp;
    MetadataStore store;
    ASSERT_TRUE(store.open(tmp.path(), &err)) << err;
    const auto versionBefore = store.mutationVersion();

    ASSERT_TRUE(store.runInTransaction(
        [&] {
            const auto dir = store.insertNode(dirNode(kRootId, "batch"), &err);
            if (dir == 0) return false;
            return store.insertNode(fileNode(dir, "one.txt", 10), &err) != 0;
        },
        &err))
        << err;
    EXPECT_GT(store.mutationVersion(), versionBefore);
    const auto batch = store.child(kRootId, "batch");
    ASSERT_TRUE(batch.has_value());
    ASSERT_TRUE(store.child(batch->id, "one.txt").has_value());

    // A failing body must leave no partial rows behind.
    std::string bodyError;
    EXPECT_FALSE(store.runInTransaction(
        [&] {
            if (store.insertNode(fileNode(kRootId, "rolled-back.txt", 5), &err) == 0) return false;
            bodyError = "simulated failure";
            return false;
        },
        &err));
    EXPECT_TRUE(store.child(kRootId, "rolled-back.txt") == std::nullopt);
    EXPECT_EQ(store.children(kRootId).size(), 1u);

    // An insertNodeWithId keeps the explicit id and participates in the same
    // transaction discipline.
    Node explicitNode = fileNode(kRootId, "fixed-id.txt", 7);
    explicitNode.id = 4242;
    std::int64_t inserted = 0;
    ASSERT_TRUE(store.runInTransaction(
        [&] { return (inserted = store.insertNodeWithId(explicitNode, &err)) != 0; }, &err))
        << err;
    EXPECT_EQ(inserted, 4242);
    EXPECT_TRUE(store.node(4242).has_value());

    std::string report;
    EXPECT_TRUE(store.checkIntegrity(&report)) << report;
}
