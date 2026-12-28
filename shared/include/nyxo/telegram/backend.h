#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "nyxo/telegram/auth.h"

namespace nyxo::telegram {

struct ApiCredentials {
    std::string apiId;
    std::string apiHash;
    bool valid() const noexcept { return !apiId.empty() && !apiHash.empty(); }
};

struct BackendConfig {
    ApiCredentials credentials;
    // TDLib session database. Contains the authorized session; restrict access.
    std::string databaseDirectory;
    // TDLib file cache (staged uploads + downloaded ranges).
    std::string filesDirectory;
    std::string logFile;  // empty = TDLib default stderr logging
    // Passphrase for TDLib's own session database (SQLiteCipher). When empty
    // TDLib stores its database unencrypted. nyxo_login/nyxo_ctl derive it from
    // the DPAPI-protected master key.
    std::string databaseEncryptionKey;
    int logVerbosity = 1;
    std::string applicationVersion = "0.1.0";
    std::string deviceModel = "NYXO STORAGE";
    std::string systemVersion = "Windows";
};

enum class ConnectionState : std::uint8_t {
    WaitingForNetwork = 0,
    Connecting,
    Updating,
    Ready,
    Disconnected,
};
std::string_view toString(ConnectionState state);

enum class BackendError : std::uint8_t {
    None = 0,
    NotAuthorized,
    NotConnected,
    NotFound,
    RateLimited,
    Unauthorized,
    Cancelled,
    Io,
    Remote,
    Timeout,
    Unavailable,  // DLL missing / TDLib could not be started
    Unknown,
};
std::string_view toString(BackendError error);

struct BackendStatus {
    ConnectionState connection = ConnectionState::Disconnected;
    BackendError error = BackendError::None;
    std::string message;
};

struct RemoteFile {
    std::string id;                 // TDLib file id as decimal string
    // Durable server-side file identifier (TDLib file.remote.id). "id" is local
    // to one TDLib session and is meaningless in another process; this is the
    // value that must be persisted to re-read a file later.
    std::string remoteId;
    std::int64_t size = 0;          // total remote size, 0 until known
    std::int64_t downloadedPrefix = 0;
    std::int64_t uploaded = 0;      // remote-side uploaded bytes (progress only)
    bool downloadComplete = false;
    bool valid() const noexcept { return !id.empty() || !remoteId.empty(); }
};

struct UploadResult {
    BackendError error = BackendError::NotFound;
    std::string message;
    RemoteFile file;
    std::int64_t chatId = 0;      // Saved Messages chat holding the file
    std::int64_t messageId = 0;   // message id in that chat
    // Telegram's own 429 "wait this long" hint, in seconds, as reported by
    // TDLib in error.parameters.retry_after. Zero means "no hint". Callers must
    // wait at least this long before trying again instead of guessing.
    std::int64_t retryAfterSeconds = 0;
    bool ok() const noexcept { return error == BackendError::None && file.valid(); }
};

struct DownloadResult {
    BackendError error = BackendError::NotFound;
    std::string message;
    RemoteFile file;
    std::int64_t retryAfterSeconds = 0;  // see UploadResult
    bool ok() const noexcept { return error == BackendError::None; }
};

struct AccountInfo {
    std::int64_t userId = 0;
    std::string displayName;
    std::string username;
    // Deliberately does not carry the phone number: not needed after login and
    // not something the UI or logs should be able to leak.
};

struct TransferProgress {
    std::string fileId;
    std::int64_t transferred = 0;
    std::int64_t total = 0;
};

// A document message in Saved Messages, as returned by the vault search.
// Used to locate the encrypted index snapshot that belongs to this account.
struct SavedDocument {
    std::int64_t chatId = 0;
    std::int64_t messageId = 0;
    std::string caption;
    RemoteFile file;
    std::int64_t date = 0;  // unix seconds, from Telegram
};

// The only boundary between the storage engine and Telegram. Production code
// uses TdlibClient (real TDLib); tests may substitute an in-memory double, and
// nothing else in the codebase talks to Telegram directly.
class TelegramBackend {
public:
    using ProgressFn = std::function<void(const TransferProgress&)>;

    virtual ~TelegramBackend() = default;

    // Starts TDLib and begins authorizing in the background. Returns false and
    // fills *error when TDLib cannot be loaded or configured.
    virtual bool start(const BackendConfig& config, std::string* error) = 0;
    virtual void stop() = 0;

    virtual AuthState authState() const = 0;
    virtual BackendStatus status() const = 0;
    virtual AccountInfo account() const = 0;
    virtual std::string lastError() const = 0;

    // Authorization submissions. Return false when the request is rejected
    // locally or by Telegram; the reason is available from lastError().
    virtual bool submitPhoneNumber(std::string_view phone) = 0;
    virtual bool submitCode(std::string_view code) = 0;
    virtual bool submitPassword(std::string_view password) = 0;
    // Only valid on authorizationStateWaitRegistration: creates the account for
    // a phone number that has never used Telegram.
    virtual bool registerUser(std::string_view firstName,
                              std::string_view lastName) = 0;
    // Only valid on authorizationStateWaitEmailAddress / WaitEmailCode.
    virtual bool submitEmail(std::string_view email) = 0;
    virtual bool submitEmailCode(std::string_view code) = 0;
    virtual bool resendCode() = 0;
    virtual void requestQrLogin() = 0;  // link becomes available via qrLink()
    virtual std::string qrLink() const = 0;
    virtual void logOut() = 0;

    // Uploads a local file to Saved Messages. Returns only after Telegram
    // confirms the message was sent; a pending upload is never reported as ok.
    // A non-empty caption is attached to the message (the vault uses a
    // searchable, non-secret tag there; file contents are always encrypted by
    // the engine or vault before they reach this layer).
    virtual UploadResult uploadFile(const std::string& localPath, int priority,
                                    const ProgressFn& onProgress,
                                    std::string_view caption = {}) = 0;

    // Lists document messages in Saved Messages whose caption starts with
    // captionPrefix, newest first. Used by the vault to find its snapshots.
    virtual std::vector<SavedDocument> findSavedDocuments(std::string_view captionPrefix,
                                                           int limit) = 0;

    // Ensures the file prefix up to offset+limit is present in TDLib's local
    // cache. offset and limit must be multiples of 4096 (see chunker.h).
    virtual DownloadResult downloadRange(const std::string& fileId, std::int64_t offset,
                                         std::int64_t limit, int priority,
                                         const ProgressFn& onProgress) = 0;

    // Reads bytes that lie inside the already downloaded prefix.
    virtual bool readFile(const std::string& fileId, std::int64_t offset, std::int64_t count,
                          std::string& out, std::string* error) = 0;

    virtual RemoteFile fileInfo(const std::string& fileId) = 0;

    // Remote-side deletion of the message that carries a file.
    virtual bool deleteRemote(std::int64_t chatId, std::int64_t messageId,
                              std::string* error) = 0;
};

}  // namespace nyxo::telegram
