// JNI bridge between the Kotlin UI and the shared NYXO core.
//
// Everything below the JNI boundary is the *same* code the Windows application
// runs: nyxo::storage::StorageEngine, nyxo::metadata::MetadataStore and
// nyxo::telegram::TdlibClient, compiled from ../../../../shared. That is what
// makes the Android app feature-identical rather than a reimplementation: the
// sealing, block layout, recovery, retry and flood handling are literally the
// same functions.
//
// Design rules followed here:
//   * No exception crosses the JNI boundary. Every entry point catches, stores
//     a message on the handle, and returns null/false so Kotlin never crashes
//     the process from a C++ throw.
//   * Local references are released; the engine runs on its own worker threads,
//     so no thread is attached for long enough to leak.
//   * Cached Java class/method ids are resolved once and kept for the process
//     lifetime, because attaching threads on every progress callback is far
//     too slow for megabyte transfers.

#include <jni.h>

#include <android/log.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

#include "nyxo/metadata/store.h"
#include "nyxo/platform/platform.h"
#include "nyxo/security/crypto.h"
#include "nyxo/security/hash.h"
#include "nyxo/storage/engine.h"
#include "nyxo/telegram/backend.h"
#include "nyxo/telegram/tdlib_client.h"
#include "nyxo/vault/vault.h"
#include "nyxo/version.h"

#define NYXO_LOG_TAG "NYXO"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, NYXO_LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, NYXO_LOG_TAG, __VA_ARGS__)

namespace {

using namespace std::chrono_literals;

// The virtual capacity the product advertises: one petabyte, reported to the
// UI as an SD card-like volume. It is a namespace limit, not allocated space:
// blocks are only fetched or uploaded when a file is actually read or written.
// Taken from the same header the Windows build uses, so both apps show the
// identical figure (1 PB, decimal) and cannot drift apart.
constexpr std::uint64_t kVirtualCapacity = nyxo::kMaxVirtualCapacity;

std::string jstringToString(JNIEnv* env, jstring value) {
    if (value == nullptr) return {};
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (chars == nullptr) return {};
    std::string out(chars);
    env->ReleaseStringUTFChars(value, chars);
    return out;
}

void throwIllegalState(JNIEnv* env, const std::string& message) {
    jclass cls = env->FindClass("java/lang/IllegalStateException");
    if (cls != nullptr) env->ThrowNew(cls, message.c_str());
}

// ---------------------------------------------------------------------------
// Handle owned by a Kotlin NyxoCore instance
// ---------------------------------------------------------------------------
struct EngineHandle {
    std::unique_ptr<nyxo::metadata::MetadataStore> store;
    std::unique_ptr<nyxo::telegram::TelegramBackend> backend;
    std::unique_ptr<nyxo::storage::StorageEngine> engine;

    // Parameters captured at start() so reconnects, scope switches, vault key
    // adoption and recoveries keep using the same directories and key.
    std::string dataDir;     // device root: TDLib session, vault temp, settings
    std::string accountRoot; // open account scope (legacy root or accounts/<id>)
    std::string stagingDir;
    nyxo::security::MasterKey key{};
    std::size_t ramCacheBytes = 0;
    std::size_t uploadConcurrency = 0;

    // The UI polls lastError() from the main thread once a second. It must not
    // contend with the lifecycle mutex, which is held for the whole (slow)
    // start() and for every block transfer; doing so froze the UI for the
    // duration of a start or a large write. So the error string has its own
    // tiny lock that is only ever held for a string copy.
    std::string lastError;
    std::mutex errorMu;

    /** Guards the pointers below and every lifecycle transition. */
    std::mutex mu;

    // Reader/writer gate for the pointers and parameters above. Ordinary
    // engine operations and status reads take it shared; start/stop, an
    // account-scope switch and vault key adoption take it exclusively while
    // they replace the store, engine or key. Lock order is always mu first,
    // then dataMu; operations take only dataMu. Status polls use try_lock so
    // the UI thread never waits behind a transition.
    mutable std::shared_mutex dataMu;

    void setError(std::string text) {
        std::lock_guard<std::mutex> lock(errorMu);
        lastError = std::move(text);
    }

    std::string getError() {
        std::lock_guard<std::mutex> lock(errorMu);
        return lastError;
    }

    // Cached callback plumbing for progress notifications.
    JavaVM* vm = nullptr;
    jobject listener = nullptr;
    jmethodID onProgress = nullptr;

    ~EngineHandle() {
        // Order matters: the engine holds pointers to both the store and the
        // backend, so it must stop and be destroyed first.
        if (engine) engine->stop();
        engine.reset();
        if (backend) backend->stop();
        backend.reset();
        store.reset();
        key.wipe();
    }
};

EngineHandle* fromHandle(jlong handle) {
    return reinterpret_cast<EngineHandle*>(static_cast<std::intptr_t>(handle));
}

// Wipes a secret string's bytes before it is released. The compiler may not
// elide writes through a volatile pointer, unlike memset on a dead string.
void wipeString(std::string& text) {
    if (text.empty()) return;
    volatile char* bytes = const_cast<volatile char*>(text.data());
    for (std::size_t i = 0; i < text.size(); ++i) bytes[i] = 0;
    text.clear();
}

// Attaches the calling thread to the JVM for the duration of a scope. The
// engine's upload worker threads are native, so a callback from them has to
// attach first.
class ScopedEnv {
public:
    ScopedEnv(JavaVM* vm, bool* attached) : vm_(vm), attached_(attached) {
        if (vm_ == nullptr) return;
        const jint result = vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
        if (result == JNI_OK) {
            *attached_ = false;
            return;
        }
        if (vm_->AttachCurrentThread(&env_, nullptr) == JNI_OK) {
            *attached_ = true;
        } else {
            env_ = nullptr;
        }
    }
    ~ScopedEnv() {
        if (attached_ != nullptr && *attached_ && vm_ != nullptr) {
            vm_->DetachCurrentThread();
        }
    }
    JNIEnv* get() const { return env_; }

private:
    JavaVM* vm_ = nullptr;
    JNIEnv* env_ = nullptr;
    bool* attached_ = nullptr;
};

// Installs the engine's progress callback if Kotlin registered a listener.
// Shared by start() and by scope/key restarts so a progress listener keeps
// working after the engine is replaced in place.
void installProgressListener(EngineHandle* handle, nyxo::storage::StorageEngine& engine) {
    if (handle->listener == nullptr || handle->onProgress == nullptr) return;
    engine.setProgressCallback([handle](const nyxo::telegram::TransferProgress& p) {
        if (handle->listener == nullptr || handle->onProgress == nullptr) return;
        bool attached = false;
        ScopedEnv scoped(handle->vm, &attached);
        if (scoped.get() == nullptr) return;
        scoped.get()->CallVoidMethod(handle->listener, handle->onProgress,
                                     static_cast<jlong>(p.transferred),
                                     static_cast<jlong>(p.total),
                                     static_cast<jlong>(0));
        if (scoped.get()->ExceptionCheck()) scoped.get()->ExceptionClear();
    });
}

// Builds the engine configuration used for the current handle state. Callers
// pass the key explicitly so the initial start and the vault key adoption can
// each use their own key without racing another thread through handle->key.
nyxo::storage::EngineConfig makeEngineConfig(const EngineHandle& handle,
                                             const std::filesystem::path& stagingDir,
                                             const nyxo::security::MasterKey& key) {
    nyxo::storage::EngineConfig cfg;
    cfg.stagingDir = stagingDir;
    cfg.key = key;
    cfg.autoRecover = true;
    if (handle.ramCacheBytes >= 8ull * 1024ull * 1024ull) cfg.ramCacheBytes = handle.ramCacheBytes;
    if (handle.uploadConcurrency >= 1) cfg.uploadConcurrency = handle.uploadConcurrency;
    return cfg;
}

nyxo::telegram::BackendError parseErrorName(const std::string& name) {
    if (name == "none") return nyxo::telegram::BackendError::None;
    if (name == "not_authorized") return nyxo::telegram::BackendError::NotAuthorized;
    if (name == "not_connected") return nyxo::telegram::BackendError::NotConnected;
    if (name == "not_found") return nyxo::telegram::BackendError::NotFound;
    if (name == "rate_limited") return nyxo::telegram::BackendError::RateLimited;
    if (name == "unauthorized") return nyxo::telegram::BackendError::Unauthorized;
    if (name == "cancelled") return nyxo::telegram::BackendError::Cancelled;
    if (name == "io") return nyxo::telegram::BackendError::Io;
    if (name == "remote") return nyxo::telegram::BackendError::Remote;
    if (name == "timeout") return nyxo::telegram::BackendError::Timeout;
    if (name == "unavailable") return nyxo::telegram::BackendError::Unavailable;
    return nyxo::telegram::BackendError::Unknown;
}

}  // namespace

// ===========================================================================
// Lifecycle
// ===========================================================================
extern "C" JNIEXPORT jlong JNICALL
Java_com_nyxo_storage_NyxoCore_nativeCreate(JNIEnv* env, jobject /*thiz*/) {
    auto* handle = new (std::nothrow) EngineHandle();
    if (handle == nullptr) {
        throwIllegalState(env, "out of memory creating the NYXO core");
        return 0;
    }
    env->GetJavaVM(&handle->vm);
    return static_cast<jlong>(reinterpret_cast<std::intptr_t>(handle));
}

extern "C" JNIEXPORT void JNICALL
Java_com_nyxo_storage_NyxoCore_nativeDestroy(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return;
    // Stop the engine and backend before releasing the global listener
    // reference, so no worker callback can reach a deleted Java object.
    jobject listener = handle->listener;
    delete handle;
    if (listener != nullptr) env->DeleteGlobalRef(listener);
}

// One-call probe used by the app's self-check screen and by the instrumentation
// test: proves the core is present, TDLib is loadable and the crypto path works
// before the user ever signs in.
extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSelfCheck(JNIEnv* env, jobject /*thiz*/) {
    std::string report;
    report += "core=";
    report += nyxo::versionString();
    report += ";capacity=";
    report += std::to_string(kVirtualCapacity);

    // AES-256-GCM round trip with a random key.
    {
        nyxo::security::MasterKey key = nyxo::security::MasterKey::generate();
        const std::string plaintextText = "nyxo self check";
        std::vector<std::byte> sealed;
        std::vector<std::uint8_t> nonce(nyxo::security::kGcmNonceSize);
        std::string error;
        if (!nyxo::security::randomBytes(nonce, &error) ||
            !nyxo::security::aesGcmSeal(
                key, nonce, std::as_bytes(std::span{plaintextText}),
                std::as_bytes(std::span{plaintextText}), sealed, &error)) {
            report += ";gcm=FAIL(" + error + ")";
        } else {
            std::vector<std::byte> opened;
            if (!nyxo::security::aesGcmOpen(
                    key, nonce, std::as_bytes(std::span{plaintextText}), sealed, opened, &error)) {
                report += ";gcm=FAIL(" + error + ")";
            } else if (opened.size() != plaintextText.size() ||
                       std::memcmp(opened.data(), plaintextText.data(), opened.size()) != 0) {
                report += ";gcm=FAIL(mismatch)";
            } else {
                report += ";gcm=OK";
            }
        }
        key.wipe();
    }

    // SHA-256 of the empty string is a fixed, well-known value.
    const std::string digest = nyxo::security::sha256Hex(std::string_view{});
    report += ";sha256=";
    report += digest == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
                  ? "OK"
                  : "FAIL(" + digest + ")";

    // TDLib: the shared object must be loadable and export the JSON API.
    std::string libraryError;
    nyxo::platform::LibraryHandle library =
        nyxo::platform::openLibrary("libtdjson.so", &libraryError);
    if (library == nullptr) {
        report += ";tdlib=FAIL(" + libraryError + ")";
    } else {
        const bool hasApi =
            nyxo::platform::librarySymbol(library, "td_json_client_create") != nullptr &&
            nyxo::platform::librarySymbol(library, "td_json_client_send") != nullptr &&
            nyxo::platform::librarySymbol(library, "td_json_client_receive") != nullptr;
        report += hasApi ? ";tdlib=OK" : ";tdlib=FAIL(missing symbols)";
        nyxo::platform::closeLibrary(library);
    }
    return env->NewStringUTF(report.c_str());
}

// ===========================================================================
// Start / stop
// ===========================================================================
extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeStart(
    JNIEnv* env, jobject /*thiz*/, jlong ptr, jstring dataDir, jstring apiId,
    jstring apiHash, jstring accountRoot, jstring masterKeyHex, jstring tdlibKeyHexArg,
    jstring deviceModel, jstring systemVersion, jstring sessionPassword,
    jint cacheMegabytes, jint uploadConcurrency, jobject listener) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;

    std::lock_guard<std::mutex> lock(handle->mu);
    std::unique_lock<std::shared_mutex> dataLock(handle->dataMu);
    if (handle->engine != nullptr) {
        // Idempotent on purpose. Two callers legitimately race here at launch
        // (Application.onCreate's warm-up thread and Home's Retry button); the
        // second must observe the running core and succeed, not report an error
        // the UI would then display while the engine is in fact healthy.
        handle->setError(std::string());
        return JNI_TRUE;
    }

    const std::string root = jstringToString(env, dataDir);
    if (root.empty()) {
        handle->setError("no data directory was supplied");
        return JNI_FALSE;
    }
    const std::string scopeArg = jstringToString(env, accountRoot);

    bool keyOk = false;
    nyxo::security::MasterKey key =
        nyxo::security::MasterKey::fromHex(jstringToString(env, masterKeyHex), &keyOk);
    if (!keyOk || key.isZero()) {
        handle->setError("the master key is missing or malformed");
        return JNI_FALSE;
    }
    // The TDLib database has its own stable key so adopting a vault's account
    // master key never locks the signed-in Telegram session out of its DB.
    std::string tdlibKey = jstringToString(env, tdlibKeyHexArg);
    if (tdlibKey.empty()) tdlibKey = key.toHex();

    try {
        std::error_code ec;
        const std::filesystem::path rootPath(root);
        const std::filesystem::path scopePath =
            scopeArg.empty() ? rootPath : std::filesystem::path(scopeArg);
        std::filesystem::create_directories(scopePath / "meta", ec);
        std::filesystem::create_directories(scopePath / "staging", ec);
        std::filesystem::create_directories(rootPath / "tdlib" / "db", ec);
        std::filesystem::create_directories(rootPath / "tdlib" / "files", ec);
        if (ec) {
            key.wipe();
            handle->setError("could not create the data directories: " + ec.message());
            return JNI_FALSE;
        }

        // --- metadata store ---------------------------------------------
        auto store = std::make_unique<nyxo::metadata::MetadataStore>();
        std::string error;
        if (!store->open((scopePath / "meta" / "nyxo.db").string(), &error)) {
            key.wipe();
            handle->setError("the metadata database could not be opened: " + error);
            return JNI_FALSE;
        }

        // --- telegram backend -------------------------------------------
        auto backend = std::make_unique<nyxo::telegram::TdlibClient>();
        nyxo::telegram::BackendConfig config;
        config.credentials.apiId = jstringToString(env, apiId);
        config.credentials.apiHash = jstringToString(env, apiHash);
        config.databaseDirectory = (rootPath / "tdlib" / "db").string();
        config.filesDirectory = (rootPath / "tdlib" / "files").string();
        // Same derivation the desktop keystore uses, so the TDLib database is
        // protected by the stable per-install TDLib key on both platforms.
        // `sessionPassword` is an optional extra passphrase mixed in.
        const std::string extra = jstringToString(env, sessionPassword);
        config.databaseEncryptionKey = nyxo::security::sha256Hex(
            "NYXO-TDLIB-DB-V1|" + tdlibKey + (extra.empty() ? std::string() : "|" + extra));
        config.applicationVersion = std::string(nyxo::versionString());
        config.deviceModel = jstringToString(env, deviceModel);
        config.systemVersion = jstringToString(env, systemVersion);
        config.logVerbosity = 1;
        if (!backend->start(config, &error)) {
            key.wipe();
            handle->setError("Telegram could not be started: " + error);
            return JNI_FALSE;
        }

        // --- storage engine ---------------------------------------------
        auto engine = std::make_unique<nyxo::storage::StorageEngine>(*store, *backend);
        nyxo::storage::EngineConfig engineConfig;
        engineConfig.stagingDir = scopePath / "staging";
        engineConfig.key = key;
        engineConfig.autoRecover = true;
        // SettingsScreen's two controls are wired here rather than being
        // display-only: the engine configuration is fixed at start(), so the
        // values the user chose are passed in and take effect on this start.
        // Both are clamped because a JNI caller can pass anything, and a zero
        // cache or a zero-worker pool would look like a hang, not a setting.
        if (cacheMegabytes >= 8) {
            engineConfig.ramCacheBytes =
                static_cast<std::size_t>(cacheMegabytes) * 1024ull * 1024ull;
        }
        if (uploadConcurrency >= 1) {
            engineConfig.uploadConcurrency =
                static_cast<std::size_t>(uploadConcurrency > 8 ? 8 : uploadConcurrency);
        }
        if (!engine->start(engineConfig, &error)) {
            backend->stop();
            key.wipe();
            handle->setError("the storage engine could not be started: " + error);
            return JNI_FALSE;
        }

        // Progress notifications go to the Kotlin listener when supplied.
        // Replace any listener from an earlier start() on this handle.
        if (handle->listener != nullptr) {
            env->DeleteGlobalRef(handle->listener);
            handle->listener = nullptr;
            handle->onProgress = nullptr;
        }
        if (listener != nullptr) {
            handle->listener = env->NewGlobalRef(listener);
            jclass cls = env->GetObjectClass(listener);
            handle->onProgress = env->GetMethodID(cls, "onProgress", "(JJJ)V");
            env->DeleteLocalRef(cls);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                handle->onProgress = nullptr;
            }
        }
        installProgressListener(handle, *engine);

        handle->store = std::move(store);
        handle->backend = std::move(backend);
        handle->engine = std::move(engine);
        handle->dataDir = root;
        handle->accountRoot = scopePath.string();
        handle->stagingDir = (scopePath / "staging").string();
        handle->key = key;
        handle->ramCacheBytes = engineConfig.ramCacheBytes;
        handle->uploadConcurrency = engineConfig.uploadConcurrency;
        handle->setError(std::string());
        key.wipe();

        LOGI("core started in %s", scopePath.string().c_str());
        return JNI_TRUE;
    } catch (const std::exception& e) {
        key.wipe();
        handle->setError(std::string("start failed: ") + e.what());
        LOGE("%s", handle->getError().c_str());
        if (handle->engine) handle->engine->stop();
        handle->engine.reset();
        if (handle->backend) handle->backend->stop();
        handle->backend.reset();
        handle->store.reset();
        return JNI_FALSE;
    } catch (...) {
        key.wipe();
        handle->setError("start failed with an unknown error");
        LOGE("%s", handle->getError().c_str());
        return JNI_FALSE;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_nyxo_storage_NyxoCore_nativeStop(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return;
    std::lock_guard<std::mutex> lock(handle->mu);
    std::unique_lock<std::shared_mutex> dataLock(handle->dataMu);
    if (handle->engine) handle->engine->stop();
    handle->engine.reset();
    if (handle->backend) handle->backend->stop();
    handle->backend.reset();
    handle->store.reset();
    handle->key.wipe();
    handle->accountRoot.clear();
    handle->stagingDir.clear();
}

// Switches the open metadata store and engine to another Telegram account's
// local scope while keeping the running TDLib session (and its stable DB key)
// alive. Used when a sign-in resolves to an account other than the one whose
// scope was opened offline at start().
extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSetScope(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                              jstring accountRoot, jstring masterKeyHex) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;

    std::lock_guard<std::mutex> lock(handle->mu);
    std::unique_lock<std::shared_mutex> dataLock(handle->dataMu);
    if (handle->backend == nullptr) {
        handle->setError("Telegram is not running");
        return JNI_FALSE;
    }
    const std::string root = jstringToString(env, accountRoot);
    if (root.empty()) {
        handle->setError("no account data directory was supplied");
        return JNI_FALSE;
    }
    bool keyOk = false;
    nyxo::security::MasterKey newKey =
        nyxo::security::MasterKey::fromHex(jstringToString(env, masterKeyHex), &keyOk);
    if (!keyOk || newKey.isZero()) {
        handle->setError("the account master key is missing or malformed");
        return JNI_FALSE;
    }

    try {
        std::error_code ec;
        const std::filesystem::path scopePath(root);
        std::filesystem::create_directories(scopePath / "meta", ec);
        std::filesystem::create_directories(scopePath / "staging", ec);
        if (ec) {
            newKey.wipe();
            handle->setError("could not create the account data directories: " + ec.message());
            return JNI_FALSE;
        }
        if (handle->store != nullptr && handle->engine != nullptr &&
            handle->accountRoot == scopePath.string()) {
            // Already serving this scope: nothing to reopen.
            newKey.wipe();
            handle->setError(std::string());
            return JNI_TRUE;
        }

        if (handle->engine) {
            handle->engine->stop();
            handle->engine.reset();
        }
        handle->store.reset();
        handle->key.wipe();

        auto store = std::make_unique<nyxo::metadata::MetadataStore>();
        std::string error;
        if (!store->open((scopePath / "meta" / "nyxo.db").string(), &error)) {
            newKey.wipe();
            handle->setError("the metadata database could not be opened: " + error);
            return JNI_FALSE;
        }
        auto engine = std::make_unique<nyxo::storage::StorageEngine>(*store, *handle->backend);
        nyxo::storage::EngineConfig cfg =
            makeEngineConfig(*handle, scopePath / "staging", newKey);
        if (!engine->start(cfg, &error)) {
            newKey.wipe();
            handle->setError("the storage engine could not be started for this account: " + error);
            return JNI_FALSE;
        }
        installProgressListener(handle, *engine);

        handle->store = std::move(store);
        handle->engine = std::move(engine);
        handle->key = newKey;
        newKey.wipe();
        handle->accountRoot = scopePath.string();
        handle->stagingDir = (scopePath / "staging").string();
        handle->setError(std::string());

        LOGI("core switched to account scope %s", scopePath.string().c_str());
        return JNI_TRUE;
    } catch (const std::exception& e) {
        newKey.wipe();
        handle->setError(std::string("scope switch failed: ") + e.what());
        LOGE("%s", handle->getError().c_str());
        return JNI_FALSE;
    } catch (...) {
        newKey.wipe();
        handle->setError("scope switch failed with an unknown error");
        return JNI_FALSE;
    }
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeLastError(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("");
    return env->NewStringUTF(handle->getError().c_str());
}

// ===========================================================================
// Telegram authorization
// ===========================================================================
extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeAuthState(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("uninitialized");
    std::shared_lock<std::shared_mutex> lock(handle->dataMu, std::try_to_lock);
    if (!lock.owns_lock() || handle->backend == nullptr) return env->NewStringUTF("uninitialized");
    const std::string state(nyxo::telegram::toString(handle->backend->authState()));
    return env->NewStringUTF(state.c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeConnectionState(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("disconnected");
    std::shared_lock<std::shared_mutex> lock(handle->dataMu, std::try_to_lock);
    if (!lock.owns_lock() || handle->backend == nullptr) return env->NewStringUTF("disconnected");
    const nyxo::telegram::BackendStatus status = handle->backend->status();
    std::string text(nyxo::telegram::toString(status.connection));
    if (!status.message.empty()) {
        text += "|";
        text += status.message;
    }
    return env->NewStringUTF(text.c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeAccount(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("");
    std::shared_lock<std::shared_mutex> lock(handle->dataMu, std::try_to_lock);
    if (!lock.owns_lock() || handle->backend == nullptr) return env->NewStringUTF("");
    const nyxo::telegram::AccountInfo account = handle->backend->account();
    std::string text = account.displayName;
    if (!account.username.empty()) {
        text += "|@" + account.username;
    }
    text += "|" + std::to_string(account.userId);
    return env->NewStringUTF(text.c_str());
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_nyxo_storage_NyxoCore_nativeAccountId(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return 0;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu, std::try_to_lock);
    if (!lock.owns_lock() || handle->backend == nullptr) return 0;
    return static_cast<jlong>(handle->backend->account().userId);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSubmitPhoneNumber(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                       jstring phone) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->backend == nullptr) return JNI_FALSE;
    return handle->backend->submitPhoneNumber(jstringToString(env, phone)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSubmitCode(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                jstring code) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->backend == nullptr) return JNI_FALSE;
    return handle->backend->submitCode(jstringToString(env, code)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSubmitPassword(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                    jstring password) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->backend == nullptr) return JNI_FALSE;
    return handle->backend->submitPassword(jstringToString(env, password)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeRegisterUser(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                  jstring firstName, jstring lastName) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->backend == nullptr) return JNI_FALSE;
    return handle->backend->registerUser(jstringToString(env, firstName),
                                         jstringToString(env, lastName))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSubmitEmail(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                 jstring email) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->backend == nullptr) return JNI_FALSE;
    return handle->backend->submitEmail(jstringToString(env, email)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSubmitEmailCode(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                     jstring code) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->backend == nullptr) return JNI_FALSE;
    return handle->backend->submitEmailCode(jstringToString(env, code)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeResendCode(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->backend == nullptr) return JNI_FALSE;
    return handle->backend->resendCode() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_nyxo_storage_NyxoCore_nativeRequestQrLogin(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->backend != nullptr) handle->backend->requestQrLogin();
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeQrLink(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("");
    std::shared_lock<std::shared_mutex> lock(handle->dataMu, std::try_to_lock);
    if (!lock.owns_lock() || handle->backend == nullptr) return env->NewStringUTF("");
    return env->NewStringUTF(handle->backend->qrLink().c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_com_nyxo_storage_NyxoCore_nativeLogOut(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr) {
    // Signing out destroys a local session: TDLib's authorization is revoked by
    // logOut() while the backend is still alive, so the call must happen before
    // any stop(). If the core is already stopped there is nothing left to sign
    // out of, and the next start() sees an unauthorized account.
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return;
    {
        // Stop local uploads before revoking the session so no queued segment
        // keeps working against an account that is being signed out. The
        // exclusive data lock waits for any in-flight provider operation to
        // finish before the engine pointer is cleared.
        std::lock_guard<std::mutex> lock(handle->mu);
        std::unique_lock<std::shared_mutex> dataLock(handle->dataMu);
        if (handle->engine) {
            handle->engine->stop();
            handle->engine.reset();
        }
    }
    std::shared_lock<std::shared_mutex> dataLock(handle->dataMu);
    if (handle->backend == nullptr) return;
    handle->backend->logOut();
    // Give TDLib a moment to send logOut and flush its database, otherwise the
    // caller can restart immediately and race the revocation, coming back with
    // the old session still authorized. TDLib reports authorizationStateClosed
    // (not Uninitialized, which this loop used to wait for) once the session is
    // torn down, so stop on Closed or as soon as the state leaves the closing
    // states; the old condition always burned the full five seconds.
    for (int i = 0; i < 100; ++i) {
        const auto state = handle->backend->authState();
        if (state == nyxo::telegram::AuthState::Closed ||
            state == nyxo::telegram::AuthState::Uninitialized ||
            state == nyxo::telegram::AuthState::WaitPhoneNumber ||
            state == nyxo::telegram::AuthState::Error) {
            break;
        }
        nyxo::platform::sleepMilliseconds(50);
    }
}

// ===========================================================================
// Encrypted index vault (cross-device restore, Telegram Saved Messages)
// ===========================================================================

// "accountId|authReady(0/1)|metadataVersion". Uses try_lock so the main-thread
// ticker never blocks behind a long vault upload/download; while another
// operation holds the lifecycle mutex the caller simply sees "not ready" and
// tries again on the next tick.
extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeVaultStatus(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("0|0|0");
    std::unique_lock<std::mutex> lock(handle->mu, std::try_to_lock);
    if (!lock.owns_lock()) return env->NewStringUTF("0|0|0");

    long long userId = 0;
    bool authReady = false;
    if (handle->backend != nullptr &&
        handle->backend->authState() == nyxo::telegram::AuthState::Ready) {
        authReady = true;
        userId = handle->backend->account().userId;
    }
    std::uint64_t version = 0;
    if (handle->store != nullptr) version = handle->store->mutationVersion();
    std::string out = std::to_string(userId);
    out += "|";
    out += authReady ? '1' : '0';
    out += "|";
    out += std::to_string(version);
    return env->NewStringUTF(out.c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeVaultBackup(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                 jstring passphrase) {
    EngineHandle* handle = fromHandle(ptr);
    auto fail = [env](const std::string& message) {
        return env->NewStringUTF(("ERROR||" + message).c_str());
    };
    if (handle == nullptr) return fail("The core is not running.");

    std::lock_guard<std::mutex> lock(handle->mu);
    if (handle->backend == nullptr || handle->store == nullptr || handle->engine == nullptr) {
        return fail("The storage engine is not running.");
    }
    if (handle->backend->authState() != nyxo::telegram::AuthState::Ready) {
        return fail("Sign in to Telegram before backing up the vault.");
    }
    const auto acct = handle->backend->account();
    if (acct.userId <= 0) return fail("Telegram did not report the signed-in account id yet.");

    std::string pass = jstringToString(env, passphrase);
    if (pass.size() < 8) {
        wipeString(pass);
        return fail("Use a vault passphrase with at least 8 characters.");
    }
    const auto result = nyxo::vault::backupToTelegram(
        *handle->backend, *handle->store, handle->key,
        static_cast<std::uint64_t>(acct.userId), pass,
        std::filesystem::path(handle->dataDir) / "vault-tmp");
    wipeString(pass);
    if (!result.ok) {
        return fail(result.error.empty() ? "Telegram rejected the vault backup." : result.error);
    }
    std::string message = "Encrypted vault backup saved to Telegram (" +
                          std::to_string(result.nodes) + " item(s), " +
                          std::to_string(result.deletedOld) + " older snapshot(s) removed).";
    if (!result.warnings.empty()) {
        message += " " + std::to_string(result.warnings.size()) + " warning(s): " +
                   result.warnings.front();
    }
    return env->NewStringUTF(("OK||" + message).c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeVaultRestore(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                  jstring passphrase, jobject keySink) {
    EngineHandle* handle = fromHandle(ptr);
    auto fail = [env](const std::string& message) {
        return env->NewStringUTF(("ERROR||" + message).c_str());
    };
    if (handle == nullptr) return fail("The core is not running.");

    std::lock_guard<std::mutex> lock(handle->mu);
    if (handle->backend == nullptr || handle->store == nullptr || handle->engine == nullptr) {
        return fail("The storage engine is not running.");
    }
    if (handle->backend->authState() != nyxo::telegram::AuthState::Ready) {
        return fail("Sign in to Telegram before restoring the vault.");
    }
    const auto acct = handle->backend->account();
    if (acct.userId <= 0) return fail("Telegram did not report the signed-in account id yet.");
    const std::uint64_t userId = static_cast<std::uint64_t>(acct.userId);

    std::string pass = jstringToString(env, passphrase);
    if (pass.empty()) return fail("Enter the vault passphrase you used when backing up, then try again.");
    auto opened = nyxo::vault::openLatestVault(*handle->backend, userId, pass);
    wipeString(pass);
    if (!opened.found) {
        opened.key.wipe();
        return fail(opened.error.empty()
                        ? "No vault backup was found in Saved Messages for this account."
                        : opened.error);
    }
    if (!opened.ok) {
        opened.key.wipe();
        return fail(opened.error.empty() ? "The vault backup could not be opened." : opened.error);
    }

    const bool keyDiffers = opened.key.bytes != handle->key.bytes;
    const std::size_t localNodes = handle->store->allNodes().size();
    if (keyDiffers && localNodes > 1) {
        opened.key.wipe();
        wipeString(opened.snapshotJson);
        return fail(
            "This device already has local files for this account encrypted with a different "
            "key. Restore on a fresh install instead, or keep this device's copy.");
    }

    std::string adoptedHex;
    if (keyDiffers) {
        adoptedHex = opened.key.toHex();
        // Persist the recovered key through Android Keystore (Kotlin sink)
        // before the native side adopts it, so the two can never diverge.
        bool persisted = false;
        if (keySink != nullptr) {
            jclass cls = env->GetObjectClass(keySink);
            jmethodID method =
                cls != nullptr ? env->GetMethodID(cls, "persistMasterKey", "(Ljava/lang/String;)Z")
                               : nullptr;
            if (method != nullptr) {
                jstring hex = env->NewStringUTF(adoptedHex.c_str());
                jboolean ok = env->CallBooleanMethod(keySink, method, hex);
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    ok = JNI_FALSE;
                }
                if (hex != nullptr) env->DeleteLocalRef(hex);
                persisted = ok == JNI_TRUE;
            }
            if (env->ExceptionCheck()) env->ExceptionClear();
            if (cls != nullptr) env->DeleteLocalRef(cls);
        }
        if (!persisted) {
            opened.key.wipe();
            wipeString(opened.snapshotJson);
            wipeString(adoptedHex);
            return fail("Could not save the restored master key in the Android Keystore.");
        }
    }

    // From here the engine/key may be replaced and the store written. Taking
    // the data gate exclusively waits for in-flight provider reads/writes and
    // holds off new ones until the swap and the restore transaction finish.
    // The lifecycle mutex (held for the whole function) already keeps
    // start/stop, scope switches and other vault calls out.
    std::unique_lock<std::shared_mutex> dataLock(handle->dataMu);
    if (keyDiffers) {
        if (handle->engine) {
            handle->engine->stop();
            handle->engine.reset();
        }
        handle->key.wipe();
        handle->key = opened.key;
        auto engine = std::make_unique<nyxo::storage::StorageEngine>(*handle->store, *handle->backend);
        nyxo::storage::EngineConfig cfg =
            makeEngineConfig(*handle, std::filesystem::path(handle->stagingDir), handle->key);
        std::string engError;
        if (!engine->start(cfg, &engError)) {
            // The recovered key is already saved in Android Keystore and stays
            // on the handle so the next start() opens the store with it. Tell
            // the user to restart rather than suggesting the restore failed
            // cleanly while the key has in fact changed.
            opened.key.wipe();
            wipeString(opened.snapshotJson);
            wipeString(adoptedHex);
            return fail("The restored key was saved, but the storage engine could not restart: " +
                        engError + " Restart NYXO to continue.");
        }
        installProgressListener(handle, *engine);
        handle->engine = std::move(engine);
    }
    opened.key.wipe();

    std::size_t restored = 0;
    bool hadLocalNodes = false;
    std::vector<std::string> warnings;
    std::string restoreError;
    const bool ok =
        nyxo::vault::restoreSnapshotJson(*handle->store, opened.snapshotJson, userId, &restored,
                                         &hadLocalNodes, &warnings, &restoreError);
    wipeString(opened.snapshotJson);
    if (!ok) {
        wipeString(adoptedHex);
        return fail(restoreError.empty() ? "The vault snapshot could not be restored." : restoreError);
    }
    std::string message = "Restored " + std::to_string(restored) +
                          " item(s) from the encrypted Telegram backup.";
    if (!warnings.empty()) {
        message += " " + std::to_string(warnings.size()) + " warning(s): " + warnings.front();
    }
    std::string out = "OK|" + adoptedHex + "|" + message;
    wipeString(adoptedHex);
    return env->NewStringUTF(out.c_str());
}

// ===========================================================================
// Volume / namespace
// ===========================================================================
extern "C" JNIEXPORT jlong JNICALL
Java_com_nyxo_storage_NyxoCore_nativeVirtualCapacity(JNIEnv* /*env*/, jobject /*thiz*/) {
    return static_cast<jlong>(kVirtualCapacity);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_nyxo_storage_NyxoCore_nativeCreateFile(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                jlong parentId, jstring name) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return -1;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return -1;
    std::string error;
    const std::int64_t id =
        handle->engine->createFile(parentId, jstringToString(env, name), &error);
    if (id < 0) {
        handle->setError(error);
    }
    return static_cast<jlong>(id);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_nyxo_storage_NyxoCore_nativeCreateDirectory(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                     jlong parentId, jstring name) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return -1;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return -1;
    std::string error;
    const std::int64_t id =
        handle->engine->createDirectory(parentId, jstringToString(env, name), &error);
    if (id < 0) {
        handle->setError(error);
    }
    return static_cast<jlong>(id);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeRemove(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                            jlong nodeId, jboolean recursive) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return JNI_FALSE;
    // The shared engine's remove() deletes a file or a whole directory subtree
    // (and rejects the root), so deleting a folder from a file manager removes
    // its children in one transaction instead of leaving them orphaned.
    (void)recursive;
    std::vector<std::string> warnings;
    std::string error;
    const bool ok = handle->engine->remove(nodeId, &warnings, &error);
    if (!ok) {
        handle->setError(error);
    } else if (!warnings.empty()) {
        std::string joined;
        for (const auto& warning : warnings) joined += warning + " ";
        handle->setError(joined);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

// True when `nodeId` lies anywhere below `parentId` in the metadata tree.
// DocumentsProvider.isChildDocument used to call stat() once per ancestor from
// Kotlin; one JNI call does the same walk without crossing the boundary at
// every step.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeIsChild(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr,
                                             jlong parentId, jlong nodeId) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->store == nullptr) return JNI_FALSE;
    if (parentId == nodeId) return JNI_FALSE;
    std::int64_t current = nodeId;
    for (int guard = 0; current != 0 && current != nyxo::metadata::kRootId && guard < 4096; ++guard) {
        const auto node = handle->store->node(current);
        if (!node) return JNI_FALSE;
        if (node->parentId == parentId) return JNI_TRUE;
        if (node->parentId == current) return JNI_FALSE;
        current = node->parentId;
    }
    return parentId == nyxo::metadata::kRootId ? JNI_TRUE : JNI_FALSE;
}

// Writes a chunk of bytes into a node. Returns the number of bytes accepted or
// -1 on failure. Kept small and synchronous: Kotlin streams a file in blocks so
// a large copy never holds the whole file in RAM on the phone.
extern "C" JNIEXPORT jint JNICALL
Java_com_nyxo_storage_NyxoCore_nativeWrite(JNIEnv* env, jobject /*thiz*/, jlong ptr, jlong nodeId,
                                           jlong offset, jbyteArray data, jint length) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr || data == nullptr) return -1;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return -1;
    if (length < 0 || length > env->GetArrayLength(data)) return -1;

    std::string error;
    if (length == 0) return 0;

    // Reuse the calling thread's scratch buffer instead of allocating a fresh
    // multi-megabyte vector (and a second copy through GetByteArrayElements) on
    // every streaming write. Thread-local storage is released when the provider
    // worker thread exits.
    static thread_local std::vector<std::byte> buffer;
    buffer.resize(static_cast<std::size_t>(length));
    env->GetByteArrayRegion(data, 0, length, reinterpret_cast<jbyte*>(buffer.data()));

    const bool ok = handle->engine->write(nodeId, static_cast<std::uint64_t>(offset),
                                          std::span<const std::byte>(buffer), &error);
    if (!ok) {
        handle->setError(error);
        return -1;
    }
    return length;
}

// Reads a chunk of a node into `out`. Returns the number of bytes read, or -1.
extern "C" JNIEXPORT jint JNICALL
Java_com_nyxo_storage_NyxoCore_nativeRead(JNIEnv* env, jobject /*thiz*/, jlong ptr, jlong nodeId,
                                          jlong offset, jbyteArray out, jint length) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr || out == nullptr) return -1;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return -1;
    if (length < 0 || length > env->GetArrayLength(out)) return -1;
    if (length == 0) return 0;

    static thread_local std::vector<std::byte> buffer;
    buffer.resize(static_cast<std::size_t>(length));
    const nyxo::storage::ReadResult result = handle->engine->read(
        nodeId, static_cast<std::uint64_t>(offset), std::span<std::byte>(buffer));
    if (!result.ok) {
        handle->setError(result.integrityFailure
                             ? "a block failed its integrity check: " + result.error
                             : result.error);
        return -1;
    }
    if (result.bytesRead > 0) {
        env->SetByteArrayRegion(out, 0, static_cast<jsize>(result.bytesRead),
                                reinterpret_cast<const jbyte*>(buffer.data()));
    }
    return static_cast<jint>(result.bytesRead);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSeal(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr,
                                          jlong nodeId) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return JNI_FALSE;
    std::string error;
    const bool ok = handle->engine->seal(nodeId, &error);
    if (!ok) {
        handle->setError(error);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeSetEndOfFile(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr,
                                                  jlong nodeId, jlong size) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return JNI_FALSE;
    std::string error;
    const bool ok = handle->engine->setEndOfFile(nodeId, static_cast<std::uint64_t>(size), &error);
    if (!ok) {
        handle->setError(error);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

// Truncates a node that is about to be replaced by a new copy, including one
// that is already Synced. Android opens "wt"/"w" for a create-or-truncate
// write, and a Synced node cannot be resized by setEndOfFile, so this is the
// only call that makes "save over an existing file" work from another app.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeTruncateForOverwrite(JNIEnv* /*env*/, jobject /*thiz*/,
                                                          jlong ptr, jlong nodeId, jlong size) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return JNI_FALSE;
    std::string error;
    const bool ok =
        handle->engine->truncateForOverwrite(nodeId, static_cast<std::uint64_t>(size), &error);
    if (!ok) handle->setError(error);
    return ok ? JNI_TRUE : JNI_FALSE;
}

// Blocks until every segment is confirmed by Telegram, so the UI can say
// "Saved" truthfully instead of guessing from a progress bar.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_nyxo_storage_NyxoCore_nativeWaitForSync(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr,
                                                 jlong nodeId, jlong timeoutMs) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return JNI_FALSE;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return JNI_FALSE;
    return handle->engine->waitForSync(nodeId, std::chrono::milliseconds(timeoutMs)) ? JNI_TRUE
                                                                                    : JNI_FALSE;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_nyxo_storage_NyxoCore_nativeRecover(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return -1;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return -1;
    std::string error;
    const std::size_t count = handle->engine->recover(&error);
    if (!error.empty()) {
        handle->setError(error);
    }
    return static_cast<jint>(count);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_nyxo_storage_NyxoCore_nativeRetryFailed(JNIEnv* /*env*/, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return -1;
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->engine == nullptr) return -1;
    std::string error;
    const std::size_t count = handle->engine->retryFailed(&error);
    if (!error.empty()) {
        handle->setError(error);
    }
    return static_cast<jint>(count);
}

// Returns "pendingBytes|syncedBytes|queuedSegments|activeUploads|cacheBytes|
// cacheHits|cacheMisses|uploadError" so one JNI call fills the whole status
// panel.
extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeStats(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("0|0|0|0|0|0|0|");
    // Runs on the UI ticker, so never wait behind a scope swap or restore;
    // the next tick reports the real values.
    std::shared_lock<std::shared_mutex> lock(handle->dataMu, std::try_to_lock);
    if (!lock.owns_lock() || handle->engine == nullptr) return env->NewStringUTF("0|0|0|0|0|0|0|");
    const nyxo::storage::EngineStats stats = handle->engine->stats();
    std::string text = std::to_string(stats.pendingBytes);
    text += "|" + std::to_string(stats.syncedBytes);
    text += "|" + std::to_string(stats.queuedSegments);
    text += "|" + std::to_string(stats.activeUploads);
    text += "|" + std::to_string(stats.cacheBytes);
    text += "|" + std::to_string(stats.cacheHits);
    text += "|" + std::to_string(stats.cacheMisses);
    text += "|" + stats.uploadError;
    return env->NewStringUTF(text.c_str());
}

// ===========================================================================
// Directory listing
//
// The metadata store exposes nodes through list(). To keep the JNI surface
// small, an entry is encoded as one line:
//   id \t parentId \t isDirectory \t state \t size \t modifiedAt \t name
// modifiedAt (unix milliseconds) lets the document provider report a stable
// COLUMN_LAST_MODIFIED; using the wall clock there made every query look like
// the file had just changed.
// ===========================================================================
extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeListDirectory(JNIEnv* env, jobject /*thiz*/, jlong ptr,
                                                   jlong parentId) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("");
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->store == nullptr) return env->NewStringUTF("");

    std::string out;
    const auto children = handle->store->children(parentId);
    for (const auto& node : children) {
        out += std::to_string(node.id);
        out += '\t';
        out += std::to_string(node.parentId);
        out += '\t';
        out += node.type == nyxo::metadata::NodeType::Directory ? '1' : '0';
        out += '\t';
        out += std::string(nyxo::metadata::toString(node.sync));
        out += '\t';
        out += std::to_string(node.size);
        out += '\t';
        out += std::to_string(node.modifiedAt > 0 ? node.modifiedAt : node.createdAt);
        out += '\t';
        out += node.name;
        out += '\n';
    }
    return env->NewStringUTF(out.c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeStat(JNIEnv* env, jobject /*thiz*/, jlong ptr, jlong nodeId) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("");
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);
    if (handle->store == nullptr) return env->NewStringUTF("");
    const auto node = handle->store->node(nodeId);
    if (!node.has_value()) return env->NewStringUTF("");
    std::string text = std::to_string(node->id);
    text += "|" + std::to_string(node->parentId);
    text += "|" + std::to_string(node->type == nyxo::metadata::NodeType::Directory ? 1 : 0);
    text += "|" + std::string(nyxo::metadata::toString(node->sync));
    text += "|" + std::to_string(node->size);
    text += "|" + std::to_string(node->modifiedAt > 0 ? node->modifiedAt : node->createdAt);
    text += "|" + node->name;
    return env->NewStringUTF(text.c_str());
}

// ===========================================================================
// Mount readiness
//
// The desktop app refuses to mount until WinFsp is present and the engine is
// running, and it says exactly what is missing. Android has no OS-level mount
// of an arbitrary filesystem, so "mount device" here creates the volume the
// app's own browser presents: an SD-card-like 1 PB store that other apps reach
// through the Storage Access Framework provider (see NyxoDocumentsProvider).
// This entry point answers the same question the desktop mount button asks:
// "is everything that mount needs actually running?".
// ===========================================================================
extern "C" JNIEXPORT jstring JNICALL
Java_com_nyxo_storage_NyxoCore_nativeMountReadiness(JNIEnv* env, jobject /*thiz*/, jlong ptr) {
    EngineHandle* handle = fromHandle(ptr);
    if (handle == nullptr) return env->NewStringUTF("error|The native core is missing.");
    std::shared_lock<std::shared_mutex> lock(handle->dataMu);

    if (handle->engine == nullptr) {
        return env->NewStringUTF(
            "not_running|The storage engine is not running yet, so there is nothing to mount.");
    }
    if (handle->backend == nullptr) {
        return env->NewStringUTF("not_running|Telegram is not running.");
    }
    if (handle->backend->authState() != nyxo::telegram::AuthState::Ready) {
        return env->NewStringUTF(
            "not_authorized|Connect Telegram before mounting the device.");
    }

    // A volume with no writable staging directory would accept a mount and then
    // fail on the first write, which is worse than refusing.
    std::error_code ec;
    const std::filesystem::path staging(handle->stagingDir);
    if (!std::filesystem::exists(staging, ec) || !std::filesystem::is_directory(staging, ec)) {
        return env->NewStringUTF(
            "not_ready|The staging directory is missing, so the volume cannot accept writes.");
    }
    std::filesystem::create_directories(staging, ec);
    if (ec) {
        return env->NewStringUTF(
            "not_ready|The staging directory is not writable, so the volume cannot accept writes.");
    }

    const nyxo::storage::EngineStats stats = handle->engine->stats();
    std::string report = "ready|";
    report += std::to_string(kVirtualCapacity);
    report += "|" + std::to_string(stats.syncedBytes);
    report += "|" + std::to_string(stats.pendingBytes);
    return env->NewStringUTF(report.c_str());
}
