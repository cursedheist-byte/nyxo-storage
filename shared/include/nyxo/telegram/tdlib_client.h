#pragma once
#include <memory>

#include "nyxo/telegram/backend.h"

namespace nyxo::telegram {

// Real TDLib adapter over the official tdjson C API (tdjson.dll, loaded at
// runtime). All network work happens inside TDLib; this class owns the client,
// one receiver thread, request/response routing and the auth state mirror.
class TdlibClient final : public TelegramBackend {
public:
    TdlibClient();
    ~TdlibClient() override;

    TdlibClient(const TdlibClient&) = delete;
    TdlibClient& operator=(const TdlibClient&) = delete;

    bool start(const BackendConfig& config, std::string* error) override;
    void stop() override;

    AuthState authState() const override;
    BackendStatus status() const override;
    AccountInfo account() const override;
    std::string lastError() const override;

    bool submitPhoneNumber(std::string_view phone) override;
    bool submitCode(std::string_view code) override;
    bool submitPassword(std::string_view password) override;
    bool registerUser(std::string_view firstName, std::string_view lastName) override;
    bool submitEmail(std::string_view email) override;
    bool submitEmailCode(std::string_view code) override;
    bool resendCode() override;
    void requestQrLogin() override;
    std::string qrLink() const override;
    void logOut() override;

    UploadResult uploadFile(const std::string& localPath, int priority,
                            const ProgressFn& onProgress,
                            std::string_view caption = {}) override;
    std::vector<SavedDocument> findSavedDocuments(std::string_view captionPrefix,
                                                   int limit) override;
    DownloadResult downloadRange(const std::string& fileId, std::int64_t offset,
                                 std::int64_t limit, int priority,
                                 const ProgressFn& onProgress) override;
    bool readFile(const std::string& fileId, std::int64_t offset, std::int64_t count,
                  std::string& out, std::string* error) override;
    RemoteFile fileInfo(const std::string& fileId) override;
    bool deleteRemote(std::int64_t chatId, std::int64_t messageId, std::string* error) override;

    // Default directory for the TDLib session and file cache.
    static std::string defaultDataRoot();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nyxo::telegram
