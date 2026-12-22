// Real WinFsp 2.x file system for the N: drive.
//
// This replaces an earlier adapter that was written against an API that does not
// exist (WinFsLoadDriver/WinFsMountDriver/HDRIVER/HMOUNT). The supported entry
// points are FspFileSystemCreate + FspFileSystemSetMountPoint +
// FspFileSystemStartDispatcher, driven through FSP_FILE_SYSTEM_INTERFACE.
//
// Design notes:
//   * Directories are implicit. The metadata store only keeps real nodes, so a
//     directory "exists" when some node has it as a parent (plus the root). This
//     is what keeps mkdir/rmdir cheap and crash-safe.
//   * File size is the single source of truth in the metadata store, so an
//     overwrite or a SetFileSize is reflected back to Explorer immediately.
//   * Capacity is an honest quota: TotalSize is the configured quota and
//     FreeSize is quota minus bytes actually stored in the file tree.

// winfsp.h pulls in windows.h/ntstatus.h with the WIN32_NO_STATUS guard, so it
// must come before any direct windows.h use in this translation unit.
#include <winfsp/winfsp.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "nyxo/filesystem/winfsp_fs.h"
#include "nyxo/metadata/store.h"
#include "nyxo/storage/engine.h"

namespace nyxo::filesystem {
namespace {

constexpr DWORD kAttrDirectory = FILE_ATTRIBUTE_DIRECTORY;
constexpr DWORD kAttrNormal = FILE_ATTRIBUTE_NORMAL;
constexpr DWORD kAttrArchive = FILE_ATTRIBUTE_ARCHIVE;
// Attributes the volume persists (everything else is derived from the node type).
constexpr DWORD kAttrMask = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                            FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE;

// Convert Windows FILETIME (100ns since 1601) to unix milliseconds.
std::int64_t fileTimeToUnixMs(std::uint64_t fileTime) {
    if (fileTime == 0) return 0;
    constexpr std::uint64_t kEpochDiff = 11644473600ull * 10000000ull;  // 1601 -> 1970
    if (fileTime < kEpochDiff) return 0;
    return static_cast<std::int64_t>((fileTime - kEpochDiff) / 10000ull);
}

// Convert unix milliseconds to Windows FILETIME.
std::uint64_t unixMsToFileTime(std::int64_t unixMs) {
    if (unixMs <= 0) {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        return (static_cast<std::uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    }
    constexpr std::uint64_t kEpochDiff = 11644473600ull * 10000000ull;
    return kEpochDiff + static_cast<std::uint64_t>(unixMs) * 10000ull;
}

// UTF-8 <-> UTF-16 without touching the process locale.
std::wstring utf8ToWide(std::string_view text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                      nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n,
                        nullptr, nullptr);
    return out;
}

// Split a WinFsp path ("\docs\report.pdf") into trimmed components.
std::vector<std::string> splitPath(std::wstring_view path) {
    std::vector<std::string> parts;
    const std::string utf8 = wideToUtf8(path);
    std::size_t i = 0;
    while (i < utf8.size()) {
        while (i < utf8.size() && (utf8[i] == '\\' || utf8[i] == '/')) ++i;
        if (i >= utf8.size()) break;
        const std::size_t start = i;
        while (i < utf8.size() && utf8[i] != '\\' && utf8[i] != '/') ++i;
        parts.push_back(utf8.substr(start, i - start));
    }
    return parts;
}

// Per-open file handle. WinFsp hands this back to us as FileContext.
struct NodeContext {
    std::int64_t nodeId = 0;
    bool directory = false;
};

}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct WinFspFileSystem::Impl {
    Impl(metadata::MetadataStore& s, storage::StorageEngine& e, WinFspVolumeConfig c)
        : store(s), engine(e), config(std::move(c)), rootId(config.rootNodeId) {}

    metadata::MetadataStore& store;
    storage::StorageEngine& engine;
    WinFspVolumeConfig config;
    std::int64_t rootId = 1;

    FSP_FILE_SYSTEM* fs = nullptr;
    std::atomic<bool> isMounted{false};
    // WinFsp keeps the PWSTRs it is given (FSP_FILE_SYSTEM::MountPoint), so the
    // backing strings must outlive the mount call, not just the doMount frame.
    std::wstring devicePath;
    std::wstring mountPoint;
    // Serialises namespace mutations (create/rename/delete) against each other.
    std::mutex namespaceMu;
    // Open handle count per node, so a file is sealed only when the last
    // handle closes. Explorer flushes mid-copy, and sealing then would commit a
    // half-written file and reject the rest of the transfer.
    std::mutex handlesMu;
    std::map<std::int64_t, int> openHandles;

    // WinFsp may post Close more than once for the same FileContext (observed
    // as a second Close for an already-released pointer, which is a
    // use-after-free that corrupts the heap and aborts the process). Contexts
    // are therefore owned here and Close never dereferences the pointer the
    // caller passes: it only looks it up, and a repeat lookup is a no-op.
    std::mutex ctxMu;
    std::map<const void*, std::unique_ptr<NodeContext>> contexts;
    // Contexts whose Close already ran, kept only so their addresses are never
    // reused while a late request may still reference them.
    std::vector<std::unique_ptr<NodeContext>> retired;

    NodeContext* addContext(std::int64_t nodeId, bool directory) {
        auto owned = std::make_unique<NodeContext>(NodeContext{nodeId, directory});
        NodeContext* raw = owned.get();
        std::lock_guard<std::mutex> lock(ctxMu);
        contexts.emplace(raw, std::move(owned));
        return raw;
    }
    // Removes the context exactly once. Returns nullptr on a repeat call.
    //
    // The context is retired, not freed: WinFsp can dispatch a Read/Write that
    // was already in flight when Close ran, and Freeing the block let a newly
    // created context be placed at the same address (pointer ABA). The late
    // request then operated on a different file's nodes - observed as writes
    // failing with "file does not exist" on node 1 while copying several files
    // in parallel. Retired contexts keep their address unique for the lifetime
    // of the mount and are released with it.
    bool takeContext(const void* raw, NodeContext* out) {
        std::lock_guard<std::mutex> lock(ctxMu);
        auto it = contexts.find(raw);
        if (it == contexts.end()) return false;
        if (out) *out = *it->second;
        auto owned = std::move(it->second);
        contexts.erase(it);
        retired.push_back(std::move(owned));
        return true;
    }

    void acquireHandle(std::int64_t nodeId) {
        std::lock_guard lock(handlesMu);
        ++openHandles[nodeId];
    }
    // Returns true when this was the last open handle for the node.
    bool releaseHandle(std::int64_t nodeId) {
        std::lock_guard lock(handlesMu);
        auto it = openHandles.find(nodeId);
        if (it == openHandles.end()) return false;
        if (--it->second > 0) return false;
        openHandles.erase(it);
        return true;
    }
    bool hasOpenHandles(std::int64_t nodeId) {
        std::lock_guard lock(handlesMu);
        auto it = openHandles.find(nodeId);
        return it != openHandles.end() && it->second > 0;
    }

    // ---- namespace helpers ----------------------------------------------
    // Resolve a path to a node id. Empty path is the root.
    std::int64_t resolve(std::wstring_view path, bool* isDirectory) const {
        const auto parts = splitPath(path);
        std::int64_t current = rootId;
        for (const auto& part : parts) {
            auto child = store.child(current, part);
            if (!child) return 0;
            current = child->id;
            if (isDirectory) *isDirectory = (child->type == metadata::NodeType::Directory);
        }
        if (isDirectory && parts.empty()) *isDirectory = true;
        return current;
    }

    // Resolve the parent of a path and the final component name.
    std::int64_t resolveParent(const std::vector<std::string>& parts, std::string* leaf) const {
        if (parts.empty()) return 0;
        *leaf = parts.back();
        std::int64_t current = rootId;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            auto child = store.child(current, parts[i]);
            if (!child || child->type != metadata::NodeType::Directory) return 0;
            current = child->id;
        }
        return current;
    }

    // A directory is implicitly present when it has children.
    bool directoryHasChildren(std::int64_t id) const { return !store.children(id).empty(); }

    VolumeSpace computeSpace() const {
        VolumeSpace space;
        space.totalBytes = config.capacityBytes;
        // Sum every file in the whole tree, not just the top-level entries: a
        // directory reports size 0, so counting only root children would report
        // an always-empty volume and free space that never shrinks.
        const std::uint64_t used = usedBytesRecursive(rootId);
        space.usedBytes = used;
        space.freeBytes = used >= space.totalBytes ? 0 : space.totalBytes - used;
        return space;
    }

    // Total bytes of all files underneath (and including) id.
    std::uint64_t usedBytesRecursive(std::int64_t id) const {
        std::uint64_t total = 0;
        // Iterative walk: a deep tree must not overflow the stack.
        std::vector<std::int64_t> stack{id};
        while (!stack.empty()) {
            const std::int64_t current = stack.back();
            stack.pop_back();
            for (const auto& child : store.children(current)) {
                if (child.type == metadata::NodeType::Directory) {
                    stack.push_back(child.id);
                } else {
                    total += child.size;
                }
            }
        }
        return total;
    }

    void fillFileInfo(const metadata::Node& node, FSP_FSCTL_FILE_INFO* info) const {
        std::memset(info, 0, sizeof(*info));
        info->FileAttributes = node.type == metadata::NodeType::Directory ? kAttrDirectory : kAttrNormal;
        info->FileSize = node.size;
        info->AllocationSize = (node.size + 4095) / 4096 * 4096;
        info->CreationTime = unixMsToFileTime(node.createdAt);
        info->LastAccessTime = unixMsToFileTime(node.accessedAt);
        info->LastWriteTime = unixMsToFileTime(node.modifiedAt);
        info->ChangeTime = info->LastWriteTime;
        info->IndexNumber = static_cast<UINT64>(node.id);
    }

    bool makeRootInfo(FSP_FSCTL_FILE_INFO* info) const {
        auto root = store.node(rootId);
        if (!root) return false;
        fillFileInfo(*root, info);
        info->FileAttributes = kAttrDirectory;
        return true;
    }

    // ---- WinFsp callbacks (static thunks) --------------------------------
    static Impl* self(FSP_FILE_SYSTEM* fs) {
        return static_cast<Impl*>(fs->UserContext);
    }

    static NTSTATUS SGetVolumeInfo(FSP_FILE_SYSTEM* fs, FSP_FSCTL_VOLUME_INFO* info) {
        auto* impl = self(fs);
        if (!impl || !info) return STATUS_INVALID_PARAMETER;
        const VolumeSpace space = impl->computeSpace();
        std::memset(info, 0, sizeof(*info));
        info->TotalSize = space.totalBytes;
        info->FreeSize = space.freeBytes;
        const std::wstring label = utf8ToWide(impl->config.label);
        const std::size_t maxChars = sizeof(info->VolumeLabel) / sizeof(info->VolumeLabel[0]);
        const std::size_t n = (std::min)(label.size(), maxChars);
        std::memcpy(info->VolumeLabel, label.data(), n * sizeof(WCHAR));
        info->VolumeLabelLength = static_cast<UINT16>(n * sizeof(WCHAR));
        return STATUS_SUCCESS;
    }

    static NTSTATUS SSetVolumeLabel(FSP_FILE_SYSTEM* fs, PWSTR label,
                                    FSP_FSCTL_VOLUME_INFO* info) {
        auto* impl = self(fs);
        if (!impl) return STATUS_INVALID_PARAMETER;
        if (label && *label) impl->config.label = wideToUtf8(label);
        return SGetVolumeInfo(fs, info);
    }

    static NTSTATUS SGetSecurityByName(FSP_FILE_SYSTEM* fs, PWSTR FileName,
                                       PUINT32 PFileAttributes,
                                       PSECURITY_DESCRIPTOR SecurityDescriptor,
                                       SIZE_T* PSecurityDescriptorSize) {
        auto* impl = self(fs);
        if (!impl) return STATUS_INVALID_PARAMETER;
        bool isDir = false;
        const std::int64_t id = impl->resolve(FileName ? FileName : L"", &isDir);
        if (id == 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        if (PFileAttributes) {
            *PFileAttributes = isDir ? kAttrDirectory : kAttrNormal;
        }
        // No ACLs are stored; report the buffer size Windows would need as zero
        // so the request is treated as "no explicit security descriptor".
        if (PSecurityDescriptorSize) *PSecurityDescriptorSize = 0;
        (void)SecurityDescriptor;
        return STATUS_SUCCESS;
    }

    static NTSTATUS SCreate(FSP_FILE_SYSTEM* fs, PWSTR FileName, UINT32 CreateOptions,
                            UINT32 GrantedAccess, UINT32 FileAttributes,
                            PSECURITY_DESCRIPTOR SecurityDescriptor, UINT64 AllocationSize,
                            PVOID* PFileContext, FSP_FSCTL_FILE_INFO* FileInfo) {
        auto* impl = self(fs);
        if (!impl) return STATUS_INVALID_PARAMETER;
        (void)GrantedAccess;
        (void)SecurityDescriptor;
        (void)AllocationSize;

        const auto parts = splitPath(FileName ? FileName : L"");
        std::string leaf;
        const std::int64_t parent = impl->resolveParent(parts, &leaf);
        if (parent == 0) return STATUS_OBJECT_PATH_NOT_FOUND;
        if (leaf.empty()) return STATUS_OBJECT_NAME_INVALID;

        std::lock_guard lock(impl->namespaceMu);
        if (impl->store.child(parent, leaf)) return STATUS_OBJECT_NAME_COLLISION;

        std::string error;
        std::int64_t newId = 0;
        if (CreateOptions & FILE_DIRECTORY_FILE) {
            newId = impl->engine.createDirectory(parent, leaf, &error);
        } else {
            newId = impl->engine.createFile(parent, leaf, &error);
        }
        if (newId == 0) {
            return error.find("exists") != std::string::npos ? STATUS_OBJECT_NAME_COLLISION
                                                            : STATUS_ACCESS_DENIED;
        }
        auto node = impl->store.node(newId);
        if (!node) return STATUS_INTERNAL_ERROR;

        NodeContext* ctx = impl->addContext(newId, (CreateOptions & FILE_DIRECTORY_FILE) != 0);
        impl->acquireHandle(newId);
        *PFileContext = ctx;
        impl->fillFileInfo(*node, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS SOpen(FSP_FILE_SYSTEM* fs, PWSTR FileName, UINT32 CreateOptions,
                          UINT32 GrantedAccess, PVOID* PFileContext,
                          FSP_FSCTL_FILE_INFO* FileInfo) {
        auto* impl = self(fs);
        if (!impl) return STATUS_INVALID_PARAMETER;
        (void)CreateOptions;
        (void)GrantedAccess;

        bool isDir = false;
        const std::int64_t id = impl->resolve(FileName ? FileName : L"", &isDir);
        if (id == 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        auto node = impl->store.node(id);
        if (!node) return STATUS_OBJECT_NAME_NOT_FOUND;

        NodeContext* ctx = impl->addContext(id, isDir);
        impl->acquireHandle(id);
        *PFileContext = ctx;
        impl->fillFileInfo(*node, FileInfo);
        return STATUS_SUCCESS;
    }

    // WinFsp refuses to dispatch Create at all unless Overwrite or OverwriteEx
    // is implemented (FspFileSystemOpCreate returns STATUS_INVALID_DEVICE_REQUEST
    // otherwise). Explorer and `copy` use FILE_OVERWRITE[_IF] heavily.
    static NTSTATUS SOverwrite(FSP_FILE_SYSTEM* fs, PVOID FileContext,
                               UINT32 FileAttributes, BOOLEAN ReplaceFileAttributes,
                               UINT64 AllocationSize, FSP_FSCTL_FILE_INFO* FileInfo) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return STATUS_INVALID_PARAMETER;
        if (ctx->directory) return STATUS_INVALID_PARAMETER;

        std::string error;
        {
            std::lock_guard lock(impl->namespaceMu);
            // FILE_OVERWRITE[_IF] truncates the file to AllocationSize. This is
            // the normal path Windows takes when a copy replaces an existing
            // file, so it MUST work on an already-synchronised file: refusing
            // it made overwriting any previously uploaded file fail with
            // "Permission denied", which is why copying a second generation of
            // a .dll/.exe over the first silently stopped at 128 KiB.
            if (!impl->engine.truncateForOverwrite(ctx->nodeId,
                                                   static_cast<std::uint64_t>(AllocationSize),
                                                   &error)) {
                return STATUS_ACCESS_DENIED;
            }
            auto node = impl->store.node(ctx->nodeId);
            if (!node) return STATUS_INTERNAL_ERROR;
            node->attributes =
                (ReplaceFileAttributes ? 0 : (node->attributes & ~kAttrArchive)) |
                (FileAttributes & kAttrMask) | kAttrArchive;
            if (!impl->store.updateNode(*node, &error)) return STATUS_ACCESS_DENIED;
            auto refreshed = impl->store.node(ctx->nodeId);
            if (!refreshed) return STATUS_INTERNAL_ERROR;
            impl->fillFileInfo(*refreshed, FileInfo);
        }
        return STATUS_SUCCESS;
    }

    static void SCleanup(FSP_FILE_SYSTEM* fs, PVOID FileContext, PWSTR FileName, ULONG Flags) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return;
        if ((Flags & FspCleanupDelete) == 0) return;

        std::int64_t id = ctx->nodeId;
        if (id == 0 && FileName) {
            bool isDir = false;
            id = impl->resolve(FileName, &isDir);
        }
        if (id == 0 || id == impl->rootId) return;
        // Mark the context as already removed so SClose does not seal a file
        // that no longer exists.
        ctx->nodeId = 0;

        std::lock_guard lock(impl->namespaceMu);
        std::vector<std::string> warnings;
        std::string error;
        // Remote cleanup is best-effort: the node is gone locally even if
        // Telegram refuses to delete the message.
        impl->engine.remove(id, &warnings, &error);
    }

    static void SClose(FSP_FILE_SYSTEM* fs, PVOID FileContext) {
        auto* impl = self(fs);
        if (!impl || !FileContext) return;
        // Claim the context before doing anything else: a duplicate Close for
        // the same pointer must not touch the (already destroyed) object.
        NodeContext ctx{};
        if (!impl->takeContext(FileContext, &ctx)) return;
        // Only the final handle for a file seals it; concurrent readers or a
        // second writer must not commit a partially written file.
        if (ctx.nodeId != 0 && impl->releaseHandle(ctx.nodeId) && !ctx.directory) {
            // seal() is a no-op for an already Synced file and for a file that
            // has nothing staged, so it is safe to call blindly.
            std::string error;
            impl->engine.seal(ctx.nodeId, &error);
        }
    }

    static NTSTATUS SRead(FSP_FILE_SYSTEM* fs, PVOID FileContext, PVOID Buffer, UINT64 Offset,
                          ULONG Length, PULONG PBytesTransferred) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return STATUS_INVALID_PARAMETER;
        *PBytesTransferred = 0;
        if (Length == 0) return STATUS_SUCCESS;

        auto span = std::span<std::byte>(static_cast<std::byte*>(Buffer), Length);
        const auto result = impl->engine.read(ctx->nodeId, Offset, span);
        *PBytesTransferred = static_cast<ULONG>(result.bytesRead);
        if (!result.ok) {
            // An integrity failure must never return wrong bytes as success.
            return result.integrityFailure ? STATUS_DATA_ERROR : STATUS_IO_DEVICE_ERROR;
        }
        return STATUS_SUCCESS;
    }

    static NTSTATUS SWrite(FSP_FILE_SYSTEM* fs, PVOID FileContext, PVOID Buffer, UINT64 Offset,
                           ULONG Length, BOOLEAN WriteToEndOfFile, BOOLEAN ConstrainedIo,
                           PULONG PBytesTransferred, FSP_FSCTL_FILE_INFO* FileInfo) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return STATUS_INVALID_PARAMETER;
        *PBytesTransferred = 0;
        if (ctx->directory) return STATUS_FILE_IS_A_DIRECTORY;

        std::uint64_t writeOffset = Offset;
        std::int64_t currentSize = 0;
        if (auto node = impl->store.node(ctx->nodeId)) currentSize = static_cast<std::int64_t>(node->size);
        if (WriteToEndOfFile) writeOffset = static_cast<std::uint64_t>((std::max<std::int64_t>)(0, currentSize));

        const auto span = std::span<const std::byte>(static_cast<const std::byte*>(Buffer), Length);
        std::string error;
        // engine.write() already records size = max(size, offset + length), so
        // the end of file is correct without a second call. Calling
        // setEndOfFile() here as well was a data-loss bug: Windows dispatches
        // Writes concurrently, so a write at a low offset would arrive after a
        // write at a high offset and shrink the file back, discarding the tail
        // that had just been written. That is why a plain `cat file > N:\out`
        // silently truncated at 64 KiB. Only an explicit SetFileSize may change
        // the size now.
        if (!impl->engine.write(ctx->nodeId, writeOffset, span, &error)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        *PBytesTransferred = Length;
        (void)currentSize;
        (void)WriteToEndOfFile;
        (void)ConstrainedIo;
        if (auto node = impl->store.node(ctx->nodeId)) impl->fillFileInfo(*node, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS SFlush(FSP_FILE_SYSTEM* fs, PVOID FileContext,
                           FSP_FSCTL_FILE_INFO* FileInfo) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return STATUS_INVALID_PARAMETER;
        // Sealing must wait for the last close: Windows flushes mid-transfer,
        // and committing here would upload a half-written file and then reject
        // the remaining writes. Kernel write-back is already done by the
        // engine on every write, so there is nothing else to do.
        (void)ctx;
        if (auto node = impl->store.node(ctx->nodeId)) impl->fillFileInfo(*node, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS SGetFileInfo(FSP_FILE_SYSTEM* fs, PVOID FileContext,
                                 FSP_FSCTL_FILE_INFO* FileInfo) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return STATUS_INVALID_PARAMETER;
        auto node = impl->store.node(ctx->nodeId);
        if (!node) return STATUS_OBJECT_NAME_NOT_FOUND;
        impl->fillFileInfo(*node, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS SSetBasicInfo(FSP_FILE_SYSTEM* fs, PVOID FileContext, UINT32 FileAttributes,
                                  UINT64 CreationTime, UINT64 LastAccessTime, UINT64 LastWriteTime,
                                  UINT64 ChangeTime, FSP_FSCTL_FILE_INFO* FileInfo) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return STATUS_INVALID_PARAMETER;
        (void)ChangeTime;
        auto node = impl->store.node(ctx->nodeId);
        if (!node) return STATUS_OBJECT_NAME_NOT_FOUND;

        if (FileAttributes != 0 && FileAttributes != INVALID_FILE_ATTRIBUTES) {
            node->attributes = FileAttributes;
        }
        if (CreationTime != 0) node->createdAt = fileTimeToUnixMs(CreationTime);
        if (LastAccessTime != 0) node->accessedAt = fileTimeToUnixMs(LastAccessTime);
        if (LastWriteTime != 0) node->modifiedAt = fileTimeToUnixMs(LastWriteTime);

        std::string error;
        impl->store.updateNode(*node, &error);
        impl->fillFileInfo(*node, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS SSetFileSize(FSP_FILE_SYSTEM* fs, PVOID FileContext, UINT64 NewSize,
                                 BOOLEAN SetAllocationSize, FSP_FSCTL_FILE_INFO* FileInfo) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return STATUS_INVALID_PARAMETER;
        if (ctx->directory) return STATUS_FILE_IS_A_DIRECTORY;
        // An allocation-size request is a capacity reservation only; the file
        // size (EOF) must not move for it, or Explorer would report a size that
        // no data backs.
        if (SetAllocationSize) {
            if (auto node = impl->store.node(ctx->nodeId)) impl->fillFileInfo(*node, FileInfo);
            return STATUS_SUCCESS;
        }

        std::string error;
        if (!impl->engine.setEndOfFile(ctx->nodeId, NewSize, &error)) {
            return STATUS_IO_DEVICE_ERROR;
        }
        if (auto node = impl->store.node(ctx->nodeId)) impl->fillFileInfo(*node, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS SCanDelete(FSP_FILE_SYSTEM* fs, PVOID FileContext, PWSTR FileName) {
        auto* impl = self(fs);
        if (!impl) return STATUS_INVALID_PARAMETER;
        bool isDir = false;
        const std::int64_t id =
            FileContext ? static_cast<NodeContext*>(FileContext)->nodeId
                        : impl->resolve(FileName ? FileName : L"", &isDir);
        if (id == 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        if (id == impl->rootId) return STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    }

    static NTSTATUS SSetDelete(FSP_FILE_SYSTEM* fs, PVOID FileContext, PWSTR FileName,
                               BOOLEAN DeleteFile) {
        auto* impl = self(fs);
        if (!impl) return STATUS_INVALID_PARAMETER;
        (void)DeleteFile;
        bool isDir = false;
        const std::int64_t id =
            FileContext ? static_cast<NodeContext*>(FileContext)->nodeId
                        : impl->resolve(FileName ? FileName : L"", &isDir);
        if (id == 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        if (id == impl->rootId) return STATUS_ACCESS_DENIED;

        if (auto node = impl->store.node(id)) {
            if (node->type == metadata::NodeType::Directory && impl->directoryHasChildren(id)) {
                return STATUS_DIRECTORY_NOT_EMPTY;
            }
        }
        // The delete itself happens in Cleanup with FspCleanupDelete; WinFsp
        // documents that as the stage where a delete is actually completed.
        return STATUS_SUCCESS;
    }
    static NTSTATUS SRename(FSP_FILE_SYSTEM* fs, PVOID FileContext, PWSTR FileName,
                            PWSTR NewFileName, BOOLEAN ReplaceIfExists) {
        auto* impl = self(fs);
        if (!impl) return STATUS_INVALID_PARAMETER;
        const std::int64_t id = FileContext ? static_cast<NodeContext*>(FileContext)->nodeId
                                            : impl->resolve(FileName ? FileName : L"", nullptr);
        if (id == 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        if (id == impl->rootId) return STATUS_ACCESS_DENIED;

        const auto newParts = splitPath(NewFileName ? NewFileName : L"");
        std::string leaf;
        const std::int64_t newParent = impl->resolveParent(newParts, &leaf);
        if (newParent == 0 || leaf.empty()) return STATUS_OBJECT_PATH_NOT_FOUND;

        std::lock_guard lock(impl->namespaceMu);

        const auto moving = impl->store.node(id);
        if (!moving) return STATUS_OBJECT_NAME_NOT_FOUND;

        // Validate EVERYTHING before deleting anything. This used to call
        // engine.remove() on any existing target and only then attempt the
        // rename, so "move folder over folder" silently deleted the target
        // folder and all its contents and then nested the source inside it.
        // Explorer's ReplaceIfExists is a request, not permission to lose data.
        if (auto existing = impl->store.child(newParent, leaf)) {
            const std::int64_t existingId = existing->id;
            const metadata::NodeType existingType = existing->type;
            if (existingId == id) return STATUS_SUCCESS;
            if (!ReplaceIfExists) return STATUS_OBJECT_NAME_COLLISION;

            // A directory can only replace an empty directory; a file can only
            // replace a file. Mixing the two is a type error, not a rename.
            if (moving->type != existingType) return STATUS_ACCESS_DENIED;
            if (existingType == metadata::NodeType::Directory &&
                impl->directoryHasChildren(existingId)) {
                return STATUS_DIRECTORY_NOT_EMPTY;
            }
            // Never step inside the subtree being moved, and never let a move
            // leave a cycle: renameNode re-checks, but by then the target is
            // already gone.
            for (std::int64_t cursor = newParent; cursor > 0 && cursor != impl->rootId;) {
                if (cursor == id) return STATUS_ACCESS_DENIED;
                const auto up = impl->store.node(cursor);
                if (!up) break;
                cursor = up->parentId;
            }

            std::vector<std::string> warnings;
            std::string removeError;
            // existingId is copied out above: `existing` is only a copy of the
            // row and must not be dereferenced after the node is deleted.
            impl->engine.remove(existingId, &warnings, &removeError);
        }
        std::string error;
        if (!impl->store.renameNode(id, newParent, leaf, &error)) {
            // A collision or a cycle is a naming conflict the caller can act
            // on; anything else is not an access problem.
            return error.find("own subtree") != std::string::npos ? STATUS_ACCESS_DENIED
                                                                  : STATUS_OBJECT_NAME_COLLISION;
        }
        return STATUS_SUCCESS;
    }

    static NTSTATUS SReadDirectory(FSP_FILE_SYSTEM* fs, PVOID FileContext, PWSTR Pattern,
                                   PWSTR Marker, PVOID Buffer, ULONG Length,
                                   PULONG PBytesTransferred) {
        auto* impl = self(fs);
        auto* ctx = static_cast<NodeContext*>(FileContext);
        if (!impl || !ctx) return STATUS_INVALID_PARAMETER;
        *PBytesTransferred = 0;
        if (!ctx->directory) return STATUS_INVALID_PARAMETER;

        // WinFsp buffers the whole listing, so re-filling on every call is safe;
        // the buffer is re-used as long as the caller keeps the same handle.
        (void)Pattern;
        PVOID dirBuffer = nullptr;
        NTSTATUS status = STATUS_SUCCESS;
        if (!FspFileSystemAcquireDirectoryBuffer(&dirBuffer, Marker == nullptr, &status)) {
            return status;
        }

        // One scratch entry large enough for a 255-character name.
        FSP_FSCTL_DIR_INFO* dirInfo = static_cast<FSP_FSCTL_DIR_INFO*>(
            alloca(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + 255 * sizeof(WCHAR)));

        const auto children = impl->store.children(ctx->nodeId);
        for (const auto& child : children) {
            const std::wstring name = utf8ToWide(child.name);
            std::memset(dirInfo, 0, FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf));
            dirInfo->Size = static_cast<UINT16>(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) +
                                                name.size() * sizeof(WCHAR));
            impl->fillFileInfo(child, &dirInfo->FileInfo);
            std::memcpy(dirInfo->FileNameBuf, name.data(), name.size() * sizeof(WCHAR));
            if (!FspFileSystemFillDirectoryBuffer(&dirBuffer, dirInfo, &status)) break;
        }

        // Release before reading: Release takes the buffer's exclusive lock, and
        // ReadDirectoryBuffer takes it shared, so reading first self-deadlocks.
        FspFileSystemReleaseDirectoryBuffer(&dirBuffer);
        if (!NT_SUCCESS(status)) return status;
        FspFileSystemReadDirectoryBuffer(&dirBuffer, Marker, Buffer, Length, PBytesTransferred);
        return STATUS_SUCCESS;
    }

    // ---- mount / unmount -------------------------------------------------
    bool doMount(std::string* error) {
        if (isMounted.load()) {
            if (error) *error = "the drive is already mounted";
            return false;
        }
        if (!store.node(rootId)) {
            if (error) *error = "the metadata store has no root node to mount";
            return false;
        }

        FSP_FSCTL_VOLUME_PARAMS params{};
        params.Version = sizeof(params);
        params.SectorSize = 512;
        params.SectorsPerAllocationUnit = 8;   // 4 KiB clusters
        params.VolumeCreationTime = unixMsToFileTime(0);
        params.VolumeSerialNumber = 0x4E59584F;  // "NYXO"
        params.FileInfoTimeout = 1000;
        params.CaseSensitiveSearch = 0;
        params.CasePreservedNames = 1;
        params.UnicodeOnDisk = 1;
        params.PersistentAcls = 1;
        params.ReparsePoints = 1;
        params.ReparsePointsAccessCheck = 0;
        params.NamedStreams = 1;
        params.PostCleanupWhenModifiedOnly = 1;
        params.PostDispositionWhenNecessaryOnly = 1;
        params.PassQueryDirectoryFileName = 1;
        params.FlushAndPurgeOnCleanup = 1;
        params.AllowOpenInKernelMode = 0;
        const std::wstring fsName = L"NYXO";
        std::memcpy(params.FileSystemName, fsName.c_str(),
                    (std::min<std::size_t>)(fsName.size() + 1,
                                          FSP_FSCTL_VOLUME_FSNAME_SIZE / sizeof(WCHAR)) *
                        sizeof(WCHAR));

        static FSP_FILE_SYSTEM_INTERFACE kInterface = [] {
            FSP_FILE_SYSTEM_INTERFACE i{};
            i.GetVolumeInfo = &Impl::SGetVolumeInfo;
            i.SetVolumeLabel = &Impl::SSetVolumeLabel;
            i.GetSecurityByName = &Impl::SGetSecurityByName;
            i.Create = &Impl::SCreate;
            i.Open = &Impl::SOpen;
            i.Cleanup = &Impl::SCleanup;
            i.Close = &Impl::SClose;
            i.Read = &Impl::SRead;
            i.Write = &Impl::SWrite;
            i.Overwrite = &Impl::SOverwrite;
            i.Flush = &Impl::SFlush;
            i.GetFileInfo = &Impl::SGetFileInfo;
            i.SetBasicInfo = &Impl::SSetBasicInfo;
            i.SetFileSize = &Impl::SSetFileSize;
            i.CanDelete = &Impl::SCanDelete;
            i.SetDelete = &Impl::SSetDelete;
            i.Rename = &Impl::SRename;
            i.ReadDirectory = &Impl::SReadDirectory;
            return i;
        }();

        devicePath = utf8ToWide(FSP_FSCTL_DISK_DEVICE_NAME);
        NTSTATUS status = FspFileSystemCreate(
            devicePath.data(), &params, &kInterface, &fs);
        if (!NT_SUCCESS(status)) {
            if (error) *error = "FspFileSystemCreate failed (NTSTATUS " + std::to_string(status) + ")";
            fs = nullptr;
            return false;
        }
        // UserContext must be set before the volume is published: the FSD can
        // dispatch requests as soon as the mount point exists.
        fs->UserContext = this;

        mountPoint = utf8ToWide(config.driveLetter);
        status = FspFileSystemSetMountPoint(fs, mountPoint.data());
        if (!NT_SUCCESS(status)) {
            if (error) {
                *error = "cannot mount " + config.driveLetter + " (NTSTATUS " +
                         std::to_string(status) + "). The drive letter may be in use.";
            }
            FspFileSystemDelete(fs);
            fs = nullptr;
            return false;
        }

        status = FspFileSystemStartDispatcher(fs, 0);
        if (!NT_SUCCESS(status)) {
            if (error) *error = "FspFileSystemStartDispatcher failed";
            FspFileSystemRemoveMountPoint(fs);
            FspFileSystemDelete(fs);
            fs = nullptr;
            return false;
        }
        isMounted = true;
        return true;
    }

    void doUnmount() {
        if (!isMounted.exchange(false)) return;
        if (fs) {
            FspFileSystemStopDispatcher(fs);
            FspFileSystemRemoveMountPoint(fs);
            FspFileSystemDelete(fs);
            fs = nullptr;
        }
    }
};

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool winfspAvailable() {
    // The driver is installed when its runtime DLL is present; the launcher
    // service loads the .sys on demand.
    const HMODULE mod = LoadLibraryW(L"winfsp-x64.dll");
    if (mod) {
        FreeLibrary(mod);
        return true;
    }
    wchar_t programFiles[MAX_PATH]{};
    const UINT n = GetEnvironmentVariableW(L"ProgramFiles(x86)", programFiles, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    std::wstring dll = std::wstring(programFiles) + L"\\WinFsp\\bin\\winfsp-x64.dll";
    return GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES;
}

WinFspFileSystem::WinFspFileSystem(metadata::MetadataStore& store,
                                   storage::StorageEngine& engine, WinFspVolumeConfig config)
    : impl_(std::make_unique<Impl>(store, engine, std::move(config))) {}

WinFspFileSystem::~WinFspFileSystem() { unmount(); }

bool WinFspFileSystem::mount(std::string* error) { return impl_->doMount(error); }

void WinFspFileSystem::unmount() { impl_->doUnmount(); }

bool WinFspFileSystem::mounted() const { return impl_->isMounted.load(); }

VolumeSpace WinFspFileSystem::space() const { return impl_->computeSpace(); }

}  // namespace nyxo::filesystem
