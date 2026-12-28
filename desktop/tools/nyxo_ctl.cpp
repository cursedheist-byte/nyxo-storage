// nyxo_ctl: command-line front end for the NYXO STORAGE engine.
//
//   nyxo_ctl status
//   nyxo_ctl put <local-file> <remote-path>
//   nyxo_ctl get <remote-path> <local-file>
//   nyxo_ctl ls [remote-dir]
//   nyxo_ctl stat <remote-path>
//   nyxo_ctl rm <remote-path>
//   nyxo_ctl mkdir <remote-dir>
//   nyxo_ctl check
//   nyxo_ctl recovery-create <output-file>
//   nyxo_ctl recovery-restore <input-file>
//
// Content is encrypted with AES-256-GCM under the DPAPI-protected master key
// (keys/master.key) before it is uploaded to Telegram Saved Messages; metadata
// lives in a local SQLite database. Telegram credentials come from
// NYXO_TG_API_ID / NYXO_TG_API_HASH (owner-level, never entered by end users).
//
// Commands that need Telegram (put/get/rm) use the persisted TDLib session. If
// the session is not authorized yet they prompt for the owner's phone number,
// the login code Telegram sends, and the 2FA password if enabled.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <conio.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "nyxo/app/account_scope.h"
#include "nyxo/app/settings.h"
#include "nyxo/env.h"
#include "nyxo/filesystem/winfsp_fs.h"
#include "nyxo/metadata/store.h"
#include "nyxo/security/hash.h"
#include "nyxo/security/keystore.h"
#include "nyxo/storage/engine.h"
#include "nyxo/telegram/tdlib_client.h"
#include "nyxo/vault/vault.h"
#include "nyxo/version.h"

using namespace nyxo;
using namespace nyxo::metadata;
using namespace nyxo::security;
using namespace nyxo::storage;
using namespace nyxo::telegram;
using namespace nyxo::filesystem;
using namespace std::chrono_literals;

namespace {

constexpr std::uint64_t kIoChunk = 4ull * 1024 * 1024;
constexpr std::uint64_t kMiB = 1024ull * 1024;

// How the tool was invoked: "nyxo_ctl" standalone, or "nyxo ctl" inside the
// single-binary build. Help and usage lines print this so the commands they
// suggest actually work.
constexpr const char* kDefaultProg = "nyxo_ctl";
std::string g_prog = kDefaultProg;

struct Paths {
    std::filesystem::path root;
    std::filesystem::path keyFile;
    std::filesystem::path dbFile;
    std::filesystem::path stagingDir;
};

Paths pathsFromAccount(const app::AccountPaths& ap) {
    Paths p;
    p.root = ap.root;
    p.keyFile = ap.keyFile;
    p.dbFile = ap.dbFile;
    p.stagingDir = ap.stagingDir;
    return p;
}

Paths makePaths() {
    return pathsFromAccount(app::offlineScopePaths(std::filesystem::path(TdlibClient::defaultDataRoot())));
}

std::string readLine(const char* prompt) {
    std::cout << prompt << std::flush;
    std::string line;
    std::getline(std::cin, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

std::string readSecret(const char* prompt) {
    std::cout << prompt << std::flush;
    std::string out;
    for (;;) {
        const int c = _getch();
        if (c == '\r' || c == '\n') break;
        if (c == 3) {
            std::cout << "\n";
            std::exit(130);
        }
        if (c == 8) {
            if (!out.empty()) {
                out.pop_back();
                std::cout << "\b \b" << std::flush;
            }
            continue;
        }
        if (c >= 32) {
            out.push_back(static_cast<char>(c));
            std::cout << '*' << std::flush;
        }
    }
    std::cout << "\n";
    return out;
}

std::string keyFingerprint(const MasterKey& key) {
    // Non-reversible identifier safe to print. Never print the key itself.
    return sha256Hex("NYXO-KEY-FINGERPRINT-V1|" + key.toHex()).substr(0, 16);
}

std::string formatBytes(std::uint64_t bytes) {
    if (bytes >= 1024ull * 1024 * 1024) {
        return std::format("{:.2f} GiB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    }
    if (bytes >= kMiB) return std::format("{:.2f} MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    if (bytes >= 1024) return std::format("{:.1f} KiB", static_cast<double>(bytes) / 1024.0);
    return std::format("{} bytes", bytes);
}

bool parseRemotePath(std::string_view remote, std::vector<std::string>& out, std::string* error) {
    out.clear();
    std::size_t i = 0;
    while (i <= remote.size()) {
        std::size_t j = remote.find_first_of("/\\", i);
        if (j == std::string_view::npos) j = remote.size();
        const std::string comp(remote.substr(i, j - i));
        if (!comp.empty() && comp != ".") {
            if (comp == "..") {
                if (error) *error = "remote paths must not contain '..'";
                return false;
            }
            if (!MetadataStore::isValidName(comp)) {
                if (error) *error = "invalid path component: \"" + comp + "\"";
                return false;
            }
            out.push_back(comp);
        }
        if (j == remote.size()) break;
        i = j + 1;
    }
    return true;
}

// Resolves a component list from the root. Empty components = root directory.
std::optional<Node> resolvePath(const MetadataStore& store, const std::vector<std::string>& comps,
                                std::string* error) {
    if (comps.empty()) {
        auto root = store.node(kRootId);
        if (!root && error) *error = "metadata root is missing";
        return root;
    }
    std::int64_t parent = kRootId;
    std::optional<Node> current;
    for (std::size_t i = 0; i < comps.size(); ++i) {
        auto child = store.child(parent, comps[i]);
        if (!child) {
            if (error) *error = "no such path component: \"" + comps[i] + "\"";
            return std::nullopt;
        }
        if (child->type != NodeType::Directory && i + 1 < comps.size()) {
            if (error) *error = "\"" + comps[i] + "\" is not a directory";
            return std::nullopt;
        }
        parent = child->id;
        current = std::move(child);
    }
    return current;
}

std::int64_t ensureDirectories(StorageEngine& engine, MetadataStore& store,
                               const std::vector<std::string>& comps, std::string* error) {
    std::int64_t parent = kRootId;
    for (const auto& name : comps) {
        auto existing = store.child(parent, name);
        if (existing) {
            if (existing->type != NodeType::Directory) {
                if (error) *error = "\"" + name + "\" exists and is not a directory";
                return 0;
            }
            parent = existing->id;
            continue;
        }
        const std::int64_t id = engine.createDirectory(parent, name, error);
        if (id == 0) return 0;
        parent = id;
    }
    return parent;
}

struct Runtime {
    std::filesystem::path root;
    Paths paths;
    MasterKey key;
    MasterKey tdlibKey;
    bool tdlibKeyLoaded = false;
    std::uint64_t accountId = 0;  // Telegram user id once authorized
    MetadataStore store;
    TdlibClient client;
    std::unique_ptr<StorageEngine> engine;

    bool keyLoaded = false;
    bool storeOpen = false;
    bool backendStarted = false;

    Runtime() {
        root = std::filesystem::path(TdlibClient::defaultDataRoot());
        paths = pathsFromAccount(app::offlineScopePaths(root));
    }
    ~Runtime() { shutdown(); }
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    void shutdown() {
        if (engine) {
            engine->stop();
            engine.reset();
        }
        if (backendStarted) {
            client.stop();
            backendStarted = false;
        }
        if (storeOpen) {
            store.close();
            storeOpen = false;
        }
        key.wipe();
        tdlibKey.wipe();
    }
};

bool loadOrCreateKey(Runtime& rt, std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(rt.paths.keyFile.parent_path(), ec);
    bool created = false;
    if (!loadOrCreateMasterKey(rt.paths.keyFile, rt.key, &created, error)) return false;
    rt.keyLoaded = true;
    if (created) {
        std::cout << "Created master key (" << keyFingerprint(rt.key) << ") at "
                  << rt.paths.keyFile.string()
                  << "\n  It is protected with Windows DPAPI for this user on this machine."
                  << "\n  Create a passphrase recovery file now: nyxo_ctl recovery-create <file>"
                  << std::endl;
    }
    return true;
}

bool loadKeyIfPresent(Runtime& rt, std::string* error) {
    std::error_code ec;
    if (!std::filesystem::exists(rt.paths.keyFile, ec)) {
        if (error) *error = "master key not found at " + rt.paths.keyFile.string();
        return false;
    }
    if (!loadKeyFile(rt.paths.keyFile, rt.key, error)) return false;
    rt.keyLoaded = true;
    return true;
}

bool openStore(Runtime& rt, std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(rt.paths.dbFile.parent_path(), ec);
    if (ec) {
        if (error) *error = "cannot create metadata directory: " + ec.message();
        return false;
    }
    if (!rt.store.open(rt.paths.dbFile.string(), error)) return false;
    rt.storeOpen = true;
    return true;
}

bool startTelegram(Runtime& rt, std::string* error) {
    BackendConfig cfg;
    cfg.credentials.apiId = envVar("NYXO_TG_API_ID");
    cfg.credentials.apiHash = envVar("NYXO_TG_API_HASH");
    if (!cfg.credentials.valid()) {
        if (error) {
            *error = "NYXO_TG_API_ID / NYXO_TG_API_HASH are not set. Run from a shell that sourced "
                     "scripts\\telegram.local.bat (for example scripts\\ctl.bat).";
        }
        return false;
    }
    if (!rt.tdlibKeyLoaded) {
        if (!app::loadOrCreateTdlibKey(rt.root, rt.tdlibKey, error)) return false;
        rt.tdlibKeyLoaded = true;
    }
    const auto tdlib = rt.root / "tdlib";
    std::error_code ec;
    std::filesystem::create_directories(tdlib / "db", ec);
    std::filesystem::create_directories(tdlib / "files", ec);
    cfg.databaseDirectory = (tdlib / "db").string();
    cfg.filesDirectory = (tdlib / "files").string();
    cfg.logFile = (tdlib / "tdlib.log").string();
    cfg.logVerbosity = 1;
    cfg.databaseEncryptionKey = deriveTdlibDatabaseKey(rt.tdlibKey);
    if (!rt.client.start(cfg, error)) return false;
    rt.backendStarted = true;
    return true;
}

// Records the signed-in account and points rt.paths at that account's local
// data scope (legacy locations for the primary account, accounts/<id> for any
// additional account).
bool applyAuthorizedScope(Runtime& rt, std::string* error) {
    AccountInfo acc = rt.client.account();
    for (int i = 0; acc.userId == 0 && i < 100; ++i) {
        std::this_thread::sleep_for(100ms);
        acc = rt.client.account();
    }
    if (acc.userId <= 0) {
        if (error) *error = "Telegram did not report the signed-in account id";
        return false;
    }
    rt.accountId = static_cast<std::uint64_t>(acc.userId);
    if (app::primaryAccountId(rt.root) == 0) {
        if (!app::bindPrimaryAccount(rt.root, rt.accountId, error)) return false;
    }
    if (!app::setActiveAccount(rt.root, rt.accountId, error)) return false;
    rt.paths = pathsFromAccount(app::pathsForAccount(rt.root, rt.accountId));
    return true;
}

// Interactive authorization: phone -> login code from Telegram -> 2FA password.
// Returns true only when the account is authorized.
bool ensureAuthorized(Runtime& rt) {
    if (rt.client.authState() == AuthState::Ready) {
        std::string scopeError;
        if (!applyAuthorizedScope(rt, &scopeError)) {
            std::cout << "ACCOUNT ERROR: " << scopeError << std::endl;
            return false;
        }
        return true;
    }
    std::cout << "Telegram authorization required." << std::endl;
    const auto deadline = std::chrono::steady_clock::now() + 15min;
    while (std::chrono::steady_clock::now() < deadline) {
        const AuthState auth = rt.client.authState();
        switch (auth) {
            case AuthState::WaitPhoneNumber: {
                const std::string phone = readLine("Phone number in international format (+...): ");
                if (phone.empty()) break;
                if (rt.client.submitPhoneNumber(phone)) {
                    std::cout << "  phone submitted; Telegram is sending the login code to your "
                                 "Telegram app..."
                              << std::endl;
                    std::this_thread::sleep_for(500ms);
                } else {
                    std::cout << "  rejected: " << rt.client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::WaitCode: {
                const std::string code = readLine("Login code from your Telegram app: ");
                if (code.empty()) break;
                if (rt.client.submitCode(code)) {
                    std::cout << "  code accepted; waiting..." << std::endl;
                    std::this_thread::sleep_for(500ms);
                } else {
                    std::cout << "  rejected: " << rt.client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::WaitPassword: {
                const std::string pw = readSecret("Two-step verification password (hidden): ");
                if (pw.empty()) break;
                if (rt.client.submitPassword(pw)) {
                    std::cout << "  password accepted; waiting..." << std::endl;
                    std::this_thread::sleep_for(500ms);
                } else {
                    std::cout << "  rejected: " << rt.client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::Ready: {
                AccountInfo acc;
                for (int i = 0; i < 100; ++i) {
                    acc = rt.client.account();
                    if (acc.userId != 0) break;
                    std::this_thread::sleep_for(100ms);
                }
                std::cout << "Authorized as \"" << acc.displayName << "\" (user " << acc.userId << ")"
                          << std::endl;
                std::string scopeError;
                if (!applyAuthorizedScope(rt, &scopeError)) {
                    std::cout << "ACCOUNT ERROR: " << scopeError << std::endl;
                    return false;
                }
                return true;
            }
            case AuthState::Error:
                std::cout << "AUTH ERROR: " << rt.client.lastError() << std::endl;
                return false;
            case AuthState::Closing:
            case AuthState::Closed:
                std::cout << "TDLib closed the session." << std::endl;
                return false;
            default:
                break;
        }
        std::this_thread::sleep_for(150ms);
    }
    std::cout << "AUTH TIMEOUT at auth=" << toString(rt.client.authState())
              << " connection=" << toString(rt.client.status().connection) << std::endl;
    return false;
}

// Loads key (creating it when allowed), opens metadata and starts Telegram +
// storage engine, authorizing the owner interactively when necessary.
bool bringUp(Runtime& rt, bool allowCreateKey, int* exitCode) {
    std::string error;
    // Telegram comes first now: the signed-in account decides which local data
    // scope (key, metadata database, staging) this session opens.
    if (!startTelegram(rt, &error)) {
        std::cout << "TELEGRAM ERROR: " << error << std::endl;
        if (exitCode) *exitCode = 1;
        return false;
    }
    if (!ensureAuthorized(rt)) {
        if (exitCode) *exitCode = 3;
        return false;
    }
    if (allowCreateKey ? !loadOrCreateKey(rt, &error) : !loadKeyIfPresent(rt, &error)) {
        std::cout << "KEY ERROR: " << error << std::endl;
        if (exitCode) *exitCode = 1;
        return false;
    }
    if (!openStore(rt, &error)) {
        std::cout << "METADATA ERROR: " << error << std::endl;
        if (exitCode) *exitCode = 1;
        return false;
    }
    EngineConfig cfg;
    cfg.stagingDir = rt.paths.stagingDir;
    cfg.key = rt.key;
    rt.engine = std::make_unique<StorageEngine>(rt.store, rt.client);
    if (!rt.engine->start(cfg, &error)) {
        std::cout << "ENGINE ERROR: " << error << std::endl;
        rt.engine.reset();
        if (exitCode) *exitCode = 1;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// commands
// ---------------------------------------------------------------------------
void printUsage() {
    std::cout << "NYXO STORAGE " << versionString() << " - encrypted storage backed by Telegram\n\n"
              << "Usage:\n"
              << "  " << g_prog << " status\n"
              << "  " << g_prog << " put <local-file> <remote-path>\n"
              << "  " << g_prog << " get <remote-path> <local-file>\n"
              << "  " << g_prog << " ls [remote-dir]\n"
              << "  " << g_prog << " stat <remote-path>\n"
              << "  " << g_prog << " rm <remote-path>\n"
              << "  " << g_prog << " mkdir <remote-dir>\n"
              << "  " << g_prog << " check\n"
              << "  " << g_prog << " recovery-create <output-file>\n"
              << "  " << g_prog << " recovery-restore <input-file>\n"
              << "  " << g_prog << " vault-save\n"
              << "  " << g_prog << " vault-restore\n"
              << "  " << g_prog << " --version\n\n"
              << "Remote paths are relative to the drive root (e.g. docs/report.pdf).\n"
              << "Files are AES-256-GCM encrypted locally before upload. A file is reported\n"
              << "stored only after Telegram confirmed every uploaded segment.\n"
              << "Data root: NYXO_DATA_DIR (default under %LOCALAPPDATA%)\n"
              << std::endl;
}

int cmdStatus() {
    Runtime rt;
    const Paths paths = rt.paths;
    std::cout << "NYXO STORAGE " << versionString() << "\n"
              << "Data root: " << paths.root.string() << "\n";

    std::string error;
    const bool haveKey = loadKeyIfPresent(rt, &error);
    if (haveKey) {
        std::cout << "Master key: present (" << keyFingerprint(rt.key) << "), file "
                  << paths.keyFile.string() << "\n";
    } else {
        std::cout << "Master key: not initialized (" << error << ")\n";
    }
    const std::filesystem::path keyRecovery = paths.root / "keys" / "recovery.nyxorec";
    std::error_code ec;
    std::cout << "Recovery file: "
              << (std::filesystem::exists(keyRecovery, ec) ? keyRecovery.string() : "(none)") << "\n";

    if (std::filesystem::exists(paths.dbFile, ec)) {
        MetadataStore store;
        if (store.open(paths.dbFile.string(), &error)) {
            std::cout << "Metadata: " << paths.dbFile.string() << "\n"
                      << "  synced (confirmed by Telegram): " << formatBytes(store.syncedBytes())
                      << "\n"
                      << "  pending (not yet confirmed):    " << formatBytes(store.pendingBytes())
                      << "\n";
            std::string report;
            const bool ok = store.checkIntegrity(&report);
            std::cout << "  integrity: " << (ok ? "OK" : "FAILED") << "\n";
            if (!ok) std::cout << report << "\n";
            store.close();
        } else {
            std::cout << "Metadata: cannot open: " << error << "\n";
        }
    } else {
        std::cout << "Metadata: not initialized yet\n";
    }

    const std::string apiId = envVar("NYXO_TG_API_ID");
    const std::string apiHash = envVar("NYXO_TG_API_HASH");
    if (apiId.empty() || apiHash.empty()) {
        std::cout << "Telegram: credentials not set in this shell (use scripts\\ctl.bat)\n";
        return 0;
    }

    if (!startTelegram(rt, &error)) {
        std::cout << "Telegram: start failed: " << error << "\n";
        return 1;
    }
    // Give TDLib a few seconds to report its persisted state.
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (std::chrono::steady_clock::now() < deadline) {
        const AuthState auth = rt.client.authState();
        if (auth != AuthState::Uninitialized &&
            auth != AuthState::WaitTdlibParameters) {
            break;
        }
        std::this_thread::sleep_for(100ms);
    }
    const AuthState auth = rt.client.authState();
    const BackendStatus st = rt.client.status();
    std::cout << "Telegram: auth=" << toString(auth) << " connection=" << toString(st.connection);
    if (!rt.client.lastError().empty()) std::cout << " error=\"" << rt.client.lastError() << "\"";
    std::cout << "\n";
    if (auth == AuthState::Ready) {
        const AccountInfo acc = rt.client.account();
        std::cout << "  account: \"" << acc.displayName << "\" (user " << acc.userId << ")\n";
    }
    return 0;
}

int cmdLs(const std::string& remote) {
    Runtime rt;
    std::string error;
    if (!loadKeyIfPresent(rt, &error)) {
        std::cout << "ERROR: " << error << " (nothing stored yet)" << std::endl;
        return 1;
    }
    if (!std::filesystem::exists(rt.paths.dbFile)) {
        std::cout << "ERROR: no metadata yet (nothing stored)" << std::endl;
        return 1;
    }
    if (!openStore(rt, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    std::vector<std::string> comps;
    if (!parseRemotePath(remote, comps, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    auto dir = resolvePath(rt.store, comps, &error);
    if (!dir) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    if (dir->type != NodeType::Directory) {
        std::cout << "ERROR: not a directory" << std::endl;
        return 1;
    }
    const auto kids = rt.store.children(dir->id);
    if (kids.empty()) {
        std::cout << "(empty)" << std::endl;
        return 0;
    }
    for (const auto& k : kids) {
        std::cout << std::format("{:<5} {:<10} {:>12}  {}{}", k.type == NodeType::Directory ? "dir" : "file",
                                 toString(k.sync), formatBytes(k.size), k.name,
                                 k.type == NodeType::Directory ? "/" : "")
                  << std::endl;
    }
    return 0;
}

int cmdStat(const std::string& remote) {
    Runtime rt;
    std::string error;
    if (!loadKeyIfPresent(rt, &error) || !openStore(rt, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    std::vector<std::string> comps;
    if (!parseRemotePath(remote, comps, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    auto node = resolvePath(rt.store, comps, &error);
    if (!node) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    std::cout << "name:       " << node->name << "\n"
              << "id:         " << node->id << "\n"
              << "type:       " << toString(node->type) << "\n"
              << "size:       " << node->size << " bytes\n"
              << "state:      " << toString(node->sync) << "\n"
              << "sha256:     " << (node->hash.empty() ? "(none)" : node->hash) << "\n"
              << "generation: " << node->generation << "\n";
    if (node->type == NodeType::File) {
        const auto segs = rt.store.segments(node->id);
        std::cout << "segments:   " << segs.size() << "\n";
        for (const auto& s : segs) {
            std::cout << "  [" << s.index << "] offset=" << s.fileOffset << " length=" << s.length
                      << " state=" << toString(s.state)
                      << (s.remoteFileId.empty() ? "" : " remote_file=" + s.remoteFileId) << "\n";
        }
    }
    return 0;
}

int cmdCheck() {
    Runtime rt;
    std::string error;
    std::error_code ec;
    if (!std::filesystem::exists(rt.paths.dbFile, ec)) {
        std::cout << "No metadata database yet (nothing stored)." << std::endl;
        return 0;
    }
    if (!openStore(rt, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    std::string report;
    const bool ok = rt.store.checkIntegrity(&report);
    std::cout << report << std::endl;
    std::cout << (ok ? "INTEGRITY OK" : "INTEGRITY FAILED") << std::endl;
    return ok ? 0 : 1;
}

int cmdMkdir(const std::string& remote) {
    Runtime rt;
    std::string error;
    if (!loadOrCreateKey(rt, &error) || !openStore(rt, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    std::vector<std::string> comps;
    if (!parseRemotePath(remote, comps, &error) || comps.empty()) {
        std::cout << "ERROR: " << (error.empty() ? "missing directory name" : error) << std::endl;
        return 1;
    }
    EngineConfig cfg;
    cfg.stagingDir = rt.paths.stagingDir;
    cfg.key = rt.key;
    StorageEngine engine(rt.store, rt.client);
    // Creating directories only touches metadata; no Telegram call is made.
    if (!engine.start(cfg, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    if (ensureDirectories(engine, rt.store, comps, &error) == 0) {
        engine.stop();
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    engine.stop();
    std::cout << "MKDIR OK: " << remote << std::endl;
    return 0;
}

int cmdPut(const std::string& localArg, const std::string& remoteArg) {
    const std::filesystem::path localPath(localArg);
    std::error_code ec;
    if (!std::filesystem::exists(localPath, ec) || !std::filesystem::is_regular_file(localPath, ec)) {
        std::cout << "ERROR: local file does not exist or is not a regular file: " << localArg
                  << std::endl;
        return 1;
    }
    const std::uint64_t localSize = std::filesystem::file_size(localPath, ec);
    if (ec) {
        std::cout << "ERROR: cannot read local file size: " << ec.message() << std::endl;
        return 1;
    }

    std::vector<std::string> comps;
    std::string error;
    if (!parseRemotePath(remoteArg, comps, &error) || comps.empty()) {
        std::cout << "ERROR: " << (error.empty() ? "missing remote path" : error) << std::endl;
        return 1;
    }
    const std::string leaf = comps.back();
    comps.pop_back();

    Runtime rt;
    int exitCode = 1;
    if (!bringUp(rt, /*allowCreateKey=*/true, &exitCode)) return exitCode;

    const std::int64_t parentId = ensureDirectories(*rt.engine, rt.store, comps, &error);
    if (parentId == 0) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    if (auto existing = rt.store.child(parentId, leaf)) {
        std::cout << "ERROR: remote path already exists (" << toString(existing->type)
                  << "); remove it first" << std::endl;
        return 1;
    }

    const std::int64_t id = rt.engine->createFile(parentId, leaf, &error);
    if (id == 0) {
        std::cout << "ERROR: cannot create remote file: " << error << std::endl;
        return 1;
    }

    std::ifstream in(localPath, std::ios::binary);
    if (!in) {
        std::cout << "ERROR: cannot open local file: " << localArg << std::endl;
        return 1;
    }
    std::vector<char> buffer(static_cast<std::size_t>(std::min<std::uint64_t>(kIoChunk, std::max<std::uint64_t>(localSize, 1))));
    std::uint64_t offset = 0;
    while (offset < localSize) {
        const std::size_t want =
            static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), localSize - offset));
        in.read(buffer.data(), static_cast<std::streamsize>(want));
        const std::size_t got = static_cast<std::size_t>(in.gcount());
        if (got == 0) break;
        if (!rt.engine->write(id, offset,
                              std::span<const std::byte>(reinterpret_cast<const std::byte*>(buffer.data()), got),
                              &error)) {
            std::cout << "PUT FAILED while staging at offset " << offset << ": " << error << std::endl;
            return 1;
        }
        offset += got;
    }
    if (offset != localSize) {
        std::cout << "PUT FAILED: local file changed or could not be read completely (" << offset
                  << " of " << localSize << " bytes)" << std::endl;
        return 1;
    }

    std::cout << "Staged " << formatBytes(localSize) << "; sealing and uploading to Telegram..." << std::endl;
    if (!rt.engine->seal(id, &error)) {
        std::cout << "PUT FAILED while sealing: " << error << std::endl;
        return 1;
    }
    const auto segs = rt.store.segments(id);
    if (!segs.empty()) {
        std::cout << "Uploading " << segs.size() << " encrypted segment(s) ("
                  << formatBytes(localSize) << " plaintext)..." << std::endl;
    }
    const bool synced = rt.engine->waitForSync(id, std::chrono::hours(24));
    const auto node = rt.store.node(id);
    if (!synced || !node || node->sync != SyncState::Synced) {
        std::cout << "PUT NOT CONFIRMED: state="
                  << (node ? std::string(toString(node->sync)) : std::string("missing"))
                  << ". The file is NOT reported stored. Local staging is kept; see 'nyxo_ctl stat'."
                  << std::endl;
        const std::string uploadError = rt.engine->stats().uploadError;
        if (!uploadError.empty()) std::cout << "  Telegram error: " << uploadError << std::endl;
        return 1;
    }
    std::size_t confirmed = 0;
    for (const auto& s : rt.store.segments(id)) {
        if (s.state == SegmentState::Confirmed) ++confirmed;
    }
    std::cout << "PUT OK: " << remoteArg << "\n"
              << "  bytes=" << node->size << " sha256=" << node->hash << "\n"
              << "  Telegram-confirmed encrypted segments: " << confirmed << std::endl;
    return 0;
}

int cmdGet(const std::string& remoteArg, const std::string& localArg) {
    std::vector<std::string> comps;
    std::string error;
    if (!parseRemotePath(remoteArg, comps, &error) || comps.empty()) {
        std::cout << "ERROR: " << (error.empty() ? "missing remote path" : error) << std::endl;
        return 1;
    }

    Runtime rt;
    int exitCode = 1;
    if (!bringUp(rt, /*allowCreateKey=*/false, &exitCode)) return exitCode;

    auto nodeOpt = resolvePath(rt.store, comps, &error);
    if (!nodeOpt) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    const Node node = *nodeOpt;
    if (node.type != NodeType::File) {
        std::cout << "ERROR: remote path is a directory" << std::endl;
        return 1;
    }

    const std::filesystem::path target(localArg);
    const std::filesystem::path temp(target.string() + ".nyxo-part");
    if (target.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cout << "ERROR: cannot create local file: " << temp.string() << std::endl;
        return 1;
    }

    Sha256 whole;
    constexpr std::size_t kReadChunk = 1024 * 1024;
    std::vector<std::byte> buffer(kReadChunk);
    std::uint64_t offset = 0;
    while (offset < node.size) {
        const std::size_t want =
            static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), node.size - offset));
        const ReadResult r = rt.engine->read(node.id, offset, std::span<std::byte>(buffer.data(), want));
        if (!r.ok) {
            std::cout << "GET FAILED at offset " << offset << ": " << r.error << std::endl;
            out.close();
            std::error_code ec;
            std::filesystem::remove(temp, ec);
            return 1;
        }
        if (r.bytesRead == 0) break;
        whole.update(std::span<const std::byte>(buffer.data(), r.bytesRead));
        out.write(reinterpret_cast<const char*>(buffer.data()),
                  static_cast<std::streamsize>(r.bytesRead));
        if (!out) {
            std::cout << "GET FAILED: cannot write local file" << std::endl;
            out.close();
            std::error_code ec;
            std::filesystem::remove(temp, ec);
            return 1;
        }
        offset += r.bytesRead;
    }
    out.close();
    if (offset != node.size) {
        std::cout << "GET FAILED: incomplete read (" << offset << " of " << node.size << " bytes)"
                  << std::endl;
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        return 1;
    }
    const std::string actualHash = whole.finishHex();
    if (!node.hash.empty() && actualHash != node.hash) {
        std::cout << "GET FAILED: whole-file SHA-256 mismatch (integrity failure)" << std::endl;
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        return 1;
    }
    std::error_code ec;
    std::filesystem::remove(target, ec);
    ec.clear();
    std::filesystem::rename(temp, target, ec);
    if (ec) {
        std::cout << "GET FAILED: cannot move into place: " << ec.message() << std::endl;
        std::filesystem::remove(temp, ec);
        return 1;
    }
    std::cout << "GET OK: " << localArg << "\n"
              << "  bytes=" << node.size << " sha256=" << actualHash << std::endl;
    return 0;
}

int cmdRm(const std::string& remoteArg) {
    std::vector<std::string> comps;
    std::string error;
    if (!parseRemotePath(remoteArg, comps, &error) || comps.empty()) {
        std::cout << "ERROR: " << (error.empty() ? "missing remote path" : error) << std::endl;
        return 1;
    }
    Runtime rt;
    int exitCode = 1;
    if (!bringUp(rt, /*allowCreateKey=*/false, &exitCode)) return exitCode;

    auto nodeOpt = resolvePath(rt.store, comps, &error);
    if (!nodeOpt) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    std::vector<std::string> warnings;
    if (!rt.engine->remove(nodeOpt->id, &warnings, &error)) {
        std::cout << "REMOVE FAILED: " << error << std::endl;
        return 1;
    }
    for (const auto& w : warnings) std::cout << "WARNING: " << w << std::endl;
    if (!warnings.empty()) {
        std::cout << "REMOVED locally: " << remoteArg
                  << " (with warnings above; remote cleanup is incomplete)" << std::endl;
    } else {
        std::cout << "REMOVED: " << remoteArg << std::endl;
    }
    return 0;
}

int cmdRecoveryCreate(const std::string& outArg) {
    Runtime rt;
    std::string error;
    if (!loadOrCreateKey(rt, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    const std::string pass = readSecret("New recovery passphrase (hidden, not stored): ");
    if (pass.empty()) {
        std::cout << "ERROR: empty passphrase" << std::endl;
        return 1;
    }
    const std::string again = readSecret("Repeat recovery passphrase: ");
    if (pass != again) {
        std::cout << "ERROR: passphrases do not match" << std::endl;
        return 1;
    }
    const std::filesystem::path outPath(outArg);
    if (outPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    if (!saveRecoveryFile(outPath, rt.key, pass, &error)) {
        std::cout << "ERROR: " << error << std::endl;
        return 1;
    }
    std::cout << "RECOVERY FILE CREATED: " << outPath.string() << "\n"
              << "  key fingerprint: " << keyFingerprint(rt.key) << "\n"
              << "  Keep this file and the passphrase somewhere safe and separate.\n"
              << "  Without either the key file (DPAPI) or both of these, encrypted data cannot be read."
              << std::endl;
    return 0;
}

int cmdRecoveryRestore(const std::string& inArg) {
    const std::filesystem::path inPath(inArg);
    std::error_code ec;
    if (!std::filesystem::exists(inPath, ec)) {
        std::cout << "ERROR: recovery file does not exist: " << inArg << std::endl;
        return 1;
    }
    const std::string pass = readSecret("Recovery passphrase (hidden): ");
    if (pass.empty()) {
        std::cout << "ERROR: empty passphrase" << std::endl;
        return 1;
    }
    MasterKey recovered;
    std::string error;
    if (!loadRecoveryFile(inPath, pass, recovered, &error)) {
        std::cout << "ERROR: cannot restore key (wrong passphrase or damaged file): " << error
                  << std::endl;
        return 1;
    }
    const Paths paths = makePaths();
    if (std::filesystem::exists(paths.keyFile, ec)) {
        MasterKey existing;
        if (loadKeyFile(paths.keyFile, existing, &error)) {
            const bool same = existing.bytes == recovered.bytes;
            existing.wipe();
            if (!same) {
                std::cout << "ERROR: a different master key already exists at " << paths.keyFile.string()
                          << ". Refusing to overwrite it. Move it away first if you really mean to replace it."
                          << std::endl;
                recovered.wipe();
                return 1;
            }
            std::cout << "RECOVERY OK: the existing key file matches the recovered key ("
                      << keyFingerprint(recovered) << ")" << std::endl;
            recovered.wipe();
            return 0;
        }
        std::cout << "ERROR: existing key file cannot be read (" << error
                  << "); move it away before restoring." << std::endl;
        recovered.wipe();
        return 1;
    }
    std::filesystem::create_directories(paths.keyFile.parent_path(), ec);
    if (!saveKeyFile(paths.keyFile, recovered, &error)) {
        std::cout << "ERROR: cannot write key file: " << error << std::endl;
        recovered.wipe();
        return 1;
    }
    std::cout << "RECOVERY OK: master key restored to " << paths.keyFile.string() << " ("
              << keyFingerprint(recovered) << ")" << std::endl;
    recovered.wipe();
    return 0;
}

// ---------------------------------------------------------------------------
// mount / drive
// ---------------------------------------------------------------------------
// Set by the console control handler so Ctrl+C unmounts cleanly instead of
// kill-detaching the volume.
std::atomic<bool> g_mountStop{false};

BOOL WINAPI mountCtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_mountStop = true;
        return TRUE;
    }
    return FALSE;
}
// ---------------------------------------------------------------------------
//
// Mounts a real WinFsp volume and blocks until the caller asks to unmount with
// Ctrl+C. The drive is served by this process: files copied onto it are staged,
// encrypted and uploaded by the same engine `put` uses, so an Explorer copy and
// a `ctl put` produce identical remote state.
int cmdMount(const std::string& letterArg) {
    std::string letter = letterArg.empty() ? "N:" : letterArg;
    if (letter.size() != 2 || letter[1] != ':') {
        std::cout << "ERROR: drive letter must look like N:" << std::endl;
        return 2;
    }
    letter[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(letter[0])));

    if (!filesystem::winfspAvailable()) {
        std::cout << "ERROR: the WinFsp filesystem driver is not installed. Install WinFsp, "
                     "then try again."
                  << std::endl;
        return 1;
    }

    Runtime rt;
    int exitCode = 0;
    if (!bringUp(rt, /*allowCreateKey=*/false, &exitCode)) return exitCode ? exitCode : 1;

    filesystem::WinFspVolumeConfig config;
    config.driveLetter = letter;
    config.capacityBytes = kMaxVirtualCapacity;

    filesystem::WinFspFileSystem volume(rt.store, *rt.engine, std::move(config));
    std::string error;
    if (!volume.mount(&error)) {
        std::cout << "MOUNT ERROR: " << error << std::endl;
        return 1;
    }

    const auto space = volume.space();
    std::cout << "MOUNTED: " << letter << " (NYXO STORAGE)\n"
              << "  reported capacity: " << formatBytes(space.totalBytes) << "\n"
              << "  free space:        " << formatBytes(space.freeBytes) << "\n"
              << "  data root:         " << rt.paths.root.string() << "\n"
              << "Press Ctrl+C to unmount." << std::endl;

    // Serve the volume until interrupted. Without this wait the process would
    // exit and Windows would drop the drive immediately.
    g_mountStop = false;
    SetConsoleCtrlHandler(mountCtrlHandler, TRUE);
    while (!g_mountStop && volume.mounted()) {
        std::this_thread::sleep_for(200ms);
    }
    SetConsoleCtrlHandler(mountCtrlHandler, FALSE);

    volume.unmount();
    std::cout << "UNMOUNTED: " << letter << std::endl;
    return 0;
}

// ---------------------------------------------------------------------------
// autostart - mount the drive at sign-in
//
// Shares nyxo::app's registration so the CLI and the GUI write the same per-user
// HKCU Run entry. No elevation is involved.
// ---------------------------------------------------------------------------
int cmdAutoStart(const std::vector<std::string>& args) {
    const std::filesystem::path settingsPath =
        nyxo::envVar("NYXO_DATA_DIR").empty()
            ? std::filesystem::path(nyxo::envVar("LOCALAPPDATA")) / "NYXO" / "settings.ini"
            : std::filesystem::path(nyxo::envVar("NYXO_DATA_DIR")) / "settings.ini";
    nyxo::app::SettingsStore store(settingsPath);
    nyxo::app::UserSettings settings = store.load();

    const std::string action = args.size() > 1 ? args[1] : "status";
    if (action == "status") {
        const std::string command = nyxo::app::autoStartCommand();
        std::cout << "settings file:   " << settingsPath.string() << std::endl;
        std::cout << "auto mount:      " << (settings.autoMount ? "on" : "off") << std::endl;
        std::cout << "sign-in entry:   " << (command.empty() ? "not registered" : "registered")
                  << std::endl;
        if (!command.empty()) std::cout << "entry command:   " << command << std::endl;
        std::cout << "drive letter:    " << settings.driveLetter << std::endl;
        return 0;
    }

    const bool enable = (action == "on" || action == "enable");
    const bool disable = (action == "off" || action == "disable");
    if (!enable && !disable) {
        std::cout << "usage: " << g_prog << " autostart [status|on|off] [drive-letter]"
                  << std::endl;
        return 2;
    }

    std::string error;
    if (enable) {
        if (args.size() > 2 && args[2].size() >= 2) settings.driveLetter = args[2].substr(0, 2);
        if (!nyxo::app::enableAutoStart(&error)) {
            std::cerr << "FAILED: " << error << std::endl;
            return 1;
        }
        settings.autoMount = true;
    } else {
        if (!nyxo::app::disableAutoStart(&error)) {
            std::cerr << "FAILED: " << error << std::endl;
            return 1;
        }
        settings.autoMount = false;
    }
    if (!store.save(settings, &error)) {
        std::cerr << "FAILED: " << error << std::endl;
        return 1;
    }

    std::cout << (enable ? "ENABLED: the drive mounts automatically at sign-in"
                         : "DISABLED: the drive no longer mounts at sign-in")
              << std::endl;
    if (enable) {
        std::cout << "  drive: " << settings.driveLetter << std::endl;
        std::cout << "  entry: " << nyxo::app::autoStartCommand() << std::endl;
    }
    return 0;
}

// Prints the capacity this build would report, without mounting anything.
int cmdDriveInfo() {
    const bool haveDriver = filesystem::winfspAvailable();
    std::cout << "Drive letter:        N:\n"
              << "WinFsp driver:      " << (haveDriver ? "installed" : "not installed") << "\n"
              << "Configured quota:   " << formatBytes(kMaxVirtualCapacity) << "\n"
              << "Mount command:      " << g_prog << " mount [N:]" << std::endl;
    return haveDriver ? 0 : 1;
}

void wipeSecret(std::string& secret) {
    if (!secret.empty()) SecureZeroMemory(secret.data(), secret.size());
    secret.clear();
}

int cmdVaultSave() {
    Runtime rt;
    std::string error;
    int exitCode = 0;
    if (!bringUp(rt, true, &exitCode)) return exitCode ? exitCode : 1;
    std::string pass = readSecret("New vault passphrase (hidden, at least 8 characters): ");
    if (pass.size() < 8) {
        wipeSecret(pass);
        std::cout << "ERROR: the vault passphrase must have at least 8 characters" << std::endl;
        return 2;
    }
    std::string confirm = readSecret("Repeat vault passphrase (hidden): ");
    if (pass != confirm) {
        wipeSecret(pass);
        wipeSecret(confirm);
        std::cout << "ERROR: the passphrases do not match" << std::endl;
        return 2;
    }
    wipeSecret(confirm);
    const auto result = vault::backupToTelegram(rt.client, rt.store, rt.key, rt.accountId, pass,
                                                rt.root / "vault-tmp");
    wipeSecret(pass);
    if (!result.ok) {
        std::cout << "ERROR: " << (result.error.empty() ? "vault backup failed" : result.error)
                  << std::endl;
        return 1;
    }
    std::cout << "Vault backup saved to Telegram Saved Messages\n"
              << "  items: " << result.nodes << "\n"
              << "  message: chat " << result.chatId << ", message " << result.messageId << "\n"
              << "  older snapshots removed: " << result.deletedOld << "\n";
    for (const auto& warning : result.warnings) std::cout << "  warning: " << warning << "\n";
    return 0;
}

int cmdVaultRestore() {
    Runtime rt;
    std::string error;
    int exitCode = 0;
    if (!bringUp(rt, true, &exitCode)) return exitCode ? exitCode : 1;
    std::string pass = readSecret("Vault passphrase (hidden): ");
    if (pass.empty()) {
        std::cout << "ERROR: no passphrase entered" << std::endl;
        return 2;
    }
    auto opened = vault::openLatestVault(rt.client, rt.accountId, pass);
    wipeSecret(pass);
    if (!opened.found) {
        std::cout << "ERROR: "
                  << (opened.error.empty()
                          ? "no vault backup was found in Saved Messages for this account"
                          : opened.error)
                  << std::endl;
        return 1;
    }
    if (!opened.ok) {
        std::cout << "ERROR: " << (opened.error.empty() ? "could not open the vault backup"
                                                        : opened.error)
                  << std::endl;
        return 1;
    }
    const bool keyDiffers = opened.key.bytes != rt.key.bytes;
    if (keyDiffers && rt.store.allNodes().size() > 1) {
        opened.key.wipe();
        wipeSecret(opened.snapshotJson);
        std::cout << "ERROR: this device already has local files for this account encrypted with "
                     "a different key; restore on a fresh install instead"
                  << std::endl;
        return 1;
    }
    if (keyDiffers) {
        std::string saveError;
        if (!saveKeyFile(rt.paths.keyFile, opened.key, &saveError)) {
            opened.key.wipe();
            wipeSecret(opened.snapshotJson);
            std::cout << "ERROR: could not save the restored master key: " << saveError
                      << std::endl;
            return 1;
        }
        if (rt.engine) {
            rt.engine->stop();
            rt.engine.reset();
        }
        rt.key.wipe();
        rt.key = opened.key;
        EngineConfig cfg;
        cfg.stagingDir = rt.paths.stagingDir;
        cfg.key = rt.key;
        rt.engine = std::make_unique<StorageEngine>(rt.store, rt.client);
        if (!rt.engine->start(cfg, &error)) {
            std::cout << "ENGINE ERROR after key adoption: " << error << std::endl;
            rt.engine.reset();
        }
    }
    opened.key.wipe();
    std::size_t restored = 0;
    bool hadLocalNodes = false;
    std::vector<std::string> warnings;
    const bool ok = vault::restoreSnapshotJson(rt.store, opened.snapshotJson, rt.accountId,
                                               &restored, &hadLocalNodes, &warnings, &error);
    wipeSecret(opened.snapshotJson);
    if (!ok) {
        std::cout << "ERROR: " << (error.empty() ? "vault restore failed" : error) << std::endl;
        return 1;
    }
    std::cout << "Vault restored from Telegram\n"
              << "  items restored: " << restored << "\n";
    for (const auto& warning : warnings) std::cout << "  warning: " << warning << "\n";
    return 0;
}

}  // namespace

// Single-binary integration: nyxo.exe dispatches here (see src/app/main.cpp).
// The standalone console entry point is built only when requested.
namespace nyxo::app {
int runCtl(int argc, char** argv);
}

#ifndef NYXO_MONOLITH
int main(int argc, char** argv) { return nyxo::app::runCtl(argc, argv); }
#endif

namespace nyxo::app {

int runCtl(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
#ifdef NYXO_CTL_PROG_NAME
    g_prog = NYXO_CTL_PROG_NAME;
#endif
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    if (args.empty()) {
        printUsage();
        return 2;
    }
    const std::string& cmd = args[0];
    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        printUsage();
        return 0;
    }
    if (cmd == "--version" || cmd == "-v") {
        std::cout << kProductName << " " << versionString() << std::endl;
        return 0;
    }
    if (cmd == "status") return cmdStatus();
    if (cmd == "vault-save") return cmdVaultSave();
    if (cmd == "vault-restore") return cmdVaultRestore();
    if (cmd == "ls") return cmdLs(args.size() > 1 ? args[1] : "");
    if (cmd == "check") return cmdCheck();
    if (cmd == "mount") return cmdMount(args.size() > 1 ? args[1] : "");
    if (cmd == "drive" || cmd == "driveinfo") return cmdDriveInfo();
    if (cmd == "autostart") return cmdAutoStart(args);
    if (cmd == "mkdir") {
        if (args.size() != 2) {
            std::cout << "usage: " << g_prog << " mkdir <remote-dir>" << std::endl;
            return 2;
        }
        return cmdMkdir(args[1]);
    }
    if (cmd == "stat") {
        if (args.size() != 2) {
            std::cout << "usage: " << g_prog << " stat <remote-path>" << std::endl;
            return 2;
        }
        return cmdStat(args[1]);
    }
    if (cmd == "put") {
        if (args.size() != 3) {
            std::cout << "usage: " << g_prog << " put <local-file> <remote-path>" << std::endl;
            return 2;
        }
        return cmdPut(args[1], args[2]);
    }
    if (cmd == "get") {
        if (args.size() != 3) {
            std::cout << "usage: " << g_prog << " get <remote-path> <local-file>" << std::endl;
            return 2;
        }
        return cmdGet(args[1], args[2]);
    }
    if (cmd == "rm") {
        if (args.size() != 2) {
            std::cout << "usage: " << g_prog << " rm <remote-path>" << std::endl;
            return 2;
        }
        return cmdRm(args[1]);
    }
    if (cmd == "recovery-create") {
        if (args.size() != 2) {
            std::cout << "usage: " << g_prog << " recovery-create <output-file>" << std::endl;
            return 2;
        }
        return cmdRecoveryCreate(args[1]);
    }
    if (cmd == "recovery-restore") {
        if (args.size() != 2) {
            std::cout << "usage: " << g_prog << " recovery-restore <input-file>" << std::endl;
            return 2;
        }
        return cmdRecoveryRestore(args[1]);
    }
    std::cout << "unknown command: " << cmd << "\n\n";
    printUsage();
    return 2;
}

}  // namespace nyxo::app
