#include "nyxo/vault/vault.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <utility>

#include "nyxo/security/hash.h"

namespace nyxo::vault {
namespace {

using json = nlohmann::json;
using metadata::ChunkRecord;
using metadata::ChunkState;
using metadata::Node;
using metadata::NodeType;
using metadata::Segment;
using metadata::SegmentState;
using metadata::SyncState;

constexpr std::string_view kArchiveMagic = "NYXOVLT1";
constexpr std::size_t kMagicSize = 8;
constexpr std::size_t kSaltSize = 16;
constexpr std::size_t kHeaderBeforeWrap = 36;  // magic + account + iterations + salt
constexpr std::size_t kHeaderSize = 96;        // + wrap nonce + wrapped key + tag
constexpr std::size_t kKeyBlobOffset = 48;

bool setError(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void appendBytes(std::vector<std::byte>& out, const void* data, std::size_t size) {
    const auto* p = static_cast<const std::byte*>(data);
    out.insert(out.end(), p, p + size);
}

void appendU32(std::vector<std::byte>& out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((value >> (i * 8)) & 0xff));
    }
}

void appendU64(std::vector<std::byte>& out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::byte>((value >> (i * 8)) & 0xff));
    }
}

std::uint32_t readU32(const std::byte* p) {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= static_cast<std::uint32_t>(std::to_integer<unsigned char>(p[i])) << (i * 8);
    }
    return v;
}

std::uint64_t readU64(const std::byte* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(std::to_integer<unsigned char>(p[i])) << (i * 8);
    }
    return v;
}

std::span<const std::byte> slice(std::span<const std::byte> data, std::size_t offset,
                                 std::size_t length) {
    return data.subspan(offset, length);
}

void wipeKey(security::MasterKey& key) { key.wipe(); }

void wipeBytes(std::vector<std::uint8_t>& bytes) {
    if (!bytes.empty()) std::memset(bytes.data(), 0, bytes.size());
    bytes.clear();
}

std::string dumpJson(const json& j) {
    try {
        return j.dump(-1, ' ', false, json::error_handler_t::replace);
    } catch (...) {
        return {};
    }
}

std::uint64_t captionAccount(std::string_view caption, bool* ok) {
    if (ok) *ok = false;
    if (!caption.starts_with(kCaptionPrefix)) return 0;
    std::size_t pos = 0;
    while (pos < caption.size()) {
        while (pos < caption.size() && caption[pos] == ' ') ++pos;
        const std::size_t end = caption.find(' ', pos);
        const std::string_view token =
            caption.substr(pos, end == std::string_view::npos ? caption.size() - pos : end - pos);
        if (token.starts_with("acct=")) {
            const std::string_view digits = token.substr(5);
            if (digits.empty()) return 0;
            std::uint64_t value = 0;
            for (char c : digits) {
                if (c < '0' || c > '9') return 0;
                value = value * 10 + static_cast<std::uint64_t>(c - '0');
            }
            if (ok) *ok = true;
            return value;
        }
        if (end == std::string_view::npos) break;
        pos = end + 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Snapshot JSON
// ---------------------------------------------------------------------------
bool buildSnapshotJsonImpl(const metadata::MetadataStore& store, std::uint64_t accountId,
                           std::string& out, std::string* error) {
    const std::vector<Node> all = store.allNodes();
    json root;
    root["v"] = kSnapshotVersion;
    root["account"] = accountId;
    root["created_at"] = nowMs();
    json nodes = json::array();

    for (const Node& node : all) {
        if (node.id == metadata::kRootId) continue;
        if (node.type == NodeType::File && node.sync != SyncState::Synced) continue;

        json item;
        item["id"] = node.id;
        item["parent_id"] = node.parentId;
        item["name"] = node.name;
        item["type"] = static_cast<int>(node.type);
        item["size"] = node.size;
        item["attributes"] = node.attributes;
        item["created_at"] = node.createdAt;
        item["modified_at"] = node.modifiedAt;
        item["accessed_at"] = node.accessedAt;
        item["generation"] = node.generation;
        item["hash"] = node.hash;

        if (node.type == NodeType::File) {
            const std::vector<Segment> segments = store.segments(node.id);
            std::vector<ChunkRecord> allChunks = store.chunksForNode(node.id);
            json js = json::array();
            json jc = json::array();
            std::uint64_t cursor = 0;
            std::uint32_t expectedIndex = 0;
            std::size_t chunkCursor = 0;
            bool valid = true;
            for (const Segment& seg : segments) {
                if (seg.state != SegmentState::Confirmed || seg.index != expectedIndex ||
                    seg.fileOffset != cursor || seg.remoteFileId.empty() ||
                    seg.remoteChatId == 0 || seg.remoteMessageId == 0) {
                    valid = false;
                    break;
                }
                json s;
                s["index"] = seg.index;
                s["file_offset"] = seg.fileOffset;
                s["length"] = seg.length;
                s["state"] = static_cast<int>(seg.state);
                s["remote_file_id"] = seg.remoteFileId;
                s["remote_chat_id"] = seg.remoteChatId;
                s["remote_message_id"] = seg.remoteMessageId;
                s["uploaded_bytes"] = seg.uploadedBytes;
                s["sha256"] = seg.sha256;
                js.push_back(std::move(s));

                // Every block must have a Verified chunk record whose SHA-256
                // will be checked on read, and the chunks must cover the
                // segment exactly; an incomplete record is not restorable.
                std::uint64_t localCursor = 0;
                std::uint32_t expectedBlock = 0;
                while (chunkCursor < allChunks.size() &&
                       allChunks[chunkCursor].segmentIndex == seg.index) {
                    const ChunkRecord& c = allChunks[chunkCursor++];
                    if (c.state != ChunkState::Verified || c.blockIndex != expectedBlock ||
                        c.fileOffset != cursor + localCursor || c.sha256.empty()) {
                        valid = false;
                        break;
                    }
                    localCursor += c.length;
                    ++expectedBlock;
                    json jch;
                    jch["seg_index"] = c.segmentIndex;
                    jch["block_index"] = c.blockIndex;
                    jch["file_offset"] = c.fileOffset;
                    jch["length"] = c.length;
                    jch["sha256"] = c.sha256;
                    jch["state"] = static_cast<int>(c.state);
                    jc.push_back(std::move(jch));
                }
                if (!valid || localCursor != seg.length) {
                    valid = false;
                    break;
                }
                cursor = seg.fileOffset + seg.length;
                ++expectedIndex;
            }
            if (chunkCursor != allChunks.size()) valid = false;
            if (cursor != node.size) valid = false;
            // A non-empty file with no segments is not a complete snapshot.
            if (node.size > 0 && segments.empty()) valid = false;
            if (!valid) continue;  // skip an inconsistent file, never a partial one

            item["segments"] = std::move(js);
            item["chunks"] = std::move(jc);
        }
        nodes.push_back(std::move(item));
    }
    root["nodes"] = std::move(nodes);
    out = dumpJson(root);
    if (out.empty()) return setError(error, "could not serialize vault snapshot");
    return true;
}

// ---------------------------------------------------------------------------
// Restore structures
// ---------------------------------------------------------------------------
struct SnapChunk {
    std::uint32_t segmentIndex = 0;
    std::uint32_t blockIndex = 0;
    std::uint64_t fileOffset = 0;
    std::uint32_t length = 0;
    std::string sha256;
    ChunkState state = ChunkState::Verified;
};

struct SnapSegment {
    std::uint32_t index = 0;
    std::uint64_t fileOffset = 0;
    std::uint64_t length = 0;
    std::string remoteFileId;
    std::int64_t remoteChatId = 0;
    std::int64_t remoteMessageId = 0;
    std::uint64_t uploadedBytes = 0;
    std::string sha256;
};

struct SnapNode {
    Node node;
    std::vector<SnapSegment> segments;
    std::vector<SnapChunk> chunks;
};

bool parseInt64(const json& j, const char* key, std::int64_t& out) {
    if (!j.contains(key) || !j[key].is_number_integer()) return false;
    try {
        out = j[key].get<std::int64_t>();
        return true;
    } catch (...) {
        return false;
    }
}

bool parseUInt64(const json& j, const char* key, std::uint64_t& out) {
    if (!j.contains(key) || !j[key].is_number_unsigned()) {
        // Some producers may store non-negative values as signed; accept them.
        if (!j.contains(key) || !j[key].is_number_integer()) return false;
        try {
            const auto v = j[key].get<std::int64_t>();
            if (v < 0) return false;
            out = static_cast<std::uint64_t>(v);
            return true;
        } catch (...) {
            return false;
        }
    }
    try {
        out = j[key].get<std::uint64_t>();
        return true;
    } catch (...) {
        return false;
    }
}

bool parseSnapshots(std::string_view snapshotJson, std::uint64_t expectedAccountId,
                    std::vector<SnapNode>& out, std::string* error) {
    json doc;
    try {
        doc = json::parse(snapshotJson.begin(), snapshotJson.end());
    } catch (...) {
        return setError(error, "vault snapshot is not valid JSON");
    }
    if (!doc.is_object()) return setError(error, "vault snapshot is not an object");
    std::int64_t version = 0;
    if (!parseInt64(doc, "v", version) || version != kSnapshotVersion) {
        return setError(error, "unsupported vault snapshot version");
    }
    std::uint64_t account = 0;
    if (!parseUInt64(doc, "account", account) || account != expectedAccountId) {
        return setError(error, "vault snapshot belongs to a different Telegram account");
    }
    if (!doc.contains("nodes") || !doc["nodes"].is_array()) {
        return setError(error, "vault snapshot has no node list");
    }

    std::set<std::int64_t> seenIds{metadata::kRootId};
    for (const auto& item : doc["nodes"]) {
        if (!item.is_object()) return setError(error, "malformed node in vault snapshot");
        SnapNode sn;
        Node& n = sn.node;
        std::int64_t i64 = 0;
        if (!parseInt64(item, "id", n.id) || n.id <= metadata::kRootId) {
            return setError(error, "vault snapshot contains an invalid node id");
        }
        if (!seenIds.insert(n.id).second) {
            return setError(error, "vault snapshot contains a duplicate node id");
        }
        if (!parseInt64(item, "parent_id", n.parentId) || n.parentId <= 0) {
            return setError(error, "vault snapshot contains an invalid parent id");
        }
        if (!item.contains("name") || !item["name"].is_string()) {
            return setError(error, "vault snapshot node has no name");
        }
        n.name = item["name"].get<std::string>();
        if (!metadata::MetadataStore::isValidName(n.name)) {
            return setError(error, "vault snapshot node has an invalid name");
        }
        if (!parseInt64(item, "type", i64) || (i64 != 0 && i64 != 1)) {
            return setError(error, "vault snapshot node has an invalid type");
        }
        n.type = i64 == 1 ? NodeType::Directory : NodeType::File;
        std::uint64_t u64 = 0;
        if (!parseUInt64(item, "size", u64)) return setError(error, "vault snapshot node has no size");
        n.size = u64;
        if (!parseUInt64(item, "attributes", u64)) return setError(error, "vault snapshot node has no attributes");
        n.attributes = static_cast<std::uint32_t>(u64);
        if (!parseInt64(item, "created_at", n.createdAt) ||
            !parseInt64(item, "modified_at", n.modifiedAt) ||
            !parseInt64(item, "accessed_at", n.accessedAt)) {
            return setError(error, "vault snapshot node has invalid timestamps");
        }
        if (!parseUInt64(item, "generation", u64) || u64 == 0) n.generation = 1;
        else n.generation = u64;
        if (item.contains("hash") && item["hash"].is_string()) n.hash = item["hash"].get<std::string>();

        if (n.type == NodeType::File) {
            n.sync = SyncState::Synced;
            if (item.contains("segments") && item["segments"].is_array()) {
                for (const auto& sj : item["segments"]) {
                    if (!sj.is_object()) return setError(error, "malformed segment in vault snapshot");
                    SnapSegment s;
                    std::int64_t v = 0;
                    if (!parseInt64(sj, "index", v) || v < 0) return setError(error, "invalid segment index");
                    s.index = static_cast<std::uint32_t>(v);
                    if (!parseUInt64(sj, "file_offset", s.fileOffset) ||
                        !parseUInt64(sj, "length", s.length)) {
                        return setError(error, "invalid segment range");
                    }
                    if (!parseInt64(sj, "state", v) || v != static_cast<int>(SegmentState::Confirmed)) {
                        return setError(error, "vault snapshot contains an unconfirmed segment");
                    }
                    if (!sj.contains("remote_file_id") || !sj["remote_file_id"].is_string() ||
                        !parseInt64(sj, "remote_chat_id", s.remoteChatId) ||
                        !parseInt64(sj, "remote_message_id", s.remoteMessageId)) {
                        return setError(error, "segment is missing its Telegram reference");
                    }
                    s.remoteFileId = sj["remote_file_id"].get<std::string>();
                    if (s.remoteFileId.empty() || s.remoteChatId == 0 || s.remoteMessageId == 0) {
                        return setError(error, "segment has an empty Telegram reference");
                    }
                    if (!parseUInt64(sj, "uploaded_bytes", s.uploadedBytes)) s.uploadedBytes = s.length;
                    if (sj.contains("sha256") && sj["sha256"].is_string()) s.sha256 = sj["sha256"].get<std::string>();
                    sn.segments.push_back(std::move(s));
                }
            }
            if (item.contains("chunks") && item["chunks"].is_array()) {
                for (const auto& cj : item["chunks"]) {
                    if (!cj.is_object()) return setError(error, "malformed chunk in vault snapshot");
                    SnapChunk c;
                    std::int64_t v = 0;
                    if (!parseInt64(cj, "seg_index", v) || v < 0) return setError(error, "invalid chunk segment");
                    c.segmentIndex = static_cast<std::uint32_t>(v);
                    if (!parseInt64(cj, "block_index", v) || v < 0) return setError(error, "invalid chunk block");
                    c.blockIndex = static_cast<std::uint32_t>(v);
                    std::uint64_t u = 0;
                    if (!parseUInt64(cj, "file_offset", u)) return setError(error, "invalid chunk offset");
                    c.fileOffset = u;
                    if (!parseUInt64(cj, "length", u) || u == 0 || u > 0xffffffffull) {
                        return setError(error, "invalid chunk length");
                    }
                    c.length = static_cast<std::uint32_t>(u);
                    if (!cj.contains("sha256") || !cj["sha256"].is_string()) {
                        return setError(error, "chunk is missing its digest");
                    }
                    c.sha256 = cj["sha256"].get<std::string>();
                    if (c.sha256.empty()) return setError(error, "chunk has an empty digest");
                    if (!parseInt64(cj, "state", v) || v < 0 || v > 2) {
                        return setError(error, "chunk has an invalid state");
                    }
                    c.state = static_cast<ChunkState>(v);
                    sn.chunks.push_back(std::move(c));
                }
            }
            if (n.size == 0 && (!sn.segments.empty() || !sn.chunks.empty())) {
                return setError(error, "zero-length file carries segments");
            }
            if (n.size > 0 && sn.segments.empty()) {
                return setError(error, "file is missing its segments");
            }
        } else {
            n.sync = SyncState::LocalPending;
        }
        out.push_back(std::move(sn));
    }
    std::sort(out.begin(), out.end(), [](const SnapNode& a, const SnapNode& b) {
        return a.node.id < b.node.id;
    });
    return true;
}

std::string collisionName(const std::string& base, int attempt) {
    const std::string suffix = attempt <= 1 ? " (restored)" : std::format(" (restored {})", attempt);
    std::string name = base;
    if (name.size() + suffix.size() > 255) {
        name.resize(255 > suffix.size() ? 255 - suffix.size() : 0);
        // Do not leave a trailing space or dot before the suffix.
        while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.pop_back();
        if (name.empty()) name = "restored";
    }
    return name + suffix;
}

bool restoreSnapshotImpl(metadata::MetadataStore& store, std::string_view snapshotJson,
                         std::uint64_t expectedAccountId, std::size_t* nodesRestored,
                         bool* hadLocalNodes, std::vector<std::string>* warnings,
                         std::string* error) {
    if (nodesRestored) *nodesRestored = 0;
    if (hadLocalNodes) *hadLocalNodes = false;

    std::vector<SnapNode> snap;
    if (!parseSnapshots(snapshotJson, expectedAccountId, snap, error)) return false;

    std::string bodyError;
    std::size_t restored = 0;
    std::size_t skippedUnresolved = 0;
    std::vector<std::string> localWarnings;
    bool localHadNodes = false;

    const bool committed = store.runInTransaction(
        [&]() -> bool {
            const std::vector<Node> localNodes = store.allNodes();
            std::map<std::int64_t, Node> localById;
            std::map<std::pair<std::int64_t, std::string>, std::int64_t> childByName;
            for (const Node& n : localNodes) {
                localById[n.id] = n;
                if (n.id != metadata::kRootId) {
                    localHadNodes = true;
                    childByName[{n.parentId, metadata::MetadataStore::foldCase(n.name)}] = n.id;
                }
            }

            std::map<std::int64_t, std::int64_t> mapped;
            mapped[metadata::kRootId] = metadata::kRootId;
            std::vector<bool> done(snap.size(), false);
            std::size_t remaining = snap.size();

            const auto importContent = [&](const SnapNode& sn, std::int64_t localId) -> bool {
                for (const SnapSegment& s : sn.segments) {
                    Segment seg;
                    seg.nodeId = localId;
                    seg.index = s.index;
                    seg.fileOffset = s.fileOffset;
                    seg.length = s.length;
                    seg.state = SegmentState::Confirmed;
                    seg.remoteFileId = s.remoteFileId;
                    seg.remoteChatId = s.remoteChatId;
                    seg.remoteMessageId = s.remoteMessageId;
                    seg.uploadedBytes = s.uploadedBytes;
                    seg.sha256 = s.sha256;
                    seg.stagingPath.clear();
                    std::string segError;
                    if (!store.upsertSegment(seg, &segError)) {
                        bodyError = "cannot restore segment: " + segError;
                        return false;
                    }
                }
                for (const SnapChunk& c : sn.chunks) {
                    ChunkRecord rec;
                    rec.nodeId = localId;
                    rec.segmentIndex = c.segmentIndex;
                    rec.blockIndex = c.blockIndex;
                    rec.fileOffset = c.fileOffset;
                    rec.length = c.length;
                    rec.sha256 = c.sha256;
                    rec.state = c.state;
                    std::string chunkError;
                    if (!store.upsertChunk(rec, &chunkError)) {
                        bodyError = "cannot restore chunk record: " + chunkError;
                        return false;
                    }
                }
                return true;
            };

            // Repeat until no more nodes can attach to a known parent, so the
            // snapshot does not depend on ids being ordered parent-before-child.
            for (std::size_t pass = 0; pass <= snap.size() && remaining > 0; ++pass) {
                bool progress = false;
                for (std::size_t i = 0; i < snap.size(); ++i) {
                    if (done[i]) continue;
                    const SnapNode& sn = snap[i];
                    const Node& n = sn.node;
                    const auto parentIt = mapped.find(n.parentId);
                    if (parentIt == mapped.end()) continue;
                    const std::int64_t localParent = parentIt->second;

                    // 1. Same local id with identical placement: already here.
                    if (const auto it = localById.find(n.id);
                        it != localById.end() && it->second.parentId == localParent &&
                        it->second.type == n.type &&
                        metadata::MetadataStore::foldCase(it->second.name) ==
                            metadata::MetadataStore::foldCase(n.name)) {
                        mapped[n.id] = n.id;
                        done[i] = true;
                        --remaining;
                        progress = true;
                        continue;
                    }

                    // 2. A local node with the same name under the same parent.
                    const auto key = std::make_pair(
                        localParent, metadata::MetadataStore::foldCase(n.name));
                    const auto existing = childByName.find(key);
                    if (existing != childByName.end()) {
                        const std::int64_t localId = existing->second;
                        const auto& local = localById.at(localId);
                        if (local.type == n.type) {
                            if (n.type == NodeType::File && localWarnings.size() < 100 &&
                                (local.hash != n.hash || local.size != n.size) &&
                                local.sync == SyncState::Synced) {
                                localWarnings.push_back(
                                    "kept local copy of \"" + local.name +
                                    "\" because its content differs from the backup");
                            }
                            mapped[n.id] = localId;
                            done[i] = true;
                            --remaining;
                            progress = true;
                            continue;
                        }
                    }

                    // 3. Insert under a free name (adding a suffix on a
                    //    directory/file name clash instead of overwriting).
                    std::string chosenName = n.name;
                    if (existing != childByName.end() ||
                        childByName.contains({localParent, metadata::MetadataStore::foldCase(chosenName)})) {
                        for (int attempt = 1; attempt < 1000; ++attempt) {
                            chosenName = collisionName(n.name, attempt);
                            if (!childByName.contains(
                                    {localParent, metadata::MetadataStore::foldCase(chosenName)})) {
                                break;
                            }
                        }
                    }

                    Node toInsert = n;
                    toInsert.parentId = localParent;
                    toInsert.name = chosenName;
                    std::int64_t localId = 0;
                    const bool idFree = localById.find(n.id) == localById.end();
                    std::string insertError;
                    if (idFree) {
                        localId = store.insertNodeWithId(toInsert, &insertError);
                    } else {
                        toInsert.id = 0;
                        localId = store.insertNode(toInsert, &insertError);
                    }
                    if (localId == 0) {
                        bodyError = "cannot restore node: " + insertError;
                        return false;
                    }
                    if (n.type == NodeType::File && !importContent(sn, localId)) return false;

                    localById[localId] = toInsert;
                    localById[localId].id = localId;
                    childByName[{localParent, metadata::MetadataStore::foldCase(chosenName)}] = localId;
                    mapped[n.id] = localId;
                    ++restored;
                    done[i] = true;
                    --remaining;
                    progress = true;
                }
                if (!progress) break;
            }
            skippedUnresolved = remaining;
            return true;
        },
        error);

    if (!committed) {
        if (error && error->empty()) *error = bodyError.empty() ? "vault restore failed" : bodyError;
        if (error && !bodyError.empty()) *error = bodyError;
        return false;
    }
    if (!bodyError.empty()) {
        setError(error, bodyError);
        return false;
    }
    if (nodesRestored) *nodesRestored = restored;
    if (hadLocalNodes) *hadLocalNodes = localHadNodes;
    if (warnings) {
        for (auto& w : localWarnings) warnings->push_back(std::move(w));
        if (skippedUnresolved > 0) {
            warnings->push_back(std::format("skipped {} backup entries with a missing parent",
                                            skippedUnresolved));
        }
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
bool buildSnapshotJson(const metadata::MetadataStore& store, std::uint64_t accountId,
                       std::string& out, std::string* error) {
    out.clear();
    if (!store.isOpen()) return setError(error, "metadata store is not open");
    return buildSnapshotJsonImpl(store, accountId, out, error);
}

bool sealArchive(std::string_view snapshotJson, const security::MasterKey& key,
                 std::uint64_t accountId, std::string_view passphrase,
                 std::vector<std::byte>& archive, std::string* error,
                 std::uint32_t iterations) {
    archive.clear();
    if (key.isZero()) return setError(error, "refusing to seal the vault with an all-zero key");
    if (passphrase.empty()) return setError(error, "vault passphrase must not be empty");
    if (iterations == 0 || iterations > kMaxIterations) {
        return setError(error, "vault iteration count is out of range");
    }
    if (snapshotJson.empty()) return setError(error, "vault snapshot is empty");

    std::array<std::uint8_t, kSaltSize> salt{};
    std::array<std::uint8_t, security::kGcmNonceSize> wrapNonce{};
    std::array<std::uint8_t, security::kGcmNonceSize> snapshotNonce{};
    if (!security::randomBytes(salt, error) || !security::randomBytes(wrapNonce, error) ||
        !security::randomBytes(snapshotNonce, error)) {
        return false;
    }

    std::vector<std::uint8_t> derived;
    if (!security::pbkdf2HmacSha256(passphrase, salt, iterations, security::MasterKey::kSize,
                                    derived, error)) {
        return false;
    }
    security::MasterKey wrapKey;
    std::memcpy(wrapKey.bytes.data(), derived.data(), security::MasterKey::kSize);
    wipeBytes(derived);

    std::vector<std::byte> header;
    header.reserve(kHeaderSize);
    appendBytes(header, kArchiveMagic.data(), kMagicSize);
    appendU64(header, accountId);
    appendU32(header, iterations);
    appendBytes(header, salt.data(), salt.size());
    const auto wrapAad = std::span<const std::byte>(header.data(), header.size());
    // header.size() is kHeaderBeforeWrap here; bind it before appending nonce.
    std::vector<std::byte> sealedKey;
    const auto keyBytes = std::as_bytes(std::span(key.bytes.data(), key.bytes.size()));
    const bool keyOk =
        security::aesGcmSeal(wrapKey, wrapNonce, wrapAad, keyBytes, sealedKey, error);
    wrapKey.wipe();
    if (!keyOk) return false;

    appendBytes(header, wrapNonce.data(), wrapNonce.size());
    appendBytes(header, sealedKey.data(), sealedKey.size());
    if (header.size() != kHeaderSize) return setError(error, "internal vault header size mismatch");

    std::vector<std::byte> sealedSnapshot;
    const auto snapshotAad = std::span<const std::byte>(header.data(), header.size());
    const auto plain = std::as_bytes(std::span(snapshotJson.data(), snapshotJson.size()));
    if (!security::aesGcmSeal(key, snapshotNonce, snapshotAad, plain, sealedSnapshot, error)) {
        return false;
    }

    archive.reserve(header.size() + snapshotNonce.size() + sealedSnapshot.size());
    archive.insert(archive.end(), header.begin(), header.end());
    appendBytes(archive, snapshotNonce.data(), snapshotNonce.size());
    archive.insert(archive.end(), sealedSnapshot.begin(), sealedSnapshot.end());
    return true;
}

bool openArchive(std::span<const std::byte> archive, std::string_view passphrase,
                 std::uint64_t expectedAccountId, security::MasterKey& keyOut,
                 std::string& snapshotJson, ArchiveInfo* info, std::string* error) {
    keyOut.wipe();
    snapshotJson.clear();
    if (passphrase.empty()) return setError(error, "vault passphrase must not be empty");
    if (archive.size() < kHeaderSize + security::kGcmNonceSize + security::kGcmTagSize + 2) {
        return setError(error, "vault archive is truncated");
    }
    if (std::memcmp(archive.data(), kArchiveMagic.data(), kMagicSize) != 0) {
        return setError(error, "not a NYXO vault archive (bad magic)");
    }
    const std::uint64_t accountId = readU64(archive.data() + kMagicSize);
    if (accountId != expectedAccountId) {
        return setError(error, "vault archive belongs to a different Telegram account");
    }
    const std::uint32_t iterations = readU32(archive.data() + kMagicSize + 8);
    if (iterations == 0 || iterations > kMaxIterations) {
        return setError(error, "vault archive has an invalid iteration count");
    }
    const auto salt = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(archive.data() + 20), kSaltSize);
    const auto wrapNonce = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(archive.data() + 36), security::kGcmNonceSize);

    std::vector<std::uint8_t> derived;
    if (!security::pbkdf2HmacSha256(passphrase, salt, iterations, security::MasterKey::kSize,
                                    derived, error)) {
        return false;
    }
    security::MasterKey wrapKey;
    std::memcpy(wrapKey.bytes.data(), derived.data(), security::MasterKey::kSize);
    wipeBytes(derived);

    const auto wrapAad = slice(archive, 0, kHeaderBeforeWrap);
    const auto wrapped = slice(archive, kKeyBlobOffset, security::MasterKey::kSize + security::kGcmTagSize);
    std::vector<std::byte> keyPlain;
    const bool wrapOk = security::aesGcmOpen(wrapKey, wrapNonce, wrapAad, wrapped, keyPlain, error);
    wrapKey.wipe();
    if (!wrapOk) {
        return setError(error, error && !error->empty()
                                   ? "could not unlock the vault: " + *error
                                   : "could not unlock the vault (wrong passphrase or damaged backup)");
    }
    if (keyPlain.size() != security::MasterKey::kSize) {
        return setError(error, "vault archive contains a key of the wrong length");
    }
    std::memcpy(keyOut.bytes.data(), keyPlain.data(), security::MasterKey::kSize);
    if (!keyPlain.empty()) std::memset(keyPlain.data(), 0, keyPlain.size());

    const auto snapshotAad = slice(archive, 0, kHeaderSize);
    const auto snapshotNonce = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(archive.data() + kHeaderSize), security::kGcmNonceSize);
    const auto snapshotCt = slice(archive, kHeaderSize + security::kGcmNonceSize,
                                  archive.size() - kHeaderSize - security::kGcmNonceSize);
    std::vector<std::byte> plain;
    if (!security::aesGcmOpen(keyOut, snapshotNonce, snapshotAad, snapshotCt, plain, error)) {
        keyOut.wipe();
        return setError(error, "vault snapshot failed authentication (damaged or tampered backup)");
    }
    snapshotJson.assign(reinterpret_cast<const char*>(plain.data()), plain.size());
    if (info) {
        info->accountId = accountId;
        info->iterations = iterations;
        info->snapshotBytes = plain.size();
    }
    return true;
}

bool restoreSnapshotJson(metadata::MetadataStore& store, std::string_view snapshotJson,
                         std::uint64_t expectedAccountId, std::size_t* nodesRestored,
                         bool* hadLocalNodes, std::vector<std::string>* warnings,
                         std::string* error) {
    return restoreSnapshotImpl(store, snapshotJson, expectedAccountId, nodesRestored,
                               hadLocalNodes, warnings, error);
}

VaultBackupResult backupToTelegram(telegram::TelegramBackend& backend,
                                   metadata::MetadataStore& store,
                                   const security::MasterKey& key, std::uint64_t accountId,
                                   std::string_view passphrase,
                                   const std::filesystem::path& workDir) {
    VaultBackupResult result;
    if (accountId == 0) {
        result.error = "Telegram account id is not available yet";
        return result;
    }
    std::string snapshot;
    if (!buildSnapshotJson(store, accountId, snapshot, &result.error)) return result;

    std::vector<std::byte> archive;
    if (!sealArchive(snapshot, key, accountId, passphrase, archive, &result.error)) return result;

    std::error_code ec;
    std::filesystem::create_directories(workDir, ec);
    if (ec) {
        result.error = "cannot create vault working directory: " + ec.message();
        return result;
    }
    const auto stamp = nowMs();
    const auto archivePath = workDir / std::format("vault-{}-{}.bin", accountId, stamp);
    {
        std::ofstream out(archivePath, std::ios::binary | std::ios::trunc);
        if (!out) {
            result.error = "cannot write temporary vault archive";
            return result;
        }
        out.write(reinterpret_cast<const char*>(archive.data()),
                  static_cast<std::streamsize>(archive.size()));
        out.flush();
        if (!out) {
            out.close();
            std::filesystem::remove(archivePath, ec);
            result.error = "cannot write temporary vault archive";
            return result;
        }
    }
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{archivePath};

    result.caption = std::format("{} v={} acct={} ts={} bytes={}", kCaptionPrefix,
                                 kSnapshotVersion, accountId, stamp, archive.size());
    const telegram::UploadResult up = backend.uploadFile(archivePath.string(), 0, nullptr,
                                                         result.caption);
    if (!up.ok()) {
        result.error = up.message.empty() ? "Telegram rejected the vault upload" : up.message;
        return result;
    }
    result.chatId = up.chatId;
    result.messageId = up.messageId;

    // Count what went into the snapshot (root is never included).
    for (const Node& n : store.allNodes()) {
        if (n.id == metadata::kRootId) continue;
        if (n.type == NodeType::File && n.sync != SyncState::Synced) continue;
        ++result.nodes;
    }

    // Old snapshots are a stale wrapped copy of the master key (and stale
    // index). Remove them once the new one is confirmed; failures are reported
    // as warnings and never undo the successful upload.
    const std::vector<telegram::SavedDocument> docs = backend.findSavedDocuments(kCaptionPrefix, 50);
    for (const auto& doc : docs) {
        if (doc.messageId == 0 || doc.messageId == up.messageId) continue;
        if (doc.chatId != 0 && up.chatId != 0 && doc.chatId != up.chatId) continue;
        bool acctOk = false;
        const std::uint64_t docAccount = captionAccount(doc.caption, &acctOk);
        if (acctOk && docAccount != accountId) continue;
        std::string deleteError;
        if (backend.deleteRemote(doc.chatId != 0 ? doc.chatId : up.chatId, doc.messageId,
                                 &deleteError)) {
            ++result.deletedOld;
        } else {
            result.warnings.push_back(
                "could not remove an older vault snapshot: " +
                (deleteError.empty() ? std::string("unknown error") : deleteError));
        }
    }
    result.ok = true;
    return result;
}

VaultDownloadResult downloadLatestVault(telegram::TelegramBackend& backend,
                                        std::uint64_t accountId) {
    VaultDownloadResult result;
    if (accountId == 0) {
        result.error = "Telegram account id is not available yet";
        return result;
    }
    const std::vector<telegram::SavedDocument> docs = backend.findSavedDocuments(kCaptionPrefix, 20);
    const telegram::SavedDocument* newest = nullptr;
    for (const auto& doc : docs) {
        bool acctOk = false;
        const std::uint64_t docAccount = captionAccount(doc.caption, &acctOk);
        if (!acctOk || docAccount != accountId) continue;
        if (!doc.file.valid()) continue;
        newest = &doc;  // findSavedDocuments returns newest first
        break;
    }
    if (newest == nullptr) return result;  // found stays false
    result.found = true;
    result.chatId = newest->chatId;
    result.messageId = newest->messageId;
    result.caption = newest->caption;

    const std::string& fileId = newest->file.id;
    std::int64_t size = newest->file.size;
    if (size <= 0) {
        const telegram::DownloadResult probe = backend.downloadRange(fileId, 0, 4096, 0, nullptr);
        if (!probe.ok()) {
            result.error = probe.message.empty() ? "could not download the vault backup"
                                                 : probe.message;
            return result;
        }
        size = probe.file.size;
    }
    if (size <= 0) {
        result.error = "vault backup is empty";
        return result;
    }
    if (static_cast<std::uint64_t>(size) > kMaxArchiveBytes) {
        result.error = "vault backup is unexpectedly large";
        return result;
    }
    const std::int64_t rounded = ((size + 4095) / 4096) * 4096;
    const telegram::DownloadResult dl = backend.downloadRange(fileId, 0, rounded, 0, nullptr);
    if (!dl.ok()) {
        result.error = dl.message.empty() ? "could not download the vault backup" : dl.message;
        return result;
    }
    if (dl.file.size > 0) size = dl.file.size;
    std::string bytes;
    std::string readError;
    if (!backend.readFile(fileId, 0, size, bytes, &readError)) {
        result.error = readError.empty() ? "could not read the downloaded vault backup" : readError;
        return result;
    }
    if (static_cast<std::int64_t>(bytes.size()) != size) {
        result.error = "vault backup download ended early";
        return result;
    }
    result.archive.resize(bytes.size());
    std::memcpy(result.archive.data(), bytes.data(), bytes.size());
    result.ok = true;
    return result;
}

VaultRestoreResult openLatestVault(telegram::TelegramBackend& backend,
                                   std::uint64_t accountId, std::string_view passphrase) {
    VaultRestoreResult result;
    const VaultDownloadResult download = downloadLatestVault(backend, accountId);
    result.found = download.found;
    if (!download.found) {
        if (!download.error.empty()) result.error = download.error;
        return result;
    }
    if (!download.ok) {
        result.error = download.error.empty() ? "could not download the vault backup"
                                              : download.error;
        return result;
    }
    ArchiveInfo info;
    if (!openArchive(download.archive, passphrase, accountId, result.key, result.snapshotJson,
                     &info, &result.error)) {
        result.key.wipe();
        return result;
    }
    result.ok = true;
    return result;
}

VaultRestoreResult restoreLatestVault(telegram::TelegramBackend& backend,
                                      metadata::MetadataStore& store,
                                      std::uint64_t accountId, std::string_view passphrase) {
    VaultRestoreResult result = openLatestVault(backend, accountId, passphrase);
    if (!result.ok) return result;
    std::vector<std::string> warnings;
    if (!restoreSnapshotJson(store, result.snapshotJson, accountId, &result.nodesRestored,
                             &result.hadLocalNodes, &warnings, &result.error)) {
        result.ok = false;
        result.key.wipe();
        result.snapshotJson.clear();
        return result;
    }
    // Drop the decrypted snapshot from memory once it has been applied.
    if (!result.snapshotJson.empty()) {
        std::memset(result.snapshotJson.data(), 0, result.snapshotJson.size());
        result.snapshotJson.clear();
    }
    result.warnings = std::move(warnings);
    result.ok = true;
    return result;
}

}  // namespace nyxo::vault
