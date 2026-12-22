// application_controller.cpp — real backend facade for the Qt GUI.
//
// Mirrors the runtime that tools/nyxo_ctl.cpp uses: the DPAPI-protected master
// key, the SQLite metadata store, the real TDLib client, and the storage engine.
// Every value the GUI shows comes from here; nothing is synthesized.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include "application_controller.h"

#include "nyxo/app/settings.h"
#include "nyxo/env.h"
#include "nyxo/filesystem/winfsp_fs.h"
#include "nyxo/metadata/store.h"
#include "nyxo/security/hash.h"
#include "nyxo/security/keystore.h"
#include "nyxo/storage/engine.h"
#include "nyxo/telegram/auth.h"
#include "nyxo/telegram/backend.h"
#include "nyxo/telegram/tdlib_client.h"
#include "nyxo/version.h"

namespace nyxo {

using namespace nyxo::metadata;
using namespace nyxo::security;
using namespace nyxo::storage;
using namespace nyxo::telegram;

namespace {

constexpr std::uint64_t kMiB = 1024ull * 1024ull;

struct Paths {
    std::filesystem::path root;
    std::filesystem::path keyFile;
    std::filesystem::path dbFile;
    std::filesystem::path stagingDir;
    std::filesystem::path settingsFile;
};

Paths makePaths() {
    Paths p;
    p.root = std::filesystem::path(TdlibClient::defaultDataRoot());
    p.keyFile = p.root / "keys" / "master.key";
    p.dbFile = p.root / "meta" / "nyxo.db";
    p.stagingDir = p.root / "staging";
    p.settingsFile = p.root / "settings.ini";
    return p;
}

// WinFsp presence: the driver is installed under the WinFsp registry key.
bool winfspInstalled() {
    HKEY key = nullptr;
    const wchar_t* subkeys[] = {
        L"SOFTWARE\\WOW6432Node\\WinFsp",
        L"SOFTWARE\\WinFsp",
    };
    for (const wchar_t* sub : subkeys) {
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, sub, 0, KEY_READ, &key) == ERROR_SUCCESS) {
            RegCloseKey(key);
            return true;
        }
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct ApplicationController::Impl {
    Paths paths;
    MasterKey key;
    bool keyLoaded = false;

    MetadataStore store;
    bool storeOpen = false;

    TdlibClient client;
    bool backendStarted = false;

    std::unique_ptr<StorageEngine> engine;
    bool engineStarted = false;

    mutable std::mutex mu;
    std::string lastError;
    std::string telegramError;
    std::string engineError;

    // Live-configurable settings; applied by restarting the engine.
    std::uint64_t desiredRamCache = 64ull * kMiB;
    std::size_t desiredConcurrency = 2;

    // Drive state. We only report mounted when a real WinFsp mount succeeded.
    std::atomic<bool> driveMounted{false};
    std::string driveLetter = "N:";
    std::unique_ptr<filesystem::WinFspFileSystem> volume;

    // Persisted preferences, loaded at startup.
    app::UserSettings settings;

    std::mutex eventMu;
    std::function<void()> eventCallback;

    void fireEvent() {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> g(eventMu);
            cb = eventCallback;
        }
        if (cb) cb();
    }

    bool openKey(std::string* error) {
        std::error_code ec;
        std::filesystem::create_directories(paths.keyFile.parent_path(), ec);
        bool created = false;
        if (!loadOrCreateMasterKey(paths.keyFile, key, &created, error)) return false;
        keyLoaded = true;
        return true;
    }

    bool openStore(std::string* error) {
        std::error_code ec;
        std::filesystem::create_directories(paths.dbFile.parent_path(), ec);
        if (ec) {
            if (error) *error = "cannot create metadata directory: " + ec.message();
            return false;
        }
        if (!store.open(paths.dbFile.string(), error)) return false;
        storeOpen = true;
        return true;
    }

    bool startTelegram(std::string* error) {
        BackendConfig cfg;
        cfg.credentials.apiId = envVar("NYXO_TG_API_ID");
        cfg.credentials.apiHash = envVar("NYXO_TG_API_HASH");
        if (!cfg.credentials.valid()) {
            if (error) {
                *error = "Telegram application credentials are not configured "
                         "(NYXO_TG_API_ID / NYXO_TG_API_HASH).";
            }
            return false;
        }
        const auto tdlib = paths.root / "tdlib";
        std::error_code ec;
        std::filesystem::create_directories(tdlib / "db", ec);
        std::filesystem::create_directories(tdlib / "files", ec);
        cfg.databaseDirectory = (tdlib / "db").string();
        cfg.filesDirectory = (tdlib / "files").string();
        cfg.logFile = (tdlib / "tdlib.log").string();
        cfg.logVerbosity = 1;
        if (keyLoaded) cfg.databaseEncryptionKey = deriveTdlibDatabaseKey(key);
        if (!client.start(cfg, error)) return false;
        backendStarted = true;
        return true;
    }

    bool startEngine(std::string* error) {
        if (engineStarted && engine) return true;
        if (!keyLoaded) {
            if (error) *error = "master key is not loaded";
            return false;
        }
        if (!storeOpen) {
            if (error) *error = "metadata store is not open";
            return false;
        }
        if (key.isZero()) {
            if (error) *error = "master key is all-zero; refusing to start the engine";
            return false;
        }
        EngineConfig cfg;
        cfg.stagingDir = paths.stagingDir;
        cfg.key = key;
        cfg.ramCacheBytes = static_cast<std::size_t>(desiredRamCache);
        cfg.uploadConcurrency = desiredConcurrency;
        engine = std::make_unique<StorageEngine>(store, client);
        if (!engine->start(cfg, error)) {
            engine.reset();
            engineStarted = false;
            return false;
        }
        engineStarted = true;
        return true;
    }

    void stopEngine() {
        if (engine) {
            engine->stop();
            engine.reset();
        }
        engineStarted = false;
    }

    void shutdown() {
        stopEngine();
        if (backendStarted) {
            client.stop();
            backendStarted = false;
        }
        if (storeOpen) {
            store.close();
            storeOpen = false;
        }
        if (keyLoaded) {
            key.wipe();
            keyLoaded = false;
        }
        driveMounted = false;
    }
};

// ---------------------------------------------------------------------------
// Construction / lifecycle
// ---------------------------------------------------------------------------
ApplicationController::ApplicationController() : impl_(std::make_unique<Impl>()) {
    impl_->paths = makePaths();
}

ApplicationController::~ApplicationController() {
    if (impl_) {
        std::lock_guard<std::mutex> g(impl_->mu);
        impl_->shutdown();
    }
}

bool ApplicationController::initialize(std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    std::error_code ec;
    std::filesystem::create_directories(impl_->paths.root, ec);

    if (!impl_->openKey(error)) {
        impl_->lastError = error ? *error : "cannot load master key";
        return false;
    }
    if (!impl_->openStore(error)) {
        impl_->lastError = error ? *error : "cannot open metadata store";
        return false;
    }
    // Telegram may legitimately be unavailable (no credentials configured);
    // record it but do not fail the whole app, so the GUI can explain it.
    std::string tgError;
    if (!impl_->startTelegram(&tgError)) {
        impl_->telegramError = tgError;
        if (error) *error = tgError;
        // Continue: engine can start once Telegram is ready, but the engine's
        // uploads would fail. We still start it so metadata reads work.
    }
    // Engine start may fail if Telegram never came up; keep the reason.
    std::string engError;
    if (!impl_->startEngine(&engError)) {
        impl_->engineError = engError;
        if (error && impl_->telegramError.empty()) *error = engError;
    }
    return true;
}

bool ApplicationController::startEngine(std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (impl_->startEngine(error)) {
        impl_->engineError.clear();
        return true;
    }
    if (error) impl_->engineError = *error;
    return false;
}

void ApplicationController::shutdown() {
    std::lock_guard<std::mutex> g(impl_->mu);
    impl_->shutdown();
}

void ApplicationController::setEventCallback(EventCallback cb) {
    std::lock_guard<std::mutex> g(impl_->eventMu);
    impl_->eventCallback = std::move(cb);
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------
StatusSnapshot ApplicationController::snapshot() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    StatusSnapshot s;

    s.telegramStarted = impl_->backendStarted;
    if (impl_->backendStarted) {
        const BackendStatus st = impl_->client.status();
        s.telegramConnection = static_cast<int>(st.connection);
        s.authState = static_cast<int>(impl_->client.authState());
        if (!st.message.empty()) s.telegramError = st.message;
        const AccountInfo acct = impl_->client.account();
        if (!acct.displayName.empty()) {
            s.accountName = acct.displayName;
        } else if (!acct.username.empty()) {
            s.accountName = acct.username;
        }
        const std::string authErr = impl_->client.lastError();
        if (s.telegramError.empty() && !authErr.empty()) s.telegramError = authErr;
    } else if (!impl_->telegramError.empty()) {
        s.telegramError = impl_->telegramError;
    }
    s.authPrompt = std::string(toString(promptFor(static_cast<AuthState>(s.authState))));

    s.engineStarted = impl_->engineStarted;
    if (impl_->engineStarted && impl_->engine) {
        const EngineStats st = impl_->engine->stats();
        s.pendingBytes = st.pendingBytes;
        s.syncedBytes = st.syncedBytes;
        s.cacheBytes = st.cacheBytes;
        s.cacheHits = st.cacheHits;
        s.cacheMisses = st.cacheMisses;
        s.queuedSegments = st.queuedSegments;
        s.activeUploads = st.activeUploads;
    }
    if (!impl_->engineError.empty()) s.engineError = impl_->engineError;

    if (impl_->storeOpen) {
        s.metadataSyncedBytes = impl_->store.syncedBytes();
        s.metadataPendingBytes = impl_->store.pendingBytes();
        s.rootNodeId = kRootId;
    }

    s.driveMounted = impl_->driveMounted.load();
    s.driveLetter = impl_->driveLetter;
    s.winfspAvailable = winfspInstalled();
    return s;
}

std::string ApplicationController::lastError() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    return impl_->lastError;
}

// ---------------------------------------------------------------------------
// Telegram
// ---------------------------------------------------------------------------
bool ApplicationController::submitPhoneNumber(std::string_view phone, std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) {
        if (error) *error = "Telegram is not available in this session.";
        return false;
    }
    if (!impl_->client.submitPhoneNumber(phone)) {
        if (error) *error = impl_->client.lastError();
        return false;
    }
    return true;
}

bool ApplicationController::submitCode(std::string_view code, std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) {
        if (error) *error = "Telegram is not available in this session.";
        return false;
    }
    if (!impl_->client.submitCode(code)) {
        if (error) *error = impl_->client.lastError();
        return false;
    }
    return true;
}

bool ApplicationController::submitPassword(std::string_view password, std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) {
        if (error) *error = "Telegram is not available in this session.";
        return false;
    }
    if (!impl_->client.submitPassword(password)) {
        if (error) *error = impl_->client.lastError();
        return false;
    }
    return true;
}

bool ApplicationController::registerUser(std::string_view firstName,
                                        std::string_view lastName,
                                        std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) {
        if (error) *error = "Telegram is not available in this session.";
        return false;
    }
    if (!impl_->client.registerUser(firstName, lastName)) {
        if (error) *error = impl_->client.lastError();
        return false;
    }
    return true;
}

bool ApplicationController::submitEmail(std::string_view email, std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) {
        if (error) *error = "Telegram is not available in this session.";
        return false;
    }
    if (!impl_->client.submitEmail(email)) {
        if (error) *error = impl_->client.lastError();
        return false;
    }
    return true;
}

bool ApplicationController::submitEmailCode(std::string_view code, std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) {
        if (error) *error = "Telegram is not available in this session.";
        return false;
    }
    if (!impl_->client.submitEmailCode(code)) {
        if (error) *error = impl_->client.lastError();
        return false;
    }
    return true;
}

bool ApplicationController::resendCode(std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) {
        if (error) *error = "Telegram is not available in this session.";
        return false;
    }
    if (!impl_->client.resendCode()) {
        if (error) *error = impl_->client.lastError();
        return false;
    }
    return true;
}

bool ApplicationController::logOutTelegram(std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) {
        if (error) *error = "Telegram is not available in this session.";
        return false;
    }
    impl_->client.logOut();
    return true;
}

bool ApplicationController::telegramAuthorized() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) return false;
    return impl_->client.authState() == AuthState::Ready;
}

// ---------------------------------------------------------------------------
// Drive
// ---------------------------------------------------------------------------
bool ApplicationController::mountDrive(std::string_view driveLetter, std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (impl_->volume && impl_->volume->mounted()) {
        if (error) *error = "A NYXO volume is already mounted.";
        return false;
    }
    if (!impl_->engineStarted || !impl_->engine) {
        if (error) *error = "The storage engine is not running yet, so there is nothing to mount.";
        return false;
    }

    if (!filesystem::winfspAvailable()) {
        if (error) {
            *error =
                "Windows cannot mount a drive without the WinFsp filesystem driver. "
                "Install WinFsp, then try again.";
        }
        return false;
    }

    filesystem::WinFspVolumeConfig config;
    config.driveLetter = std::string(driveLetter);
    config.capacityBytes = kMaxVirtualCapacity;
    try {
        auto volume = std::make_unique<filesystem::WinFspFileSystem>(impl_->store, *impl_->engine,
                                                                    std::move(config));
        std::string mountError;
        if (!volume->mount(&mountError)) {
            if (error) *error = mountError.empty() ? "WinFsp refused the mount." : mountError;
            return false;
        }
        impl_->volume = std::move(volume);
    } catch (const std::exception& ex) {
        if (error) *error = std::string("Mount failed: ") + ex.what();
        return false;
    }

    impl_->driveLetter = std::string(driveLetter);
    impl_->driveMounted = true;
    return true;
}

void ApplicationController::unmountDrive() {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (impl_->volume) {
        impl_->volume->unmount();
        impl_->volume.reset();
    }
    impl_->driveMounted = false;
}

bool ApplicationController::driveMounted() const {
    return impl_->driveMounted.load();
}

// ---------------------------------------------------------------------------
// Transfers / activity
// ---------------------------------------------------------------------------
std::vector<TransferRow> ApplicationController::transfers() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    std::vector<TransferRow> rows;
    if (!impl_->storeOpen || !impl_->engineStarted) return rows;

    // Every node that is not Synced is, by definition, still being worked on.
    for (const SyncState state :
         {SyncState::LocalPending, SyncState::Uploading, SyncState::Downloading,
          SyncState::RecoveryRequired, SyncState::Failed}) {
        for (const Node& node : impl_->store.nodesInState(state)) {
            if (node.type != NodeType::File) continue;
            TransferRow row;
            row.nodeId = node.id;
            row.name = node.name;
            row.size = node.size;
            row.state = std::string(toString(state));
            std::uint64_t uploaded = 0;
            for (const Segment& seg : impl_->store.segments(node.id)) {
                if (seg.state == SegmentState::Confirmed) {
                    uploaded += seg.length;
                } else {
                    uploaded += std::min<std::uint64_t>(seg.uploadedBytes, seg.length);
                }
            }
            row.uploaded = std::min(uploaded, node.size);
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

std::vector<ActivityRow> ApplicationController::recentActivity() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    std::vector<ActivityRow> rows;
    if (!impl_->storeOpen) return rows;

    for (const Node& node : impl_->store.nodesInState(SyncState::Synced)) {
        if (node.type != NodeType::File) continue;
        ActivityRow row;
        row.name = node.name;
        row.direction = "Upload";
        row.state = "Synced";
        row.bytes = node.size;
        rows.push_back(std::move(row));
        if (rows.size() >= 50) break;
    }
    return rows;
}

bool ApplicationController::cancelAllTransfers(std::string* error) {
    std::lock_guard<std::mutex> g(impl_->mu);
    // The engine intentionally has no "cancel" of a confirmed remote upload; it
    // can stop active work by shutting down its workers. We restart the engine,
    // which re-queues unconfirmed segments for recovery after the stop.
    if (!impl_->engineStarted) {
        if (error) *error = "The storage engine is not running.";
        return false;
    }
    impl_->stopEngine();
    std::string engError;
    if (!impl_->startEngine(&engError)) {
        if (error) *error = engError;
        impl_->engineError = engError;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------
void ApplicationController::setRamCacheBytes(std::uint64_t bytes) {
    std::lock_guard<std::mutex> g(impl_->mu);
    impl_->desiredRamCache = bytes;
}

void ApplicationController::setUploadConcurrency(std::size_t n) {
    std::lock_guard<std::mutex> g(impl_->mu);
    impl_->desiredConcurrency = std::max<std::size_t>(1, n);
}

std::size_t ApplicationController::uploadConcurrency() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    return impl_->desiredConcurrency;
}

std::uint64_t ApplicationController::ramCacheBytes() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    return impl_->desiredRamCache;
}

// ---------------------------------------------------------------------------
// Persisted preferences
// ---------------------------------------------------------------------------
app::UserSettings ApplicationController::settings() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    return impl_->settings;
}

bool ApplicationController::saveSettings(const app::UserSettings& settings, std::string* error) {
    {
        std::lock_guard<std::mutex> g(impl_->mu);
        impl_->settings = settings;
        impl_->desiredRamCache = settings.ramCacheBytes;
        impl_->desiredConcurrency = std::max<std::size_t>(1, settings.uploadConcurrency);
        impl_->driveLetter = settings.driveLetter;
    }
    const app::SettingsStore store(impl_->paths.settingsFile);
    return store.save(settings, error);
}

bool ApplicationController::autoMountDrive(std::string* error) {
    const app::SettingsStore store(impl_->paths.settingsFile);
    const app::UserSettings settings = store.load();
    if (!settings.autoMount) {
        if (error) *error = "Automatic mounting is turned off in the settings.";
        return false;
    }
    return mountDrive(settings.driveLetter, error);
}

std::size_t ApplicationController::retryFailedUploads(std::string* error) {
    if (!impl_->engine) {
        if (error) *error = "The storage engine is not running.";
        return 0;
    }
    return impl_->engine->retryFailed(error);
}

// ---------------------------------------------------------------------------
// Start with Windows
//
// Delegated to nyxo::app so the GUI and the CLI register exactly the same
// per-user HKCU Run entry. A Run value needs no administrator rights, unlike a
// Task Scheduler ONLOGON task, so enabling this never prompts for elevation.
// ---------------------------------------------------------------------------
bool ApplicationController::startWithWindowsEnabled() const {
    return app::autoStartRegistered();
}

bool ApplicationController::setStartWithWindows(bool enabled, std::string* error) {
    if (!enabled) {
        if (!app::disableAutoStart(error)) return false;
    } else if (!app::enableAutoStart(error)) {
        return false;
    }

    // Keep the persisted preference and the registry entry in agreement.
    app::UserSettings current = settings();
    current.autoMount = enabled;
    return saveSettings(current, error);
}

// ---------------------------------------------------------------------------
// Identity
// ---------------------------------------------------------------------------
std::filesystem::path ApplicationController::dataRoot() const {
    return impl_->paths.root;
}

std::string ApplicationController::accountDisplayName() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    if (!impl_->backendStarted) return {};
    return impl_->client.account().displayName;
}

}  // namespace nyxo
