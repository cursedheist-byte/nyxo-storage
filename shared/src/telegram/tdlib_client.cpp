#include "nyxo/telegram/tdlib_client.h"

#include <nlohmann/json.hpp>

#include "nyxo/platform/platform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace nyxo::telegram {

using json = nlohmann::json;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// tdjson dynamic binding
//
// TDLib ships as a bare shared library with no import library on either
// platform: Windows loads tdjson.dll, Android loads the libtdjson.so bundled in
// the APK. Both go through the portable loader in nyxo/platform/platform.h, so
// the client itself is identical on the two systems.
// ---------------------------------------------------------------------------
namespace {

struct TdjsonApi {
    platform::LibraryHandle module = nullptr;
    void* (*create)() = nullptr;
    void (*send)(void*, const char*) = nullptr;
    const char* (*receive)(void*, double) = nullptr;
    void (*destroy)(void*) = nullptr;
    const char* (*execute)(void*, const char*) = nullptr;

    // The Windows build ships tdjson.dll next to nyxo.exe; the Android build
    // packages libtdjson.so in the APK's native library directory.
    static constexpr const char* kLibraryName =
#if defined(__ANDROID__)
        "libtdjson.so";
#else
        "tdjson.dll";
#endif

    bool load(std::string* error) {
        if (module != nullptr) return true;
        module = platform::openLibrary(kLibraryName, error);
        if (module == nullptr) return false;
        create = reinterpret_cast<decltype(create)>(
            platform::librarySymbol(module, "td_json_client_create"));
        send = reinterpret_cast<decltype(send)>(
            platform::librarySymbol(module, "td_json_client_send"));
        receive = reinterpret_cast<decltype(receive)>(
            platform::librarySymbol(module, "td_json_client_receive"));
        destroy = reinterpret_cast<decltype(destroy)>(
            platform::librarySymbol(module, "td_json_client_destroy"));
        execute = reinterpret_cast<decltype(execute)>(
            platform::librarySymbol(module, "td_json_client_execute"));
        if (!create || !send || !receive || !destroy || !execute) {
            if (error) {
                *error = std::string(kLibraryName) +
                         " does not export the expected td_json_client_* symbols";
            }
            return false;
        }
        return true;
    }
};

// Standard base64 (TDLib sends filePart data and expects bytes fields this way).
bool base64Decode(std::string_view in, std::string& out) {
    static const std::array<std::int8_t, 256> kTable = [] {
        std::array<std::int8_t, 256> t{};
        t.fill(-1);
        const char* alphabet =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) t[static_cast<unsigned char>(alphabet[i])] = static_cast<std::int8_t>(i);
        return t;
    }();

    out.clear();
    out.reserve(in.size() / 4 * 3);
    unsigned buffer = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\r' || c == '\n') continue;
        const std::int8_t v = kTable[static_cast<unsigned char>(c)];
        if (v < 0) return false;
        buffer = (buffer << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xff));
        }
    }
    return true;
}

BackendError classifyError(const json& ev) {
    const int code = ev.value("code", 0);
    if (code == 429) return BackendError::RateLimited;
    if (code == 401) return BackendError::Unauthorized;
    if (code == 404) return BackendError::NotFound;
    if (code == 408) return BackendError::Timeout;
    if (code >= 400 && code < 500) return BackendError::Remote;
    if (code >= 500) return BackendError::Remote;
    return BackendError::Unknown;
}

std::string errorText(const json& ev) {
    std::string text = ev.value("message", "unknown TDLib error");
    if (ev.contains("parameters") && ev["parameters"].is_object()) {
        const auto& p = ev["parameters"];
        if (p.contains("retry_after")) {
            text += std::format(" (retry after {} s)", p["retry_after"].get<std::int64_t>());
        }
    }
    return text;
}

// Telegram states its required wait in error.parameters.retry_after (seconds).
// Returning it lets the caller wait exactly that long instead of guessing.
std::int64_t retryAfterSeconds(const json& ev) {
    if (!ev.contains("parameters") || !ev["parameters"].is_object()) return 0;
    const auto& p = ev["parameters"];
    if (!p.contains("retry_after")) return 0;
    try {
        return std::max<std::int64_t>(0, p["retry_after"].get<std::int64_t>());
    } catch (...) {
        return 0;
    }
}

AuthState mapAuthState(std::string_view type) {
    if (type == "authorizationStateWaitTdlibParameters") return AuthState::WaitTdlibParameters;
    if (type == "authorizationStateWaitPhoneNumber") return AuthState::WaitPhoneNumber;
    if (type == "authorizationStateWaitCode") return AuthState::WaitCode;
    if (type == "authorizationStateWaitPassword") return AuthState::WaitPassword;
    if (type == "authorizationStateWaitRegistration") return AuthState::WaitRegistration;
    if (type == "authorizationStateWaitOtherDeviceConfirmation") return AuthState::WaitOtherDeviceConfirmation;
    if (type == "authorizationStateWaitEmailAddress") return AuthState::WaitEmailAddress;
    if (type == "authorizationStateWaitEmailCode") return AuthState::WaitEmailCode;
    if (type == "authorizationStateReady") return AuthState::Ready;
    if (type == "authorizationStateLoggingOut") return AuthState::Closing;
    if (type == "authorizationStateClosing") return AuthState::Closing;
    if (type == "authorizationStateClosed") return AuthState::Closed;
    return AuthState::Error;
}

ConnectionState mapConnection(std::string_view type) {
    if (type == "connectionStateReady") return ConnectionState::Ready;
    if (type == "connectionStateUpdating") return ConnectionState::Updating;
    if (type == "connectionStateWaitingForNetwork") return ConnectionState::WaitingForNetwork;
    return ConnectionState::Connecting;  // Connecting, ConnectingToProxy
}

RemoteFile parseFile(const json& f) {
    RemoteFile rf;
    if (!f.is_object()) return rf;
    rf.id = std::to_string(f.value("id", std::int64_t{0}));
    rf.size = f.value("size", std::int64_t{0});
    if (f.contains("remote") && f["remote"].is_object()) {
        const auto& r = f["remote"];
        rf.remoteId = r.value("id", "");
        rf.uploaded = r.value("uploaded_size", std::int64_t{0});
    }
    if (f.contains("local") && f["local"].is_object()) {
        const auto& l = f["local"];
        rf.downloadedPrefix = l.value("downloaded_prefix_size", std::int64_t{0});
        rf.downloadComplete = l.value("is_downloading_completed", false);
    }
    return rf;
}

}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct TdlibClient::Impl {
    struct Pending {
        std::promise<std::string> promise;
    };
    struct SendOutcome {
        bool succeeded = false;
        std::string error;
        std::int64_t messageId = 0;  // final id reported by Telegram
        std::int64_t retryAfterSeconds = 0;
    };

    TdjsonApi api;
    void* client = nullptr;
    BackendConfig config;

    std::atomic<bool> running{false};
    std::thread receiver;
    std::atomic<std::uint64_t> extraCounter{1};

    mutable std::mutex mu;
    std::condition_variable cv;
    std::condition_variable waitCv;

    AuthState authState = AuthState::Uninitialized;
    ConnectionState connection = ConnectionState::Disconnected;
    AccountInfo account;
    std::string lastError;
    std::string qrLink;
    json lastAuthStateObject;  // e.g. code_info / password_hint for the UI

    std::map<std::string, std::shared_ptr<Pending>> pending;
    std::map<std::int64_t, RemoteFile> files;
    std::map<std::int64_t, SendOutcome> sends;
    // Durable remote ids already swapped for a session-local file id. Every
    // resolved block would otherwise repeat the getRemoteFile round trip.
    std::map<std::string, std::int64_t> resolved;
    // Saved Messages chat id, resolved once per authorized account. Without it
    // every upload called createPrivateChat(force=true) first.
    std::int64_t savedChatId = 0;
    std::int64_t savedChatUserId = 0;
    // Bumped by notifyWaiters() under mu; lets waitUntil() sleep until a real
    // event or its deadline instead of waking ten times a second.
    std::uint64_t waitGeneration = 0;

    // TDLib can report a flood wait as an unsolicited "error" update while an
    // upload or download is still in flight (the request was accepted, then the
    // server answered 429). Without this, the upload wait loop below would sit
    // until its 24 h deadline and the download loop until 30 min. Bumped on
    // every such error so long-running waits can return immediately with the
    // required interval and let the engine decide.
    std::uint64_t rateLimitGeneration = 0;
    std::int64_t rateLimitSeconds = 0;
    std::string rateLimitMessage;

    // Caller holds mu.
    bool rateLimitedSince(std::uint64_t generation, std::int64_t* seconds,
                          std::string* message) const {
        if (rateLimitGeneration == generation) return false;
        if (seconds) *seconds = rateLimitSeconds;
        if (message) *message = rateLimitMessage;
        return true;
    }

    // Caller holds mu. Keeps a long-lived session from accumulating every file
    // and send result TDLib ever reports; current transfers carry the highest
    // ids and are evicted last.
    template <typename Map>
    static void capMapLocked(Map& map) {
        constexpr std::size_t kLimit = 1024;
        while (map.size() > kLimit) map.erase(map.begin());
    }

    // Caller holds mu.
    void rememberResolvedLocked(const std::string& ref, std::int64_t local) {
        if (resolved.size() >= 1024) {
            auto it = resolved.begin();
            for (int i = 0; i < 256 && it != resolved.end(); ++i) it = resolved.erase(it);
        }
        resolved[ref] = local;
    }

    // ---- receiver thread -------------------------------------------------
    void receiverLoop() {
        while (running.load(std::memory_order_relaxed)) {
            const char* raw = api.receive(client, 0.1);
            if (raw == nullptr) continue;
            json ev;
            try {
                ev = json::parse(raw);
            } catch (...) {
                continue;
            }
            handleEvent(std::move(ev));
        }
    }

    void handleEvent(json ev) {
        const std::string extra = ev.value("@extra", "");
        if (!extra.empty()) {
            if (extra.rfind("sys:", 0) == 0) {
                handleSystem(extra, ev);
                return;
            }
            std::shared_ptr<Pending> p;
            {
                std::lock_guard lock(mu);
                auto it = pending.find(extra);
                if (it != pending.end()) {
                    p = it->second;
                    pending.erase(it);
                }
            }
            if (p) p->promise.set_value(ev.dump());
            return;
        }

        const std::string type = ev.value("@type", "");
        if (type == "updateAuthorizationState") {
            onAuthorizationState(ev.value("authorization_state", json::object()));
        } else if (type == "updateConnectionState") {
            const std::string s = ev.value("state", json::object()).value("@type", "");
            {
                std::lock_guard lock(mu);
                connection = mapConnection(s);
            }
            notifyWaiters();
        } else if (type == "updateFile") {
            const auto file = parseFile(ev.value("file", json::object()));
            if (file.valid()) {
                std::lock_guard lock(mu);
                files[std::stoll(file.id)] = file;
                capMapLocked(files);
            }
            notifyWaiters();
        } else if (type == "updateMessageSendSucceeded") {
            const auto& msg = ev.value("message", json::object());
            const std::int64_t oldId = ev.value("old_message_id", std::int64_t{0});
            const std::int64_t newId = msg.value("id", std::int64_t{0});
            absorbFileFromMessage(msg);
            {
                std::lock_guard lock(mu);
                sends[oldId] = SendOutcome{true, {}, newId};
                sends[newId] = SendOutcome{true, {}, newId};
                capMapLocked(sends);
            }
            notifyWaiters();
        } else if (type == "updateMessageSendFailed") {
            const auto& msg = ev.value("message", json::object());
            const std::int64_t oldId = ev.value("old_message_id", std::int64_t{0});
            const std::int64_t newId = msg.value("id", std::int64_t{0});
            const auto err = ev.value("error", json::object());
            const std::string text = errorText(err);
            {
                std::lock_guard lock(mu);
                sends[oldId] = SendOutcome{false, text, newId, retryAfterSeconds(err)};
                sends[newId] = SendOutcome{false, text, newId, retryAfterSeconds(err)};
                capMapLocked(sends);
            }
            notifyWaiters();
        } else if (type == "error") {
            {
                std::lock_guard lock(mu);
                lastError = errorText(ev);
                const std::int64_t wait = retryAfterSeconds(ev);
                if (wait > 0) {
                    ++rateLimitGeneration;
                    rateLimitSeconds = wait;
                    rateLimitMessage = lastError;
                }
            }
            notifyWaiters();
        }
    }

    void absorbFileFromMessage(const json& msg) {
        if (!msg.is_object() || !msg.contains("content")) return;
        const auto& content = msg["content"];
        if (!content.is_object() || content.value("@type", "") != "messageDocument") return;
        if (!content.contains("document") || !content["document"].is_object()) return;
        const auto& doc = content["document"];
        if (!doc.contains("document")) return;
        const auto file = parseFile(doc["document"]);
        if (file.valid()) {
            std::lock_guard lock(mu);
            files[std::stoll(file.id)] = file;
            capMapLocked(files);
            if (!file.remoteId.empty()) rememberResolvedLocked(file.remoteId, std::stoll(file.id));
        }
    }

    void onAuthorizationState(const json& stateObj) {
        const std::string type = stateObj.value("@type", "");
        const AuthState mapped = mapAuthState(type);
        {
            std::lock_guard lock(mu);
            authState = mapped;
            lastAuthStateObject = stateObj;
            if (type == "authorizationStateWaitOtherDeviceConfirmation") {
                qrLink = stateObj.value("link", "");
            } else {
                qrLink.clear();
            }
            if (mapped == AuthState::Error) {
                lastError = "unsupported authorization state: " + type;
            }
            if (mapped != AuthState::Ready) {
                // File ids belong to one authorized session: once the account
                // leaves Ready they are no longer worth remembering, and the
                // Saved Messages chat must be resolved again after login.
                resolved.clear();
                savedChatId = 0;
                savedChatUserId = 0;
            }
        }
        if (mapped == AuthState::WaitTdlibParameters) {
            sendTdlibParameters();
        } else if (mapped == AuthState::Ready) {
            sendRaw(json{{"@type", "getMe"}, {"@extra", "sys:getMe"}});
        }
        notifyWaiters();
    }

    void handleSystem(const std::string& extra, const json& ev) {
        if (extra == "sys:getMe" && ev.value("@type", "") == "user") {
            std::lock_guard lock(mu);
            account.userId = ev.value("id", std::int64_t{0});
            const std::string first = ev.value("first_name", "");
            const std::string last = ev.value("last_name", "");
            account.displayName = first;
            if (!last.empty()) {
                if (!account.displayName.empty()) account.displayName += ' ';
                account.displayName += last;
            }
            if (ev.contains("usernames") && ev["usernames"].is_object()) {
                const auto& u = ev["usernames"];
                if (u.contains("active_usernames") && u["active_usernames"].is_array() &&
                    !u["active_usernames"].empty()) {
                    account.username = u["active_usernames"][0].get<std::string>();
                }
            }
            if (savedChatUserId != 0 && savedChatUserId != account.userId) {
                savedChatId = 0;
                savedChatUserId = 0;
            }
        }
        notifyWaiters();
    }

    void notifyWaiters() {
        {
            std::lock_guard lock(mu);
            ++waitGeneration;
        }
        waitCv.notify_all();
    }

    // ---- sending ---------------------------------------------------------
    void sendRaw(const json& request) {
        const std::string text = request.dump();
        api.send(client, text.c_str());
    }

    // Sends a request and waits for its response. Never called from the
    // receiver thread. On timeout returns a synthetic TDLib-style error object.
    json request(json params, std::chrono::milliseconds timeout = 30s) {
        const std::string extra = "nyxo-" + std::to_string(extraCounter.fetch_add(1));
        params["@extra"] = extra;
        auto p = std::make_shared<Pending>();
        auto future = p->promise.get_future();
        {
            std::lock_guard lock(mu);
            pending[extra] = p;
        }
        sendRaw(params);
        if (future.wait_for(timeout) != std::future_status::ready) {
            std::lock_guard lock(mu);
            pending.erase(extra);
            return json{{"@type", "error"}, {"code", 408}, {"message", "TDLib request timed out"}};
        }
        try {
            return json::parse(future.get());
        } catch (...) {
            return json{{"@type", "error"}, {"code", 500}, {"message", "unreadable TDLib response"}};
        }
    }

    void sendTdlibParameters() {
        json params = {
            {"@type", "setTdlibParameters"},
            {"use_test_dc", false},
            {"database_directory", config.databaseDirectory},
            {"files_directory", config.filesDirectory},
            {"database_encryption_key", config.databaseEncryptionKey},
            // These must be ON. A TDLib file id only means something to the
            // session that received it: without a persistent file/message/chat
            // database, the id of an uploaded document is forgotten when the
            // process exits, and the next process gets "File not found" (400)
            // from downloadFile on a file that is still on the server. The
            // metadata store records these ids and expects to read them back.
            {"use_file_database", true},
            {"use_chat_info_database", true},
            {"use_message_database", true},
            {"use_secret_chats", false},
            {"api_id", std::stoi(config.credentials.apiId)},
            {"api_hash", config.credentials.apiHash},
            {"system_language_code", "en"},
            {"device_model", config.deviceModel},
            {"system_version", config.systemVersion},
            {"application_version", config.applicationVersion},
        };
        sendRaw(params);
    }

    // ---- helpers ---------------------------------------------------------
    bool isOk(const json& resp) const {
        return resp.value("@type", "") == "ok";
    }

    std::string fail(const json& resp, BackendError* codeOut = nullptr) {
        const std::string text = errorText(resp);
        if (codeOut) *codeOut = classifyError(resp);
        std::lock_guard lock(mu);
        lastError = text;
        return text;
    }

    // A TDLib file id is only valid inside the session that produced it; the
    // durable identifier is file.remote.id. Callers persist that, so before any
    // read we may need to swap it for a local id via getRemoteFile.
    // Returns a local file id, or 0 with *error set.
    std::int64_t resolveFileId(const std::string& ref, std::string* error) {
        if (ref.empty()) {
            if (error) *error = "empty remote file reference";
            return 0;
        }
        const bool numeric = ref.find_first_not_of("0123456789") == std::string::npos;
        if (numeric) {
            const std::int64_t local = std::stoll(ref);
            {
                std::lock_guard lock(mu);
                if (files.contains(local)) return local;
                if (const auto cached = resolved.find(ref); cached != resolved.end()) {
                    return cached->second;
                }
            }
            const json probe = request(json{{"@type", "getFile"}, {"file_id", local}}, 30s);
            if (probe.value("@type", "") == "file") {
                const RemoteFile rf = parseFile(probe);
                std::lock_guard lock(mu);
                files[local] = rf;
                capMapLocked(files);
                rememberResolvedLocked(ref, local);
                if (!rf.remoteId.empty()) rememberResolvedLocked(rf.remoteId, local);
                return local;
            }
            // It came from an older build that stored a session-local id, which
            // no longer resolves and cannot be mapped back; report it plainly.
            if (error) *error = "remote file id " + ref + " is not known in this session";
            return 0;
        }
        // Only a durable remote id can be mapped back to a file in this session.
        // Our files are documents, so try that first and only fall back to the
        // generic type when Telegram says the document lookup was rejected; a
        // rate limit or timeout must not multiply into five long requests.
        {
            std::lock_guard lock(mu);
            if (const auto cached = resolved.find(ref); cached != resolved.end()) {
                return cached->second;
            }
        }
        for (const char* type : {"fileTypeDocument", "fileTypeUnknown"}) {
            const json resp = request(json{{"@type", "getRemoteFile"},
                                           {"remote_file_id", ref},
                                           {"file_type", {{"@type", type}}}},
                                      20s);
            if (resp.value("@type", "") == "file") {
                const RemoteFile rf = parseFile(resp);
                std::int64_t local = 0;
                try {
                    local = rf.id.empty() ? 0 : std::stoll(rf.id);
                } catch (...) {
                    local = 0;
                }
                if (local == 0) break;
                std::lock_guard lock(mu);
                files[local] = rf;
                capMapLocked(files);
                rememberResolvedLocked(ref, local);
                return local;
            }
            const int code = resp.value("code", 0);
            if (code == 408 || code == 429 || code >= 500) break;
        }
        if (error) *error = "remote file is not reachable: " + ref;
        return 0;
    }

    // Resolves the Saved Messages chat for the current account, caching it for
    // the lifetime of the session. Shared by file uploads and vault lookups.
    bool resolveSavedChat(std::int64_t* chatIdOut, BackendError* codeOut,
                          std::int64_t* retryAfterOut, std::string* errorOut) {
        if (chatIdOut) *chatIdOut = 0;
        if (codeOut) *codeOut = BackendError::Unknown;
        if (retryAfterOut) *retryAfterOut = 0;
        if (client == nullptr) {
            if (codeOut) *codeOut = BackendError::Unavailable;
            if (errorOut) *errorOut = "TDLib is not started";
            return false;
        }
        std::int64_t selfUserId = 0;
        {
            std::lock_guard lock(mu);
            if (authState != AuthState::Ready) {
                if (codeOut) *codeOut = BackendError::NotAuthorized;
                if (errorOut) *errorOut = "Telegram is not authorized yet";
                return false;
            }
            selfUserId = account.userId;
        }
        if (selfUserId == 0) {
            if (codeOut) *codeOut = BackendError::NotAuthorized;
            if (errorOut) *errorOut = "account info is not available yet";
            return false;
        }
        {
            std::lock_guard lock(mu);
            if (savedChatId != 0 && savedChatUserId == selfUserId) {
                if (chatIdOut) *chatIdOut = savedChatId;
                if (codeOut) *codeOut = BackendError::None;
                return true;
            }
        }
        const json privateChat = request(
            json{{"@type", "createPrivateChat"}, {"user_id", selfUserId}, {"force", true}});
        if (privateChat.value("@type", "") != "chat") {
            BackendError code = BackendError::Unknown;
            const std::string text = fail(privateChat, &code);
            if (codeOut) *codeOut = code;
            if (retryAfterOut) *retryAfterOut = retryAfterSeconds(privateChat);
            if (errorOut) *errorOut = text;
            return false;
        }
        const std::int64_t chatId = privateChat.value("id", std::int64_t{0});
        if (chatId == 0) {
            if (codeOut) *codeOut = BackendError::Unknown;
            if (errorOut) *errorOut = "TDLib returned a private chat without an id";
            return false;
        }
        {
            std::lock_guard lock(mu);
            savedChatId = chatId;
            savedChatUserId = selfUserId;
        }
        if (chatIdOut) *chatIdOut = chatId;
        if (codeOut) *codeOut = BackendError::None;
        return true;
    }

    std::optional<RemoteFile> lookupFile(std::int64_t id) const {
        std::lock_guard lock(mu);
        auto it = files.find(id);
        if (it == files.end()) return std::nullopt;
        return it->second;
    }

    bool waitUntil(const std::function<bool()>& pred, std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::uint64_t seen = 0;
        {
            std::lock_guard lock(mu);
            seen = waitGeneration;
        }
        while (running.load(std::memory_order_relaxed)) {
            if (pred()) return true;
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::unique_lock lock(mu);
            // The predicate locks mu itself, so it cannot be handed to
            // wait_until; a generation counter closes the check-then-sleep gap.
            if (waitGeneration != seen) {
                seen = waitGeneration;
                continue;
            }
            waitCv.wait_until(lock, deadline);
        }
        return false;
    }

    bool waitForAuthState(AuthState wanted, std::chrono::milliseconds timeout) {
        return waitUntil([&] {
            std::lock_guard lock(mu);
            return authState == wanted || authState == AuthState::Error;
        }, timeout);
    }
};

// ---------------------------------------------------------------------------
// TdlibClient
// ---------------------------------------------------------------------------
TdlibClient::TdlibClient() : impl_(std::make_unique<Impl>()) {}
TdlibClient::~TdlibClient() { stop(); }

std::string TdlibClient::defaultDataRoot() {
    if (const auto env = platform::environmentVariable("NYXO_DATA_DIR"); !env.empty()) return env;
#if defined(__ANDROID__)
    // The JNI entry point always passes an explicit data directory taken from
    // Context.getFilesDir(); this fallback only keeps the core self-contained.
    return "NYXO-data";
#else
    if (const auto local = platform::environmentVariable("LOCALAPPDATA"); !local.empty()) {
        return local + "\\NYXO";
    }
    return "NYXO-data";
#endif
}

bool TdlibClient::start(const BackendConfig& config, std::string* error) {
    auto fail = [&](std::string msg) {
        if (error) *error = msg;
        impl_->lastError = msg;
        return false;
    };

    if (impl_->client != nullptr) return fail("TDLib client already started");
    if (!config.credentials.valid()) return fail("Telegram api_id/api_hash are not configured");
    try {
        const int id = std::stoi(config.credentials.apiId);
        if (id <= 0) return fail("Telegram api_id is not a positive integer");
    } catch (...) {
        return fail("Telegram api_id is not a number");
    }

    std::string loadError;
    if (!impl_->api.load(&loadError)) return fail(loadError);

    std::error_code ec;
    std::filesystem::create_directories(config.databaseDirectory, ec);
    if (ec) return fail("cannot create TDLib database directory: " + ec.message());
    std::filesystem::create_directories(config.filesDirectory, ec);
    if (ec) return fail("cannot create TDLib files directory: " + ec.message());

    impl_->config = config;
    {
        // A restarted client gets a fresh TDLib session; nothing cached under
        // the previous one (local file ids, Saved Messages chat) stays valid.
        std::lock_guard lock(impl_->mu);
        impl_->files.clear();
        impl_->sends.clear();
        impl_->resolved.clear();
        impl_->savedChatId = 0;
        impl_->savedChatUserId = 0;
    }
    impl_->client = impl_->api.create();
    if (impl_->client == nullptr) return fail("td_json_client_create failed");

    impl_->running = true;
    impl_->receiver = std::thread([this] { impl_->receiverLoop(); });

    if (!config.logFile.empty()) {
        impl_->sendRaw(json{{"@type", "setLogStream"},
                            {"log_stream",
                             {{"@type", "logStreamFile"},
                              {"path", config.logFile},
                              {"max_file_size", 10 * 1024 * 1024},
                              {"redirect_stderr", false}}}});
    }
    impl_->sendRaw(json{{"@type", "setLogVerbosityLevel"},
                        {"new_verbosity_level", config.logVerbosity}});
    // Keep TDLib from growing its cache without bound and from discarding
    // downloaded segments that are still likely to be read again: evicted
    // segments are silently fetched from Telegram a second time. Local
    // network statistics are also unnecessary for this client.
    const auto setOption = [this](const char* name, const json& value) {
        (void)impl_->request(
            json{{"@type", "setOption"}, {"name", name}, {"value", value}}, 5s);
    };
    setOption("disable_network_statistics", true);
    setOption("disable_persistent_network_statistics", true);
    setOption("use_storage_optimizer", true);
    setOption("storage_max_files_size", 256 * 1024);  // KiB: 256 MiB
    setOption("storage_max_time_from_last_access", 7 * 24 * 60 * 60);
    return true;
}

void TdlibClient::stop() {
    if (!impl_ || impl_->client == nullptr) return;
    impl_->running = false;
    // Wake upload/download loops before joining so they return Cancelled
    // instead of sitting out their poll interval.
    impl_->notifyWaiters();
    if (impl_->receiver.joinable()) impl_->receiver.join();
    impl_->api.destroy(impl_->client);
    impl_->client = nullptr;
    {
        std::lock_guard lock(impl_->mu);
        impl_->connection = ConnectionState::Disconnected;
    }
    impl_->notifyWaiters();
}

AuthState TdlibClient::authState() const {
    std::lock_guard lock(impl_->mu);
    return impl_->authState;
}

BackendStatus TdlibClient::status() const {
    std::lock_guard lock(impl_->mu);
    BackendStatus s;
    s.connection = impl_->connection;
    s.message = impl_->lastError;
    return s;
}

AccountInfo TdlibClient::account() const {
    std::lock_guard lock(impl_->mu);
    return impl_->account;
}

std::string TdlibClient::lastError() const {
    std::lock_guard lock(impl_->mu);
    return impl_->lastError;
}

bool TdlibClient::submitPhoneNumber(std::string_view phone) {
    if (impl_->client == nullptr) return false;
    const std::string number(phone);
    json settings = {
        {"@type", "phoneNumberAuthenticationSettings"},
        {"allow_flash_call", false},
        {"allow_missed_call", false},
        {"is_current_phone_number", false},
        {"has_unknown_phone_number", false},
        {"allow_sms_retriever_api", false},
    };
    const json resp = impl_->request(json{{"@type", "setAuthenticationPhoneNumber"},
                                          {"phone_number", number},
                                          {"settings", settings}});
    if (!impl_->isOk(resp)) {
        impl_->fail(resp);
        return false;
    }
    return true;
}

bool TdlibClient::submitCode(std::string_view code) {
    if (impl_->client == nullptr) return false;
    const json resp = impl_->request(
        json{{"@type", "checkAuthenticationCode"}, {"code", std::string(code)}});
    if (!impl_->isOk(resp)) {
        impl_->fail(resp);
        return false;
    }
    return true;
}

bool TdlibClient::submitPassword(std::string_view password) {
    if (impl_->client == nullptr) return false;
    const json resp = impl_->request(
        json{{"@type", "checkAuthenticationPassword"}, {"password", std::string(password)}});
    if (!impl_->isOk(resp)) {
        impl_->fail(resp);
        return false;
    }
    return true;
}

bool TdlibClient::registerUser(std::string_view firstName, std::string_view lastName) {
    if (impl_->client == nullptr) return false;
    // Only legal while TDLib is waiting for a name; sending it in any other
    // state is rejected with 400 and would look like a credentials failure.
    if (impl_->authState != AuthState::WaitRegistration) {
        std::lock_guard lock(impl_->mu);
        impl_->lastError = "registration is not expected in the current state";
        return false;
    }
    const json resp = impl_->request(json{{"@type", "registerUser"},
                                          {"first_name", std::string(firstName)},
                                          {"last_name", std::string(lastName)}});
    if (!impl_->isOk(resp)) {
        impl_->fail(resp);
        return false;
    }
    return true;
}

bool TdlibClient::submitEmail(std::string_view email) {
    if (impl_->client == nullptr) return false;
    // setAuthenticationEmailAddress only answers this state; using
    // checkAuthenticationEmailCode here (as the GUI used to) is a different
    // request and Telegram rejects it.
    const json resp = impl_->request(json{{"@type", "setAuthenticationEmailAddress"},
                                          {"email_address", std::string(email)}});
    if (!impl_->isOk(resp)) {
        impl_->fail(resp);
        return false;
    }
    return true;
}

bool TdlibClient::submitEmailCode(std::string_view code) {
    if (impl_->client == nullptr) return false;
    const json resp = impl_->request(json{{"@type", "checkAuthenticationEmailCode"},
                                          {"code", {{"@type", "emailAddressAuthenticationCode"},
                                                     {"code", std::string(code)}}}});
    if (!impl_->isOk(resp)) {
        impl_->fail(resp);
        return false;
    }
    return true;
}

bool TdlibClient::resendCode() {
    if (impl_->client == nullptr) return false;
    const json resp = impl_->request(json{
        {"@type", "resendAuthenticationCode"},
        {"reason", {{"@type", "resendCodeReasonUserRequest"}}}});
    if (!impl_->isOk(resp)) {
        impl_->fail(resp);
        return false;
    }
    return true;
}

void TdlibClient::requestQrLogin() {
    if (impl_->client == nullptr) return;
    const json resp = impl_->request(
        json{{"@type", "requestQrCodeAuthentication"}, {"other_user_ids", json::array()}});
    if (!impl_->isOk(resp)) impl_->fail(resp);
}

std::string TdlibClient::qrLink() const {
    std::lock_guard lock(impl_->mu);
    return impl_->qrLink;
}

void TdlibClient::logOut() {
    if (impl_->client == nullptr) return;
    const json resp = impl_->request(json{{"@type", "logOut"}});
    if (!impl_->isOk(resp)) impl_->fail(resp);
}

UploadResult TdlibClient::uploadFile(const std::string& localPath, int priority,
                                     const ProgressFn& onProgress, std::string_view caption) {
    // TDLib queues uploads through its own scheduler; the priority argument is
    // accepted for interface symmetry with downloadRange and currently unused.
    (void)priority;
    UploadResult result;
    if (impl_->client == nullptr) {
        result.error = BackendError::Unavailable;
        result.message = "TDLib is not started";
        return result;
    }

    std::error_code ec;
    const auto size = std::filesystem::file_size(localPath, ec);
    if (ec) {
        result.error = BackendError::Io;
        result.message = "cannot read local file: " + ec.message();
        return result;
    }

    std::int64_t selfUserId = 0;
    {
        std::lock_guard lock(impl_->mu);
        selfUserId = impl_->account.userId;
    }

    // Saved Messages is a private chat with ourselves, and TDLib addresses a
    // chat by its chat id, not by the user id. The resolution and its cache
    // live in resolveSavedChat(), shared with the vault search.
    std::int64_t chatId = 0;
    BackendError chatError = BackendError::Unknown;
    std::int64_t chatRetry = 0;
    std::string chatMessage;
    if (!impl_->resolveSavedChat(&chatId, &chatError, &chatRetry, &chatMessage)) {
        result.error = chatError;
        result.message = chatMessage;
        result.retryAfterSeconds = chatRetry;
        if (result.retryAfterSeconds > 0) result.error = BackendError::RateLimited;
        return result;
    }

    json inputMessage = {
        {"@type", "inputMessageDocument"},
        {"document",
         {{"@type", "inputDocument"},
          {"document", {{"@type", "inputFileLocal"}, {"path", localPath}}}}},
    };
    if (!caption.empty()) {
        inputMessage["caption"] = {{"@type", "formattedText"}, {"text", std::string(caption)}};
    }
    const json sendRequest = {
        {"@type", "sendMessage"},
        {"chat_id", chatId},
        {"input_message_content", std::move(inputMessage)},
    };
    const json sent = impl_->request(sendRequest, 60s);
    if (sent.value("@type", "") == "error") {
        BackendError code = BackendError::Unknown;
        result.message = impl_->fail(sent, &code);
        result.error = code;
        result.retryAfterSeconds = retryAfterSeconds(sent);
        // TDLib reports flood waits as 429 here; keep the classification even
        // when the server attaches the wait to another code.
        if (result.retryAfterSeconds > 0) result.error = BackendError::RateLimited;
        {
            // The cached chat may have gone stale (chat recreated after a
            // logout on another client); resolve it again next time.
            std::lock_guard lock(impl_->mu);
            if (impl_->savedChatUserId == selfUserId) impl_->savedChatId = 0;
        }
        return result;
    }
    if (sent.value("@type", "") != "message") {
        result.error = BackendError::Unknown;
        result.message = "unexpected TDLib response to sendMessage";
        return result;
    }

    const std::int64_t sentId = sent.value("id", std::int64_t{0});
    const auto& content = sent.value("content", json::object());
    const std::int64_t fileId =
        content.contains("document") && content["document"].is_object() &&
                content["document"].contains("document") &&
                content["document"]["document"].is_object()
            ? content["document"]["document"].value("id", std::int64_t{0})
            : 0;
    if (fileId == 0) {
        result.error = BackendError::Unknown;
        result.message = "TDLib did not return a file id for the uploaded document";
        return result;
    }

    const auto deadline = std::chrono::steady_clock::now() + 24h;
    std::int64_t lastUploaded = -1;
    bool reported = false;
    std::uint64_t rateGeneration = 0;
    {
        std::lock_guard lock(impl_->mu);
        rateGeneration = impl_->rateLimitGeneration;
    }
    while (impl_->running.load(std::memory_order_relaxed)) {
        Impl::SendOutcome outcome;
        bool done = false;
        std::int64_t floodWait = 0;
        std::string floodMessage;
        {
            std::lock_guard lock(impl_->mu);
            auto it = impl_->sends.find(sentId);
            if (it != impl_->sends.end()) {
                outcome = it->second;
                done = true;
            }
            // The send request was accepted, but TDLib has since received a
            // flood-wait error. Waiting out the full 24 h deadline would hang
            // the caller; answering now lets the engine wait exactly as long as
            // Telegram asked and try again.
            if (!(done && outcome.succeeded) &&
                impl_->rateLimitedSince(rateGeneration, &floodWait, &floodMessage)) {
                result.error = BackendError::RateLimited;
                result.retryAfterSeconds = floodWait;
                result.message = floodMessage.empty()
                                     ? std::format("Telegram is rate limiting uploads "
                                                   "(retry after {} s)",
                                                   floodWait)
                                     : floodMessage;
                impl_->lastError = result.message;  // mu is held here
                return result;
            }
        }
        if (done && !outcome.succeeded) {
            result.error = BackendError::Remote;
            result.message = outcome.error.empty() ? "Telegram rejected the upload" : outcome.error;
            // A rejected send may carry the flood wait too; pass it on so the
            // engine can wait rather than burn its retries in seconds.
            result.retryAfterSeconds = outcome.retryAfterSeconds;
            if (result.retryAfterSeconds > 0 && result.error == BackendError::Remote) {
                result.error = BackendError::RateLimited;
            }
            std::lock_guard lock(impl_->mu);
            impl_->lastError = result.message;
            return result;
        }

        RemoteFile rf;
        rf.id = std::to_string(fileId);
        rf.size = static_cast<std::int64_t>(size);
        std::int64_t uploaded = 0;
        {
            std::lock_guard lock(impl_->mu);
            auto it = impl_->files.find(fileId);
            if (it != impl_->files.end()) {
                rf.downloadedPrefix = it->second.downloadedPrefix;
                // Carry the durable remote id through; without it the caller can
                // only persist a session-local id and cannot read the file back.
                rf.remoteId = it->second.remoteId;
                if (it->second.size > 0) rf.size = it->second.size;
                uploaded = std::min(it->second.uploaded, rf.size);
            }
        }
        if (onProgress && (uploaded != lastUploaded || !reported)) {
            lastUploaded = uploaded;
            reported = true;
            onProgress(TransferProgress{rf.id, uploaded, rf.size});
        }
        if (done && outcome.succeeded) {
            result.error = BackendError::None;
            result.chatId = chatId;
            // Telegram may assign a different final id than the temporary one
            // returned by sendMessage; the confirmed message carries the real id.
            result.messageId = outcome.messageId != 0 ? outcome.messageId : sentId;
            result.file = rf;
            return result;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            result.error = BackendError::Timeout;
            result.message = "upload confirmation timed out";
            return result;
        }
        // Sleep until the confirmation (or a rate-limit error) actually arrives;
        // the predicate re-checks state under mu and the receiver bumps the
        // generation on every relevant update, so 500 ms here is only a safety
        // net, not a polling rate.
        impl_->waitUntil([&] {
            if (!impl_->running.load(std::memory_order_relaxed)) return true;
            std::lock_guard lock(impl_->mu);
            return impl_->sends.contains(sentId) ||
                   impl_->rateLimitGeneration != rateGeneration;
        }, 500ms);
    }
    result.error = BackendError::Cancelled;
    result.message = "upload cancelled because the client is stopping";
    return result;
}

DownloadResult TdlibClient::downloadRange(const std::string& fileId, std::int64_t offset,
                                          std::int64_t limit, int priority,
                                          const ProgressFn& onProgress) {
    DownloadResult result;
    if (impl_->client == nullptr) {
        result.error = BackendError::Unavailable;
        result.message = "TDLib is not started";
        return result;
    }
    if (offset < 0 || limit <= 0) {
        result.error = BackendError::Io;
        result.message = "invalid download range";
        return result;
    }
    std::string resolveError;
    const std::int64_t id = impl_->resolveFileId(fileId, &resolveError);
    if (id == 0) {
        result.error = BackendError::NotFound;
        result.message = resolveError;
        return result;
    }

    const json resp = impl_->request(json{{"@type", "downloadFile"},
                                          {"file_id", id},
                                          {"priority", priority},
                                          {"offset", offset},
                                          {"limit", limit},
                                          {"synchronous", false}},
                                     60s);
    if (resp.value("@type", "") == "error") {
        BackendError code = BackendError::Unknown;
        result.message = impl_->fail(resp, &code);
        result.error = code;
        result.retryAfterSeconds = retryAfterSeconds(resp);
        if (result.retryAfterSeconds > 0) result.error = BackendError::RateLimited;
        return result;
    }
    if (resp.value("@type", "") != "file") {
        result.error = BackendError::Unknown;
        result.message = "unexpected TDLib response to downloadFile";
        return result;
    }

    RemoteFile initial = parseFile(resp);
    {
        std::lock_guard lock(impl_->mu);
        impl_->files[id] = initial;
    }

    const std::int64_t fileSize = initial.size;
    const std::int64_t target =
        fileSize > 0 ? std::min<std::int64_t>(fileSize, offset + limit) : offset + limit;

    const auto deadline = std::chrono::steady_clock::now() + 30min;
    std::uint64_t rateGeneration = 0;
    {
        std::lock_guard lock(impl_->mu);
        rateGeneration = impl_->rateLimitGeneration;
    }
    std::int64_t lastPrefix = -1;
    std::int64_t lastSize = -1;
    while (impl_->running.load(std::memory_order_relaxed)) {
        RemoteFile cur = initial;
        std::int64_t floodWait = 0;
        std::string floodMessage;
        {
            std::lock_guard lock(impl_->mu);
            auto it = impl_->files.find(id);
            if (it != impl_->files.end()) cur = it->second;
            // A flood wait can arrive as an unsolicited error while the
            // download is still progressing. Report it instead of idle-waiting
            // until the 30 min deadline.
            const bool complete = cur.downloadComplete || cur.downloadedPrefix >= target;
            if (!complete && impl_->rateLimitedSince(rateGeneration, &floodWait, &floodMessage)) {
                result.error = BackendError::RateLimited;
                result.retryAfterSeconds = floodWait;
                result.message = floodMessage.empty()
                                     ? std::format("Telegram is rate limiting downloads "
                                                   "(retry after {} s)",
                                                   floodWait)
                                     : floodMessage;
                return result;
            }
        }
        if (onProgress && (cur.downloadedPrefix != lastPrefix || cur.size != lastSize)) {
            lastPrefix = cur.downloadedPrefix;
            lastSize = cur.size;
            onProgress(TransferProgress{cur.id, cur.downloadedPrefix, cur.size});
        }
        if (cur.downloadComplete || cur.downloadedPrefix >= target) {
            result.error = BackendError::None;
            result.file = cur;
            return result;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            result.error = BackendError::Timeout;
            result.message = "download range timed out";
            return result;
        }
        impl_->waitUntil([&] {
            if (!impl_->running.load(std::memory_order_relaxed)) return true;
            std::lock_guard lock(impl_->mu);
            if (impl_->rateLimitGeneration != rateGeneration) return true;
            auto it = impl_->files.find(id);
            if (it == impl_->files.end()) return false;
            return it->second.downloadComplete || it->second.downloadedPrefix >= target;
        }, 500ms);
    }
    result.error = BackendError::Cancelled;
    result.message = "download cancelled because the client is stopping";
    return result;
}

bool TdlibClient::readFile(const std::string& fileId, std::int64_t offset, std::int64_t count,
                           std::string& out, std::string* error) {
    out.clear();
    if (impl_->client == nullptr) {
        if (error) *error = "TDLib is not started";
        return false;
    }
    std::string resolveError;
    const std::int64_t id = impl_->resolveFileId(fileId, &resolveError);
    if (id == 0) {
        if (error) *error = resolveError;
        return false;
    }
    // TDLib 1.8.71 removed the old "readFile" request; the supported call is
    // "readFilePart", still capped at 1 MiB per request, so split larger reads.
    static constexpr std::int64_t kMaxRead = 1024 * 1024;
    std::string accumulated;
    accumulated.reserve(static_cast<std::size_t>(std::min<std::int64_t>(count, 16 * kMaxRead)));
    std::int64_t done = 0;
    while (done < count) {
        const std::int64_t n = std::min(kMaxRead, count - done);
        const json resp = impl_->request(json{{"@type", "readFilePart"},
                                              {"file_id", id},
                                              {"offset", offset + done},
                                              {"count", n}});
        // readFilePart answers with a TDLib "data" object holding base64 bytes,
        // not with the older "filePart" type.
        if (resp.value("@type", "") != "data") {
            if (error) *error = impl_->fail(resp);
            return false;
        }
        std::string decoded;
        if (!base64Decode(resp.value("data", ""), decoded)) {
            if (error) *error = "TDLib returned malformed base64 file data";
            return false;
        }
        if (decoded.empty()) break;  // nothing more available locally
        accumulated.append(decoded);
        done += static_cast<std::int64_t>(decoded.size());
        if (decoded.size() < static_cast<std::size_t>(n)) break;
    }
    out = std::move(accumulated);
    return true;
}

RemoteFile TdlibClient::fileInfo(const std::string& fileId) {
    RemoteFile rf;
    if (impl_->client == nullptr) return rf;
    std::int64_t id = 0;
    try {
        id = std::stoll(fileId);
    } catch (...) {
        return rf;
    }
    const json resp = impl_->request(json{{"@type", "getFile"}, {"file_id", id}});
    if (resp.value("@type", "") == "file") {
        rf = parseFile(resp);
        std::lock_guard lock(impl_->mu);
        impl_->files[id] = rf;
    } else {
        impl_->fail(resp);
    }
    return rf;
}

std::vector<SavedDocument> TdlibClient::findSavedDocuments(std::string_view captionPrefix,
                                                           int limit) {
    std::vector<SavedDocument> out;
    if (impl_->client == nullptr || captionPrefix.empty() || limit <= 0) return out;
    limit = std::min(limit, 100);

    std::int64_t chatId = 0;
    BackendError chatError = BackendError::Unknown;
    std::int64_t chatRetry = 0;
    std::string chatMessage;
    if (!impl_->resolveSavedChat(&chatId, &chatError, &chatRetry, &chatMessage)) return out;

    const json resp = impl_->request(
        json{{"@type", "searchChatMessages"},
             {"chat_id", chatId},
             {"topic_id", nullptr},
             {"query", std::string(captionPrefix)},
             {"sender_id", nullptr},
             {"from_message_id", 0},
             {"offset", 0},
             {"limit", limit},
             {"filter", {{"@type", "searchMessagesFilterDocument"}}}},
        30s);
    if (resp.value("@type", "") != "foundChatMessages") {
        impl_->fail(resp);
        return out;
    }
    if (!resp.contains("messages") || !resp["messages"].is_array()) return out;
    for (const auto& msg : resp["messages"]) {
        if (!msg.is_object()) continue;
        const auto& content = msg.value("content", json::object());
        if (content.value("@type", "") != "messageDocument") continue;
        if (!content.contains("document") || !content["document"].is_object()) continue;
        const auto& document = content["document"];
        std::string caption;
        if (document.contains("caption") && document["caption"].is_object()) {
            caption = document["caption"].value("text", "");
        }
        if (!caption.starts_with(captionPrefix)) continue;
        if (!document.contains("document") || !document["document"].is_object()) continue;
        const RemoteFile rf = parseFile(document["document"]);
        if (!rf.valid()) continue;
        SavedDocument doc;
        doc.chatId = msg.value("chat_id", chatId);
        doc.messageId = msg.value("id", std::int64_t{0});
        doc.caption = std::move(caption);
        doc.file = rf;
        doc.date = msg.value("date", std::int64_t{0});
        if (doc.messageId == 0) continue;
        out.push_back(std::move(doc));
        std::lock_guard lock(impl_->mu);
        impl_->files[std::stoll(rf.id)] = rf;
        impl_->capMapLocked(impl_->files);
    }
    std::sort(out.begin(), out.end(), [](const SavedDocument& a, const SavedDocument& b) {
        return a.messageId > b.messageId;
    });
    return out;
}

bool TdlibClient::deleteRemote(std::int64_t chatId, std::int64_t messageId, std::string* error) {
    if (impl_->client == nullptr) {
        if (error) *error = "TDLib is not started";
        return false;
    }
    const json resp = impl_->request(json{{"@type", "deleteMessages"},
                                          {"chat_id", chatId},
                                          {"message_ids", json::array({messageId})},
                                          {"revoke", true}});
    if (!impl_->isOk(resp)) {
        if (error) *error = impl_->fail(resp);
        return false;
    }
    return true;
}

}  // namespace nyxo::telegram
