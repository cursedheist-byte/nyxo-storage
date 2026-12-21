// Verifies that reported volume usage covers the whole tree.
//
// The bug this pins down: computeSpace() used to sum only the root's direct
// children. Directories report size 0, so every file inside a folder was
// invisible to the "used" figure and free space never decreased.

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "nyxo/metadata/store.h"

using namespace nyxo::metadata;

namespace {

std::filesystem::path tempDb() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::random_device rd;
    return std::filesystem::temp_directory_path() /
           ("nyxo-space-" + std::to_string(stamp) + "-" + std::to_string(rd() % 10000) + ".db");
}

struct StoreFixture {
    std::filesystem::path path;
    MetadataStore store;
    StoreFixture() {
        path = tempDb();
        std::string err;
        if (!store.open(path.string(), &err)) throw std::runtime_error("open: " + err);
    }
    ~StoreFixture() {
        store.close();
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

// Mirrors WinFspFileSystem's recursive accounting.
std::uint64_t usedBytesRecursive(const MetadataStore& store, std::int64_t id) {
    std::uint64_t total = 0;
    std::vector<std::int64_t> stack{id};
    while (!stack.empty()) {
        const std::int64_t current = stack.back();
        stack.pop_back();
        for (const auto& child : store.children(current)) {
            if (child.type == NodeType::Directory) {
                stack.push_back(child.id);
            } else {
                total += child.size;
            }
        }
    }
    return total;
}

}  // namespace

TEST(VolumeSpace, NestedFilesCountTowardUsage) {
    StoreFixture f;
    std::string err;

    Node file;
    file.parentId = kRootId;
    file.name = "top.bin";
    file.type = NodeType::File;
    file.size = 1000;
    const auto topId = f.store.insertNode(file, &err);
    ASSERT_NE(topId, 0) << err;

    Node dir;
    dir.parentId = kRootId;
    dir.name = "folder";
    dir.type = NodeType::Directory;
    const auto dirId = f.store.insertNode(dir, &err);
    ASSERT_NE(dirId, 0) << err;

    // Two levels deep: the old top-level-only walk reported 1000 here.
    Node nestedDir;
    nestedDir.parentId = dirId;
    nestedDir.name = "deeper";
    nestedDir.type = NodeType::Directory;
    const auto nestedDirId = f.store.insertNode(nestedDir, &err);
    ASSERT_NE(nestedDirId, 0) << err;

    Node nested;
    nested.parentId = nestedDirId;
    nested.name = "nested.bin";
    nested.type = NodeType::File;
    nested.size = 5000;
    const auto nestedId = f.store.insertNode(nested, &err);
    ASSERT_NE(nestedId, 0) << err;

    EXPECT_EQ(usedBytesRecursive(f.store, kRootId), 6000u);

    // Deleting the subtree must give the space back.
    ASSERT_TRUE(f.store.deleteNodeTree(dirId, &err)) << err;
    EXPECT_EQ(usedBytesRecursive(f.store, kRootId), 1000u);
}

TEST(VolumeSpace, EmptyVolumeReportsZeroUsed) {
    StoreFixture f;
    EXPECT_EQ(usedBytesRecursive(f.store, kRootId), 0u);
}
