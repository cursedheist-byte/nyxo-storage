#pragma once

// ApplicationController — the single boundary between the Qt GUI and the real
// storage engine.
//
// The GUI never talks to TDLib, SQLite, the keystore, or the engine's internal
// types directly. It asks this controller for immutable snapshots and submits
// user actions; the controller performs them on the real backend machinery that
// nyxo_ctl uses, with identical paths, keys, encryption and error handling.
//
// Thread safety: every public method is safe to call from any thread. Snapshots
// are returned by value. Callbacks (callbacks() -> onEvent) fire on engine
// worker threads, so the GUI must marshal them to the GUI thread itself.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "nyxo/app/settings.h"

namespace nyxo {

// Everything the dashboard needs, sampled atomically at one instant.
struct StatusSnapshot {
    // Telegram
    bool telegramStarted = false;
    int telegramConnection = 0;     // nyxo::telegram::ConnectionState
    int authState = 0;              // nyxo::telegram::AuthState
    std::string authPrompt;         // "phone number", "code", ...
    std::string telegramError;      // last backend error text (safe to show)
    std::string accountName;

    // Engine
    bool engineStarted = false;
    std::uint64_t pendingBytes = 0;
    std::uint64_t syncedBytes = 0;
    std::uint64_t cacheBytes = 0;
    std::uint64_t cacheHits = 0;
    std::uint64_t cacheMisses = 0;
    std::size_t queuedSegments = 0;
    std::size_t activeUploads = 0;
    std::string engineError;        // last engine failure text (safe to show)

    // Filesystem / drive
    bool driveMounted = false;
    std::string driveLetter = "N:";
    bool winfspAvailable = false;

    // Metadata accounting
    std::uint64_t metadataSyncedBytes = 0;
    std::uint64_t metadataPendingBytes = 0;
    std::int64_t rootNodeId = 0;
    // Bumped by the metadata store on every committed change. The GUI uses it
    // to avoid rebuilding tables and to know when an automatic vault backup is
    // due.
    std::uint64_t metadataVersion = 0;
};

// State of the encrypted, Telegram-backed index vault (cross-device restore).
struct VaultStatus {
    bool passphraseSet = false;   // kept in memory for this session only
    bool telegramReady = false;
    std::uint64_t accountId = 0;
    bool lastOk = false;
    std::string lastMessage;      // outcome of the last backup/restore
    std::uint64_t metadataVersion = 0;
    std::uint64_t backedUpVersion = 0;  // metadata version last uploaded
};

// One row in the transfer manager. Real engine data only.
struct TransferRow {
    std::int64_t nodeId = 0;
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t uploaded = 0;
    std::string state;   // LocalPending / Uploading / Synced / Failed ...
    double fraction() const { return size == 0 ? 0.0 : double(uploaded) / double(size); }
};

// One row in the recent-activity table.
struct ActivityRow {
    std::string name;
    std::string direction;  // "Upload" / "Download"
    std::string state;
    std::uint64_t bytes = 0;
};

class ApplicationController {
public:
    ApplicationController();
    ~ApplicationController();
    ApplicationController(const ApplicationController&) = delete;
    ApplicationController& operator=(const ApplicationController&) = delete;

    // ---- lifecycle -------------------------------------------------------
    // Loads/creates the master key, opens metadata, starts TDLib and (if the
    // key is present) the storage engine. Safe to call once at startup.
    // Returns false and fills error() on a hard failure; the app can still
    // render an explanatory screen.
    bool initialize(std::string* error);

    // Attempts to start the storage engine if it is not running yet.
    bool startEngine(std::string* error);
    void shutdown();

    // ---- status ----------------------------------------------------------
    StatusSnapshot snapshot() const;
    std::string lastError() const;

    // ---- Telegram actions ------------------------------------------------
    bool submitPhoneNumber(std::string_view phone, std::string* error);
    bool submitCode(std::string_view code, std::string* error);
    bool submitPassword(std::string_view password, std::string* error);
    // Only valid when Telegram asks for a name (authorizationStateWaitRegistration).
    bool registerUser(std::string_view firstName, std::string_view lastName,
                      std::string* error);
    bool submitEmail(std::string_view email, std::string* error);
    bool submitEmailCode(std::string_view code, std::string* error);
    // Asks Telegram to send a fresh login code; used by the "Resend code" button.
    bool resendCode(std::string* error);
    bool logOutTelegram(std::string* error);
    bool telegramAuthorized() const;

    // ---- drive -----------------------------------------------------------
    // Honest result: mounting needs WinFsp + driver + admin rights. When those
    // are missing this returns false with an explicit, user-facing reason.
    bool mountDrive(std::string_view driveLetter, std::string* error);
    void unmountDrive();
    bool driveMounted() const;

    // ---- transfers -------------------------------------------------------
    std::vector<TransferRow> transfers() const;
    std::vector<ActivityRow> recentActivity() const;
    bool cancelAllTransfers(std::string* error);

    // ---- settings (applied to the live engine configuration) -------------
    void setRamCacheBytes(std::uint64_t bytes);
    void setUploadConcurrency(std::size_t n);
    std::size_t uploadConcurrency() const;
    std::uint64_t ramCacheBytes() const;

    // ---- persisted preferences -------------------------------------------
    // The whole settings block, loaded at startup and written on change.
    app::UserSettings settings() const;
    bool saveSettings(const app::UserSettings& settings, std::string* error);

    // Mount the configured drive without user interaction. Used by the
    // sign-in task so the drive is present as soon as Windows starts; returns
    // false with a reason when WinFsp, the driver or the engine is unavailable.
    bool autoMountDrive(std::string* error);

    // Register/remove the "mount on sign-in" scheduled task for this user.
    // No elevation is required: a per-user task runs at logon with the user's
    // own token, which is exactly what a drive mount needs.
    bool setStartWithWindows(bool enabled, std::string* error);
    bool startWithWindowsEnabled() const;

    // Re-queue uploads that previously failed (for example while offline).
    std::size_t retryFailedUploads(std::string* error);

    // ---- encrypted index vault (cross-device restore) --------------------
    // The passphrase lives only in memory for this session. It wraps the
    // account master key inside the encrypted snapshot uploaded to Telegram
    // Saved Messages; it is never written to disk or logged.
    VaultStatus vaultStatus() const;
    bool setVaultPassphrase(std::string_view passphrase, std::string* error);
    void clearVaultPassphrase();
    bool backupVault(std::string* info, std::string* error);
    bool restoreVault(std::string* info, std::string* error);

    // ---- paths / identity ------------------------------------------------
    std::filesystem::path dataRoot() const;
    std::string accountDisplayName() const;

    // ---- engine events ---------------------------------------------------
    using EventCallback = std::function<void()>;
    void setEventCallback(EventCallback cb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nyxo
