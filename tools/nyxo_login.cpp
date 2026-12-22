// nyxo_login: real Telegram authorization + verified round-trip against TDLib.
//
//   nyxo_login            interactive login (phone -> code from Telegram app ->
//                         password if enabled), then upload/download/verify a
//                         test file and clean up after itself.
//   nyxo_login --probe    non-interactive: start TDLib, report connection and
//                         authorization state, exit. Never submits a phone
//                         number, so it cannot trigger a login code.
//
// Credentials come from NYXO_TG_API_ID / NYXO_TG_API_HASH (never hardcoded).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <conio.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <iostream>
#include <random>
#include <string>
#include <thread>

#include "nyxo/env.h"
#include "nyxo/security/hash.h"
#include "nyxo/security/keystore.h"
#include "nyxo/telegram/tdlib_client.h"

using namespace nyxo::telegram;
using namespace std::chrono_literals;

namespace {

std::string readLine(const char* prompt) {
    std::cout << prompt << std::flush;
    std::string line;
    std::getline(std::cin, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
    return line;
}

std::string readSecret(const char* prompt) {
    std::cout << prompt << std::flush;
    std::string out;
    for (;;) {
        const int c = _getch();
        if (c == '\r' || c == '\n') break;
        if (c == 3) { std::cout << "\n"; std::exit(130); }
        if (c == '\b') {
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

std::string stateName(AuthState s) { return std::string(toString(s)); }
std::string connName(ConnectionState s) { return std::string(toString(s)); }

int probe(TdlibClient& client) {
    std::cout << "Probing Telegram (no phone number submitted)..." << std::endl;
    AuthState lastAuth = client.authState();
    ConnectionState lastConn = client.status().connection;
    const auto deadline = std::chrono::steady_clock::now() + 90s;
    bool sawNetwork = false;
    while (std::chrono::steady_clock::now() < deadline) {
        const AuthState auth = client.authState();
        const ConnectionState conn = client.status().connection;
        if (auth != lastAuth || conn != lastConn) {
            std::cout << "  [state] auth=" << stateName(auth) << " connection=" << connName(conn)
                      << " error=\"" << client.lastError() << "\"" << std::endl;
            lastAuth = auth;
            lastConn = conn;
        }
        if (conn == ConnectionState::Ready) sawNetwork = true;
        if (auth == AuthState::Ready) {
            // Already signed in -- the normal case once the drive has been used
            // once. This used to fall through to the 90-second timeout and
            // print "PROBE TIMEOUT", which reads like a failure when the
            // session is in fact fully authorized.
            const AccountInfo acc = client.account();
            std::cout << "PROBE OK: already authorized as \"" << acc.displayName << "\" (user "
                      << acc.userId << ")." << std::endl;
            return 0;
        }
        if (auth == AuthState::WaitPhoneNumber && sawNetwork) {
            std::cout << "PROBE OK: TDLib reached Telegram with the configured credentials and is "
                         "waiting for the owner's phone number."
                      << std::endl;
            return 0;
        }
        if (auth == AuthState::WaitTdlibParameters && !client.lastError().empty()) {
            std::cout << "PROBE FAILED: " << client.lastError() << std::endl;
            return 2;
        }
        std::this_thread::sleep_for(100ms);
    }
    std::cout << "PROBE TIMEOUT: auth=" << stateName(client.authState())
              << " connection=" << connName(client.status().connection)
              << " error=\"" << client.lastError() << "\"" << std::endl;
    return 3;
}

int roundTrip(TdlibClient& client) {
    std::cout << "Running verified upload -> download -> read -> delete round-trip..." << std::endl;

    const auto root = std::filesystem::path(TdlibClient::defaultDataRoot());
    const auto staging = root / "login-selftest.bin";
    std::filesystem::create_directories(root);

    // Deterministic pseudo-random 2 MiB payload (not compressible / not empty).
    constexpr std::size_t kSize = 2 * 1024 * 1024;
    std::string payload(kSize, '\0');
    std::mt19937 rng(0x4e59584f);
    for (std::size_t i = 0; i < kSize; i += 4) {
        const std::uint32_t v = rng();
        std::memcpy(payload.data() + i, &v, 4);
    }
    {
        FILE* f = nullptr;
        if (fopen_s(&f, staging.string().c_str(), "wb") != 0 || f == nullptr) {
            std::cout << "cannot create staging file" << std::endl;
            return 4;
        }
        fwrite(payload.data(), 1, payload.size(), f);
        fclose(f);
    }
    const std::string expectedHash = nyxo::security::sha256Hex(payload);
    std::cout << "  local sha256=" << expectedHash << " size=" << kSize << std::endl;

    const auto up = client.uploadFile(staging.string(), 16, [](const TransferProgress& p) {
        std::cout << "  upload " << p.transferred << "/" << p.total << std::endl;
    });
    if (!up.ok()) {
        std::cout << "UPLOAD FAILED: " << toString(up.error) << ": " << up.message << std::endl;
        return 5;
    }
    std::cout << "  uploaded: file_id=" << up.file.id << " message_id=" << up.messageId
              << " remote_size=" << up.file.size << std::endl;

    const auto down = client.downloadRange(up.file.id, 0, static_cast<std::int64_t>(kSize), 16,
                                           [](const TransferProgress& p) {
                                               std::cout << "  download " << p.transferred << "/"
                                                         << p.total << std::endl;
                                           });
    if (!down.ok()) {
        std::cout << "DOWNLOAD FAILED: " << toString(down.error) << ": " << down.message << std::endl;
        return 6;
    }

    // Read back in varied pieces from TDLib's local cache (exercises readFile).
    std::string assembled;
    assembled.reserve(kSize);
    std::int64_t offset = 0;
    const std::int64_t chunkSizes[] = {4096, 65536, 100000, 1048576};
    int i = 0;
    while (offset < static_cast<std::int64_t>(kSize)) {
        const std::int64_t want = std::min<std::int64_t>(chunkSizes[i++ % 4],
                                                         static_cast<std::int64_t>(kSize) - offset);
        std::string part;
        std::string err;
        if (!client.readFile(up.file.id, offset, want, part, &err)) {
            std::cout << "READ FAILED: " << err << std::endl;
            return 7;
        }
        assembled.append(part);
        offset += static_cast<std::int64_t>(part.size());
        if (part.empty()) break;
    }
    const std::string actualHash = nyxo::security::sha256Hex(assembled);
    std::cout << "  read back " << assembled.size() << " bytes, sha256=" << actualHash << std::endl;
    if (assembled.size() != kSize || actualHash != expectedHash) {
        std::cout << "INTEGRITY FAILURE: round-trip content mismatch" << std::endl;
        return 8;
    }

    std::string delErr;
    if (!client.deleteRemote(up.chatId, up.messageId, &delErr)) {
        std::cout << "  warning: cleanup delete failed: " << delErr << std::endl;
    } else {
        std::cout << "  remote test message deleted" << std::endl;
    }
    std::error_code ec;
    std::filesystem::remove(staging, ec);
    std::cout << "ROUNDTRIP OK" << std::endl;
    return 0;
}

}  // namespace

// Single-binary integration: nyxo.exe dispatches here (see src/app/main.cpp).
// The standalone console entry point is built only when requested.
namespace nyxo::app {
int runLogin(int argc, char** argv);
}

#ifndef NYXO_MONOLITH
int main(int argc, char** argv) { return nyxo::app::runLogin(argc, argv); }
#endif

namespace nyxo::app {

int runLogin(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    bool probeOnly = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--probe") probeOnly = true;
    }

    BackendConfig config;
    config.credentials.apiId = nyxo::envVar("NYXO_TG_API_ID");
    config.credentials.apiHash = nyxo::envVar("NYXO_TG_API_HASH");
    if (!config.credentials.valid()) {
        std::cout << "NYXO_TG_API_ID / NYXO_TG_API_HASH are not set. "
                     "Run from a shell that sourced scripts\\telegram.local.bat."
                  << std::endl;
        return 2;
    }

    const auto root = std::filesystem::path(TdlibClient::defaultDataRoot());
    std::filesystem::create_directories(root / "tdlib");

    // Master key (DPAPI-protected, current Windows user). It encrypts file
    // blocks in the storage engine and, through a derived passphrase, TDLib's
    // session database. Losing it loses access to encrypted data.
    const auto keyPath = root / "keys" / "master.key";
    nyxo::security::MasterKey masterKey;
    bool keyCreated = false;
    std::string keyError;
    std::filesystem::create_directories(keyPath.parent_path());
    if (!nyxo::security::loadOrCreateMasterKey(keyPath, masterKey, &keyCreated, &keyError)) {
        std::cout << "KEY ERROR: " << keyError << std::endl;
        return 1;
    }
    config.databaseEncryptionKey = nyxo::security::deriveTdlibDatabaseKey(masterKey);
    const bool keyWasCreated = keyCreated;
    masterKey.wipe();
    std::cout << "Master key: " << (keyWasCreated ? "created" : "loaded") << " (" << keyPath.string()
              << ", DPAPI current-user protected)" << std::endl;

    config.databaseDirectory = (root / "tdlib" / "db").string();
    config.filesDirectory = (root / "tdlib" / "files").string();
    config.logFile = (root / "tdlib" / "tdlib.log").string();
    config.logVerbosity = 1;
    std::filesystem::create_directories(config.databaseDirectory);
    std::filesystem::create_directories(config.filesDirectory);

    std::cout << "NYXO login tool. Data root: " << root.string() << std::endl;

    TdlibClient client;
    std::string error;
    if (!client.start(config, &error)) {
        std::cout << "START FAILED: " << error << std::endl;
        return 1;
    }

    // Give TDLib a moment to emit the first authorization state.
    std::this_thread::sleep_for(500ms);
    if (probeOnly) {
        const int rc = probe(client);
        client.stop();
        return rc;
    }

    std::cout << "Initial state: auth=" << stateName(client.authState())
              << " connection=" << connName(client.status().connection) << std::endl;

    const auto overallDeadline = std::chrono::steady_clock::now() + 15min;
    bool triggeredPhone = false;
    while (std::chrono::steady_clock::now() < overallDeadline) {
        const AuthState auth = client.authState();
        switch (auth) {
            case AuthState::WaitPhoneNumber: {
                if (triggeredPhone) {
                    std::this_thread::sleep_for(200ms);
                    break;
                }
                const std::string phone = readLine("Phone number in international format (+...): ");
                if (phone.empty()) break;
                if (client.submitPhoneNumber(phone)) {
                    triggeredPhone = true;
                    std::cout << "  phone submitted; Telegram is sending the login code to your "
                                 "Telegram app..."
                              << std::endl;
                } else {
                    std::cout << "  rejected: " << client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::WaitCode: {
                const std::string code = readLine("Login code from your Telegram app: ");
                if (code.empty()) break;
                if (client.submitCode(code)) {
                    std::cout << "  code accepted; waiting..." << std::endl;
                } else {
                    std::cout << "  rejected: " << client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::WaitRegistration: {
                // A phone number that has never used Telegram. Without this
                // case the loop fell through to `default` and spun for the
                // full 15-minute deadline with no prompt at all.
                std::cout << "  This number has no Telegram account." << std::endl;
                const std::string first = readLine("First name: ");
                if (first.empty()) break;
                const std::string last = readLine("Last name (optional): ");
                if (client.registerUser(first, last)) {
                    std::cout << "  account created; waiting for Telegram..." << std::endl;
                } else {
                    std::cout << "  rejected: " << client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::WaitEmailAddress: {
                const std::string email = readLine("Recovery email: ");
                if (email.empty()) break;
                if (client.submitEmail(email)) {
                    std::cout << "  email submitted; waiting..." << std::endl;
                } else {
                    std::cout << "  rejected: " << client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::WaitEmailCode: {
                const std::string code = readLine("Code Telegram emailed you: ");
                if (code.empty()) break;
                if (client.submitEmailCode(code)) {
                    std::cout << "  email code accepted; waiting..." << std::endl;
                } else {
                    std::cout << "  rejected: " << client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::WaitOtherDeviceConfirmation: {
                std::cout << "  Confirm this sign-in in your Telegram app on another device."
                          << std::endl;
                std::this_thread::sleep_for(1s);
                break;
            }
            case AuthState::WaitPassword: {
                const std::string pw = readSecret("Two-step verification password (hidden): ");
                if (pw.empty()) break;
                if (client.submitPassword(pw)) {
                    std::cout << "  password accepted; waiting..." << std::endl;
                } else {
                    std::cout << "  rejected: " << client.lastError() << std::endl;
                }
                break;
            }
            case AuthState::Ready: {
                // Wait until the account info request has completed.
                AccountInfo acc;
                for (int i = 0; i < 100; ++i) {
                    acc = client.account();
                    if (acc.userId != 0) break;
                    std::this_thread::sleep_for(100ms);
                }
                std::cout << "LOGIN OK: authorized as \"" << acc.displayName << "\" (user "
                          << acc.userId << ", @" << acc.username << ")" << std::endl;
                const int rc = roundTrip(client);
                client.stop();
                return rc;
            }
            case AuthState::Error: {
                std::cout << "AUTH ERROR: " << client.lastError() << std::endl;
                client.stop();
                return 9;
            }
            case AuthState::Closing:
            case AuthState::Closed: {
                std::cout << "TDLib closed the session." << std::endl;
                client.stop();
                return 10;
            }
            default:
                break;
        }
        std::this_thread::sleep_for(150ms);
    }
    std::cout << "LOGIN TIMEOUT at auth=" << stateName(client.authState())
              << " connection=" << connName(client.status().connection) << std::endl;
    client.stop();
    return 12;
}

}  // namespace nyxo::app
