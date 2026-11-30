#pragma once

#include "core/network/http.hpp"
#include "features/vkplay/domain/models.hpp"
#include "features/vkplay/infrastructure/vk_storage.hpp"
#include <functional>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace fog::vkplay {

enum class Host { Cloud, OAuth, OAuthExchange, BrowserCloud };
struct Request {
    Host host = Host::Cloud;
    std::string method = "GET", path, body, contentType = "application/json", accessToken;
    Query query;
};

class Transport {
public:
    virtual ~Transport() = default;
    virtual HttpResponse request(const Request&) = 0;
    virtual void cancel() noexcept = 0;
};
std::shared_ptr<Transport> makeTransport();

enum class AuthStage { None, Init, Verify, Exchange, Save, Refresh };
enum class ErrorReason { Other, VerificationStatus, ResponseJson, ResponseField, NumericField, TokenLifetime, Storage, Transport };

class ApiError final : public std::runtime_error {
public:
    ApiError(const char* message, long status = 0, int curlCode = 0,
            AuthStage stage = AuthStage::None, long responseStatus = 0, long osError = 0)
        : std::runtime_error(message), status_(status), curlCode_(curlCode), stage_(stage), responseStatus_(responseStatus), osError_(osError) {}
    long status() const noexcept { return status_; }
    long diagnosticStatus() const noexcept { return responseStatus_ ? responseStatus_ : status_; }
    int curlCode() const noexcept { return curlCode_; }
    long osError() const noexcept { return osError_; }
    AuthStage stage() const noexcept { return stage_; }
    ErrorReason reason() const noexcept {
        if (std::strcmp(what(), "VK Play sign-in verification failed") == 0) return ErrorReason::VerificationStatus;
        if (std::strcmp(what(), "Invalid VK Play response") == 0) return ErrorReason::ResponseJson;
        if (std::strcmp(what(), "Incomplete VK Play response") == 0 ||
            std::strcmp(what(), "Invalid VK Play response field") == 0 ||
            std::strcmp(what(), "Invalid VK Play response text") == 0 ||
            std::strcmp(what(), "Missing VK Play user identity") == 0 ||
            std::strcmp(what(), "Invalid VK Play user identity") == 0) return ErrorReason::ResponseField;
        if (std::strcmp(what(), "Invalid VK Play numeric field") == 0 ||
            std::strcmp(what(), "Invalid VK Play numeric range") == 0) return ErrorReason::NumericField;
        if (std::strcmp(what(), "Invalid VK Play token lifetime") == 0) return ErrorReason::TokenLifetime;
        if (std::strcmp(what(), "Cannot save VK Play state") == 0 ||
            std::strcmp(what(), "Cannot read VK Play saved state") == 0) return ErrorReason::Storage;
        if (std::strcmp(what(), "VK Play HTTPS request failed") == 0) return ErrorReason::Transport;
        return ErrorReason::Other;
    }
private:
    long status_;
    int curlCode_;
    AuthStage stage_;
    long responseStatus_;
    long osError_;
};

// All operations and snapshots share one serialized application worker.
// cancel() is the only operation permitted from another thread.
class Api {
public:
    using Clock = std::function<std::int64_t()>;
    explicit Api(const std::string& storagePath);
    Api(std::shared_ptr<Transport>, std::shared_ptr<StateStorage>, Clock = {});
    SessionState snapshot() const;
    bool restore();
    LoginChallenge beginLogin();
    bool pollLogin(const LoginChallenge&);
    void refresh();
    Page games(const std::string& search = {}, int page = 1, int pageSize = 16);
    Game game(int id);
    QueueState enqueue(int launcherId, const std::string& gameName);
    QueueState queue();
    LaunchResult launch(int launcherId, const std::string& gameName);
    void cancelQueue();
    void stopPending();
    void completeStopped(const PendingLaunch& expected);
    // Explicit recovery action after the user acknowledges that server sessions
    // may still need to be stopped through the official VK Play client.
    void forgetPending();
    void forget();
    void cancel() noexcept;
private:
    struct LoginTransaction {
        std::string challengeToken, oauthCode;
        std::int64_t expiresAtMs = 0;
        std::optional<Tokens> tokens;
    };
    HttpResponse authorized(Request request, bool* mutationMayHaveSucceeded = nullptr);
    void ensureAccess();
    void persist(const SavedState&);
    void load();
    std::shared_ptr<Transport> transport_;
    std::shared_ptr<StateStorage> storage_;
    Clock clock_;
    SavedState saved_;
    std::optional<LoginTransaction> login_;
    std::int64_t nextRefreshAttemptAtMs_ = 0;
    bool loaded_ = false, storageFailed_ = false;
};

}
