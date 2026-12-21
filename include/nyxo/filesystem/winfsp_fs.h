#pragma once

// Real WinFsp-backed filesystem for the N: drive.
//
// Naming maps 1:1 onto the metadata store: the root node is the drive root, and
// every directory is implicit (it exists once a child names it). Files live in
// the storage engine, so a file being copied onto N: is staged, sealed,
// encrypted and uploaded exactly as `nyxo.exe ctl put` would do.
//
// Reported capacity is an honest, configurable quota. The 1 PB figure in
// include/nyxo/version.h is a namespace *display limit*; pretending a Telegram
// account can hold 1 PB would make Explorer report free space that cannot be
// used. Total capacity here is the configured quota and free space is what is
// genuinely left of it, so a copy that cannot fit fails visibly instead of
// silently corrupting the accounting.

#include <cstdint>
#include <memory>
#include <string>

namespace nyxo::metadata {
class MetadataStore;
}

namespace nyxo::storage {
class StorageEngine;
}

namespace nyxo::filesystem {

struct WinFspVolumeConfig {
    // Drive to mount, e.g. "N:".
    std::string driveLetter = "N:";
    // Volume label shown by Explorer.
    std::string label = "NYXO STORAGE";
    // Total capacity reported to Windows. Default 1 PB (decimal) so the drive
    // matches the product's stated namespace limit; free space is real.
    std::uint64_t capacityBytes = 1'000'000'000'000'000ull;
    // metadata::Node id used as the drive root.
    std::int64_t rootNodeId = 1;
};

// True when the WinFsp driver is installed on this machine.
bool winfspAvailable();

// What Windows will see for this volume. Free space is capacity minus the
// bytes actually stored, so the total is only as real as the quota behind it.
struct VolumeSpace {
    std::uint64_t totalBytes = 0;
    std::uint64_t freeBytes = 0;
    std::uint64_t usedBytes = 0;
};

// A mounted (or mountable) drive. Creating one does not mount; call mount().
class WinFspFileSystem {
public:
    WinFspFileSystem(metadata::MetadataStore& store, storage::StorageEngine& engine,
                     WinFspVolumeConfig config);
    ~WinFspFileSystem();
    WinFspFileSystem(const WinFspFileSystem&) = delete;
    WinFspFileSystem& operator=(const WinFspFileSystem&) = delete;

    // Mounts the drive. On success the volume is visible to other processes.
    bool mount(std::string* error);
    // Unmounts and waits for the dispatcher to stop. Safe to call twice.
    void unmount();
    bool mounted() const;

    // Capacity accounting as currently reported to Windows.
    VolumeSpace space() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nyxo::filesystem
