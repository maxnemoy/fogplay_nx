#include "features/vkplay/infrastructure/vk_api.hpp"
#include "core/constants/app_info.hpp"
#include "core/constants/resources.hpp"
#include "core/network/curl_runtime.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <random>
#include <set>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace fog::vkplay {
namespace {
using Json = nlohmann::json;
constexpr char clientId[] = "ggljghapocutrxffpcdvhbdiabmqustr";
constexpr std::size_t maximumBody = 8 * 1024 * 1024;

bool clean(const std::string& text, std::size_t limit, bool empty = false) {
    return (empty || !text.empty()) && text.size() <= limit &&
        std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

std::string encode(const std::string& text) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (const unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') result += static_cast<char>(c);
        else { result += '%'; result += hex[c >> 4]; result += hex[c & 15]; }
    }
    return result;
}

struct Body {
    std::string value;
    bool failed = false;
};

std::size_t receive(char* bytes, std::size_t size, std::size_t count, void* context) noexcept {
    auto& body = *static_cast<Body*>(context);
    if ((size && count > std::numeric_limits<std::size_t>::max() / size) ||
        size * count > maximumBody - body.value.size()) { body.failed = true; return 0; }
    try { body.value.append(bytes, size * count); }
    catch (...) { body.failed = true; return 0; }
    return size * count;
}

int progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept {
    return static_cast<std::atomic_bool*>(context)->load(std::memory_order_relaxed) ? 1 : 0;
}

void curlCheck(CURLcode result) {
    if (result != CURLE_OK) throw ApiError("VK Play HTTPS request failed", 0, static_cast<int>(result));
}

class CurlTransport final : public Transport {
public:
    CurlTransport() { detail::ensureCurlRuntime(); }
    void cancel() noexcept override { cancelled_.store(true, std::memory_order_relaxed); }
    HttpResponse request(const Request& request) override {
        if (cancelled_.load(std::memory_order_relaxed)) throw ApiError("VK Play request cancelled");
        if (request.path.empty() || request.path.front() != '/' || request.path.rfind("//", 0) == 0 ||
            request.path.find_first_of("?#\\") != std::string::npos || !clean(request.path, 1024) ||
            !clean(request.accessToken, 16384, true) || request.body.size() > 65536 ||
            (request.method != "GET" && request.method != "POST" && request.method != "DELETE"))
            throw ApiError("Invalid VK Play request");
        std::string url;
        switch (request.host) {
        case Host::Cloud: url = "https://api.cloud.vkplay.ru"; break;
        case Host::BrowserCloud: url = "https://userapi.cloud.vkplay.ru"; break;
        case Host::OAuth: url = "https://o2-ac.vkplay.ru"; break;
        case Host::OAuthExchange: url = "https://o2-ext-ac.vkplay.ru"; break;
        }
        url += request.path;
        for (const auto& field : request.query) {
            url += url.find('?') == std::string::npos ? '?' : '&';
            url += encode(field.first) + '=' + encode(field.second);
        }
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
        if (!handle) throw ApiError("Cannot initialize VK Play HTTPS");
        curl_slist* rawHeaders = nullptr;
        const auto append = [&rawHeaders](const std::string& header) {
            auto* added = curl_slist_append(rawHeaders, header.c_str());
            if (!added) throw ApiError("Cannot initialize VK Play headers");
            rawHeaders = added;
        };
        try {
            append("Accept: application/json");
            if (!request.body.empty()) {
                if (request.contentType != "application/json" && request.contentType != "application/x-www-form-urlencoded")
                    throw ApiError("Invalid VK Play request encoding");
                append("Content-Type: " + request.contentType);
            }
            if (!request.accessToken.empty()) append("access-token: " + request.accessToken);
        } catch (...) { curl_slist_free_all(rawHeaders); throw; }
        std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(rawHeaders, curl_slist_free_all);
        Body body;
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_URL, url.c_str()));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_HTTPHEADER, headers.get()));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_USERAGENT, constants::common::UserAgent));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_FOLLOWLOCATION, 0L));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_SSL_VERIFYPEER, 1L));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_SSL_VERIFYHOST, 2L));
#if LIBCURL_VERSION_NUM >= 0x075500
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_PROTOCOLS_STR, "https"));
#else
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_PROTOCOLS, CURLPROTO_HTTPS));
#endif
#ifdef __SWITCH__
        // Host-scoped trust anchors for native SSL's cross-signed HARICA chain.
        // Both roots are unchanged copies from that bundle; verification stays on.
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_CAINFO,
            request.host == Host::OAuth || request.host == Host::OAuthExchange ?
                constants::resources::VkPlayOAuthCertificateBundle : constants::resources::CertificateBundle));
#endif
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_CONNECTTIMEOUT_MS, 10000L));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_TIMEOUT_MS, 30000L));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_NOSIGNAL, 1L));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_NOPROGRESS, 0L));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_XFERINFOFUNCTION, progress));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_XFERINFODATA, &cancelled_));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_WRITEFUNCTION, receive));
        curlCheck(curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &body));
        if (request.method == "POST") {
            curlCheck(curl_easy_setopt(handle.get(), CURLOPT_POST, 1L));
            curlCheck(curl_easy_setopt(handle.get(), CURLOPT_POSTFIELDS, request.body.data()));
            curlCheck(curl_easy_setopt(handle.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size())));
        } else if (request.method == "DELETE") {
            curlCheck(curl_easy_setopt(handle.get(), CURLOPT_CUSTOMREQUEST, "DELETE"));
        }
        const auto result = curl_easy_perform(handle.get());
        if (body.failed) throw ApiError("VK Play response exceeds limits");
        if (result == CURLE_ABORTED_BY_CALLBACK) throw ApiError("VK Play request cancelled", 0, static_cast<int>(result));
        if (result != CURLE_OK) {
            long osError = 0;
            if (curl_easy_getinfo(handle.get(), CURLINFO_OS_ERRNO, &osError) != CURLE_OK) osError = 0;
            throw ApiError("VK Play HTTPS request failed", 0, static_cast<int>(result), AuthStage::None, 0, osError);
        }
        HttpResponse response;
        curlCheck(curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &response.status));
        response.body = std::move(body.value);
        return response;
    }
private:
    std::atomic_bool cancelled_{false};
};

void accepted(const HttpResponse& response) {
    if (response.status >= 200 && response.status < 300) return;
    if (response.status == 401) throw ApiError("VK Play sign-in expired", response.status);
    if (response.status == 402 || response.status == 403) throw ApiError("VK Play subscription or access is required", response.status);
    throw ApiError("VK Play server rejected the request", response.status);
}

Json responseObject(const HttpResponse& response) {
    if (response.body.size() > maximumBody) throw ApiError("VK Play response exceeds limits");
    auto data = Json::parse(response.body, nullptr, false);
    if (!data.is_object()) throw ApiError("Invalid VK Play response");
    return data;
}

Json object(const HttpResponse& response) {
    accepted(response);
    return responseObject(response);
}

std::string string(const Json& data, const char* name, std::size_t maximum = 2048, bool required = false, bool multiline = false) {
    const auto found = data.find(name);
    if (found == data.end() || found->is_null()) {
        if (required) throw ApiError("Incomplete VK Play response");
        return {};
    }
    if (!found->is_string()) throw ApiError("Invalid VK Play response field");
    auto result = found->get<std::string>();
    if (multiline) for (auto& c : result) if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    if (!clean(result, maximum, !required)) throw ApiError("Invalid VK Play response text");
    return result;
}

int integer(const Json& data, const char* name, int fallback = 0) {
    const auto found = data.find(name);
    if (found == data.end() || found->is_null()) return fallback;
    if (!found->is_number_integer()) throw ApiError("Invalid VK Play numeric field");
    const auto number = found->get<std::int64_t>();
    if (number < 0 || number > std::numeric_limits<int>::max()) throw ApiError("Invalid VK Play numeric range");
    return static_cast<int>(number);
}

bool boolean(const Json& data, const char* name, bool fallback = false) {
    const auto found = data.find(name);
    if (found == data.end() || found->is_null()) return fallback;
    if (found->is_boolean()) return found->get<bool>();
    if (*found == 0 || *found == "0") return false;
    if (*found == 1 || *found == "1") return true;
    throw ApiError("Invalid VK Play flag");
}

std::string identity(const Json& data, const char* name) {
    const auto found = data.find(name);
    if (found == data.end()) throw ApiError("Missing VK Play user identity");
    if (found->is_string()) return string(data, name, 128, true);
    if (found->is_number_unsigned()) return std::to_string(found->get<std::uint64_t>());
    if (found->is_number_integer() && found->get<std::int64_t>() > 0) return std::to_string(found->get<std::int64_t>());
    throw ApiError("Invalid VK Play user identity");
}

std::int64_t expiry(const Json& data, const char* field, std::int64_t now) {
    const auto seconds = integer(data, field);
    if (seconds <= 0 || now < 0 || now > std::numeric_limits<std::int64_t>::max() - std::int64_t(seconds) * 1000)
        throw ApiError("Invalid VK Play token lifetime");
    return now + std::int64_t(seconds) * 1000;
}

Game parseGame(const Json& data) {
    if (!data.is_object()) throw ApiError("Invalid VK Play game");
    Game game;
    game.id = integer(data, "id");
    if (game.id <= 0) throw ApiError("Missing VK Play game identity");
    game.name = string(data, "name", 2048, true);
    game.description = string(data, "short_descr", 16384, false, true);
    game.picture = string(data, "picture", 4096);
    if (!game.picture.empty() && game.picture.rfind("https://", 0) != 0) game.picture.clear();
    game.internalId = string(data, "gc_internal_id", 128);
    game.maintenance = boolean(data, "maintenance");
    game.supportsGamepad = boolean(data, "gamepad_support");
    const auto params = data.find("params");
    if (params != data.end() && params->is_object()) {
        game.webRtcAvailable = !boolean(*params, "is_unavailable_for_webrtc");
    }
    const auto launchers = data.find("game_launchers");
    if (launchers == data.end() || !launchers->is_array() || launchers->size() > 64)
        throw ApiError("Invalid VK Play launchers");
    std::set<int> ids;
    for (const auto& value : *launchers) {
        Launcher launcher{integer(value, "id"), string(value, "launcher", 512), string(value, "slug", 128), boolean(value, "maintenance")};
        if (launcher.id <= 0 || !ids.insert(launcher.id).second) throw ApiError("Invalid VK Play launcher identity");
        game.launchers.push_back(std::move(launcher));
    }
    return game;
}

QueueState parseQueue(const Json& data) {
    QueueState queue;
    queue.status = string(data, "status", 128);
    queue.position = integer(data, "number");
    queue.savingLauncherId = integer(data, "game_launcher_id");
    queue.errorCode = integer(data, "error_code");
    queue.message = string(data, "error_text", 4096);
    if (queue.status == "allowed") queue.state = QueueStatus::Ready;
    else if (queue.status == "canceled" || queue.status == "finished") queue.state = QueueStatus::Empty;
    else if (queue.errorCode != 0) queue.state = QueueStatus::Failed;
    else queue.state = QueueStatus::Waiting;
    return queue;
}

Request cloud(const std::string& method, const std::string& path, const Json& body = nullptr) {
    Request request;
    request.method = method;
    request.path = path;
    if (!body.is_null()) request.body = body.dump();
    return request;
}

std::string launcherPath(int launcherId, const char* action) {
    if (launcherId <= 0) throw ApiError("Invalid VK Play launcher");
    return "/api/game_launchers/" + std::to_string(launcherId) + '/' + action + '/';
}

std::string deviceId() {
    std::array<unsigned char, 16> bytes{};
#ifdef __SWITCH__
    randomGet(bytes.data(), bytes.size());
#else
    std::random_device entropy;
    for (auto& byte : bytes) byte = static_cast<unsigned char>(entropy());
#endif
    bytes[6] = static_cast<unsigned char>((bytes[6] & 15) | 64);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 63) | 128);
    constexpr char hex[] = "0123456789abcdef";
    std::string id;
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        if (index == 4 || index == 6 || index == 8 || index == 10) id += '-';
        id += hex[bytes[index] >> 4];
        id += hex[bytes[index] & 15];
    }
    return id;
}
}

std::shared_ptr<Transport> makeTransport() { return std::make_shared<CurlTransport>(); }

Api::Api(const std::string& storagePath) : Api(makeTransport(), makeStateStorage(storagePath)) {}

Api::Api(std::shared_ptr<Transport> transport, std::shared_ptr<StateStorage> storage, Clock clock)
    : transport_(std::move(transport)), storage_(std::move(storage)), clock_(std::move(clock)) {
    if (!transport_ || !storage_) throw std::invalid_argument("VK Play dependencies are required");
    if (!clock_) clock_ = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    };
}

void Api::load() {
    if (loaded_) return;
    try {
        const auto state = storage_->load();
        if (state && !validSavedState(*state)) throw ApiError("Invalid VK Play saved state");
        saved_ = state.value_or(SavedState{});
    } catch (...) {
        storageFailed_ = true;
        throw ApiError("Cannot read VK Play saved state");
    }
    if (saved_.deviceId.empty()) {
        auto next = saved_;
        next.deviceId = deviceId();
        persist(next);
    }
    storageFailed_ = false;
    loaded_ = true;
}

void Api::persist(const SavedState& state) {
    try { storage_->save(state); }
    catch (...) { storageFailed_ = true; throw ApiError("Cannot save VK Play state"); }
    saved_ = state;
    storageFailed_ = false;
}

SessionState Api::snapshot() const {
    return {saved_.tokens.has_value(), storageFailed_, saved_.tokens ? saved_.tokens->userId : std::string{}, saved_.pending,
        saved_.tokens ? saved_.tokens->accessExpiresAtMs : 0, saved_.tokens ? saved_.tokens->refreshExpiresAtMs : 0};
}

bool Api::restore() {
    load();
    if (!saved_.tokens) return false;
    const auto profile = object(authorized(cloud("GET", "/api/users/me/")));
    const auto session = profile.find("session");
    if (session != profile.end() && session->is_object() && session->contains("user_id") &&
        identity(*session, "user_id") != saved_.tokens->userId)
        throw ApiError("VK Play saved account does not match the signed-in user");
    return true;
}

LoginChallenge Api::beginLogin() {
    login_.reset();
    auto stage = AuthStage::Init;
    long status = 0;
    try {
        load();
        const auto response = transport_->request(cloud("POST", "/tvauth/forward/init", {{"target", saved_.deviceId}}));
        status = response.status;
        const auto data = object(response);
        LoginChallenge challenge;
        challenge.code = string(data, "code", 128, true);
        challenge.token = string(data, "token", 16384, true);
        challenge.url = "https://cloud.vkplay.ru/tv?code=" + encode(challenge.code);
        challenge.expiresAtMs = clock_() + 1800000;
        login_ = LoginTransaction{challenge.token, {}, challenge.expiresAtMs, {}};
        return challenge;
    } catch (const ApiError& error) {
        throw ApiError(error.what(), error.status(), error.curlCode(), stage, status, error.osError());
    }
}

bool Api::pollLogin(const LoginChallenge& challenge) {
    auto stage = AuthStage::Verify;
    long status = 0;
    try {
        load();
        if (!login_ || challenge.token != login_->challengeToken ||
            challenge.expiresAtMs != login_->expiresAtMs)
            throw ApiError("VK Play sign-in challenge is no longer active");
        if (clock_() >= login_->expiresAtMs || !clean(challenge.token, 16384)) {
            login_.reset();
            throw ApiError("VK Play sign-in code expired");
        }
        if (login_->oauthCode.empty()) {
            const auto response = transport_->request(cloud("POST", "/tvauth/forward/verify", {{"token", challenge.token}}));
            status = response.status;
            if (response.status == 400) {
                const auto pending = responseObject(response);
                if (string(pending, "status", 128) == "fail" && string(pending, "error", 512) == "token not verified") return false;
            }
            const auto data = object(response);
            if (string(data, "status", 128) != "ok") throw ApiError("VK Play sign-in verification failed", response.status);
            login_->oauthCode = string(data, "oauth2_code", 16384, true);
        }
        if (!login_->tokens) {
            // TV verification consumes its code. Resume the exchange after a
            // transport failure instead of submitting verification again.
            stage = AuthStage::Exchange;
            status = 0;
            auto request = cloud("POST", "/api/v3/pub/oauth2/token", {{"client_id", clientId}, {"code", login_->oauthCode}});
            request.host = Host::OAuthExchange;
            const auto exchangeResponse = transport_->request(request);
            status = exchangeResponse.status;
            const auto tokens = object(exchangeResponse);
            login_->tokens = Tokens{identity(tokens, "user_id"), string(tokens, "access_token", 16384, true),
                string(tokens, "refresh_token", 16384, true), expiry(tokens, "access_token_expires_in", clock_()),
                expiry(tokens, "refresh_token_expires_in", clock_())};
        }
        stage = AuthStage::Save;
        if (saved_.pending && saved_.pending->userId != login_->tokens->userId)
            throw ApiError("Sign in to the VK Play account with the pending session");
        auto next = saved_;
        next.tokens = login_->tokens;
        persist(next);
        login_.reset();
        return true;
    } catch (const ApiError& error) {
        throw ApiError(error.what(), error.status(), error.curlCode(), stage, status, error.osError());
    }
}

void Api::refresh() {
    auto stage = AuthStage::Refresh;
    long status = 0;
    try {
        load();
        if (!saved_.tokens || saved_.tokens->refreshExpiresAtMs <= clock_()) throw ApiError("VK Play sign-in expired", 401);
        Request request;
        request.host = Host::OAuth;
        request.method = "POST";
        request.path = "/token";
        request.contentType = "application/x-www-form-urlencoded";
        request.body = "client_id=" + std::string(clientId) + "&refresh_token=" + encode(saved_.tokens->refreshToken) + "&grant_type=refresh_token";
        const auto response = transport_->request(request);
        status = response.status;
        const auto data = object(response);
        auto next = saved_;
        next.tokens->accessToken = string(data, "access_token", 16384, true);
        next.tokens->accessExpiresAtMs = expiry(data, "expires_in", clock_());
        stage = AuthStage::Save;
        persist(next);
        nextRefreshAttemptAtMs_ = 0;
    } catch (const ApiError& error) {
        throw ApiError(error.what(), error.status(), error.curlCode(), stage, status, error.osError());
    }
}

void Api::ensureAccess() {
    load();
    if (!saved_.tokens) throw ApiError("Sign in to VK Play", 401);
    const auto now = clock_();
    if (saved_.tokens->accessExpiresAtMs - now > 300000) return;
    if (saved_.tokens->accessExpiresAtMs > now && now < nextRefreshAttemptAtMs_) return;
    if (saved_.tokens->refreshExpiresAtMs > now) {
        try { refresh(); }
        catch (...) {
            // An OAuth outage must not prevent stopping a session with an
            // access token that is still valid. An actual API 401 still forces
            // refresh in authorized() and propagates any failure.
            if (saved_.tokens->accessExpiresAtMs <= clock_()) throw;
            nextRefreshAttemptAtMs_ = clock_() + 60000;
        }
        return;
    }
    if (saved_.tokens->accessExpiresAtMs <= now) throw ApiError("VK Play sign-in expired", 401);
}

HttpResponse Api::authorized(Request request, bool* mutationMayHaveSucceeded) {
    if (mutationMayHaveSucceeded) *mutationMayHaveSucceeded = false;
    ensureAccess();
    request.accessToken = saved_.tokens->accessToken;
    if (mutationMayHaveSucceeded) *mutationMayHaveSucceeded = true;
    auto response = transport_->request(request);
    // A received 401 proves that this operation was rejected. Transport errors
    // and ambiguous launch responses are never automatically submitted again.
    if (response.status == 401) {
        if (mutationMayHaveSucceeded) *mutationMayHaveSucceeded = false;
        refresh();
        request.accessToken = saved_.tokens->accessToken;
        if (mutationMayHaveSucceeded) *mutationMayHaveSucceeded = true;
        response = transport_->request(request);
    }
    return response;
}

Page Api::games(const std::string& search, int pageNumber, int pageSize) {
    if (!clean(search, 512, true) || pageNumber < 1 || pageSize < 1 || pageSize > 64) throw ApiError("Invalid VK Play catalog query");
    auto request = cloud("GET", "/api/games/");
    request.query = {{"page", std::to_string(pageNumber)}, {"page_size", std::to_string(pageSize)}, {"o", "-priority"}};
    if (!search.empty()) request.query.emplace_back("search", search);
    const auto data = object(transport_->request(request));
    const auto found = data.find("results");
    if (found == data.end() || !found->is_array() || found->size() > static_cast<std::size_t>(pageSize)) throw ApiError("Invalid VK Play catalog page");
    Page page;
    page.page = pageNumber;
    page.pageSize = pageSize;
    if (!data.contains("count") || data.at("count").is_null()) throw ApiError("Missing VK Play catalog count");
    page.count = static_cast<std::size_t>(integer(data, "count"));
    if (page.count < found->size()) throw ApiError("Invalid VK Play catalog count");
    std::set<int> ids;
    for (const auto& item : *found) {
        try {
            auto game = parseGame(item);
            if (!ids.insert(game.id).second) throw ApiError("Duplicate VK Play game");
            page.items.push_back(std::move(game));
        } catch (const ApiError&) {
            ++page.skippedItems;
        }
    }
    page.hasNext = std::uint64_t(pageNumber) * static_cast<unsigned>(pageSize) < page.count;
    return page;
}

Game Api::game(int id) {
    if (id <= 0) throw ApiError("Invalid VK Play game");
    return parseGame(object(transport_->request(cloud("GET", "/api/games/single/" + std::to_string(id)))));
}

QueueState Api::enqueue(int launcherId, const std::string& gameName) {
    const auto path = launcherPath(launcherId, "queue");
    ensureAccess();
    if (saved_.pending) throw ApiError("Resolve the pending VK Play session first");
    if (!clean(gameName, 2048, true)) throw ApiError("Invalid VK Play game title");
    auto next = saved_;
    next.pending = PendingLaunch{launcherId, saved_.tokens->userId, gameName, LaunchPhase::Queued};
    persist(next);
    bool mutationMayHaveSucceeded = false;
    HttpResponse response;
    try {
        response = authorized(cloud("POST", path, {{"device_name", "Nintendo Switch"}}), &mutationMayHaveSucceeded);
    } catch (...) {
        if (!mutationMayHaveSucceeded) {
            next = saved_;
            next.pending.reset();
            persist(next);
        }
        throw;
    }
    // A definitive client/access rejection cannot have created this queue.
    // Timeout/rate-limit and server failures remain ambiguous and keep the
    // journal, as do invalid successful responses.
    if (response.status >= 400 && response.status < 500 &&
        response.status != 408 && response.status != 409 && response.status != 425 && response.status != 429) {
        next = saved_;
        next.pending.reset();
        persist(next);
    }
    return parseQueue(object(response));
}

QueueState Api::queue() {
    load();
    if (!saved_.pending) return {QueueStatus::Empty, "finished", {}, 0, 0, 0};
    return parseQueue(object(authorized(cloud("GET", "/api/queue/"))));
}

LaunchResult Api::launch(int launcherId, const std::string& gameName) {
    ensureAccess();
    if (!saved_.pending || saved_.pending->launcherId != launcherId ||
        saved_.pending->userId != saved_.tokens->userId || saved_.pending->phase != LaunchPhase::Queued)
        throw ApiError("VK Play launch requires its queued request");
    auto next = saved_;
    next.pending->phase = LaunchPhase::Launching;
    if (clean(gameName, 2048, true)) next.pending->gameName = gameName;
    persist(next);
    auto request = cloud("POST", launcherPath(launcherId, "run"), {{"type", "webrtc_client"}});
    request.host = Host::BrowserCloud;
    const auto data = object(authorized(std::move(request)));
    const auto url = string(data, "play_url", 32768, true);
    next = saved_;
    next.pending->phase = LaunchPhase::Running;
    persist(next);
    return {url, launcherId};
}

void Api::cancelQueue() {
    load();
    if (!saved_.pending) return;
    if (saved_.pending->phase != LaunchPhase::Queued) throw ApiError("VK Play session requires stop");
    ensureAccess();
    if (saved_.pending->userId != saved_.tokens->userId) throw ApiError("VK Play session belongs to another account");
    const auto current = queue();
    if (current.state != QueueStatus::Empty) {
        // Explicit cancellation removes the authenticated account's queue.
        // Previous-game saving metadata grants no permission to kill that session.
        accepted(authorized(cloud("DELETE", "/api/queue/delete/")));
    }
    auto next = saved_;
    next.pending.reset();
    persist(next);
}

void Api::stopPending() {
    load();
    if (!saved_.pending) return;
    if (saved_.pending->phase == LaunchPhase::Queued) { cancelQueue(); return; }
    ensureAccess();
    if (saved_.pending->userId != saved_.tokens->userId) throw ApiError("VK Play session belongs to another account");
    const auto launcherId = saved_.pending->launcherId;
    auto request = cloud("POST", launcherPath(launcherId, "force_kill_sessions"));
    request.host = Host::BrowserCloud;
    request.path.pop_back(); // The browser stop route has no trailing slash.
    const auto response = authorized(std::move(request));
    if (response.status == 404 && saved_.pending->phase == LaunchPhase::Running) {
        auto inspection = cloud("GET", "/api/game_sessions/active");
        inspection.host = Host::BrowserCloud;
        const auto active = authorized(std::move(inspection));
        if (active.status != 200 || !object(active).empty())
            throw ApiError("VK Play session termination is unconfirmed", active.status);
    } else accepted(response);
    auto next = saved_;
    next.pending.reset();
    persist(next);
}

void Api::completeStopped(const PendingLaunch& expected) {
    load();
    if (expected.phase != LaunchPhase::Running || expected.launcherId <= 0 || expected.userId.empty())
        throw ApiError("Invalid VK Play stopped session receipt");
    if (!saved_.pending) return;
    const auto& pending = *saved_.pending;
    if (pending.launcherId != expected.launcherId || pending.userId != expected.userId ||
        pending.phase != expected.phase || pending.gameName != expected.gameName)
        throw ApiError("VK Play stopped session receipt does not match pending session");
    auto next = saved_;
    next.pending.reset();
    persist(next);
}

void Api::forget() {
    load();
    if (saved_.pending) throw ApiError("Resolve the pending VK Play session before signing out");
    auto next = saved_;
    next.tokens.reset();
    persist(next);
}

void Api::forgetPending() {
    // This is the explicit escape hatch for a stale marker or unreadable file.
    // Loading readable state retains its credentials and stable device id.
    // Replacing unreadable state is permitted only by this recovery action.
    if (!loaded_) {
        try { load(); }
        catch (...) {
            saved_ = {};
            saved_.deviceId = deviceId();
        }
    }
    auto next = saved_;
    next.pending.reset();
    persist(next);
    loaded_ = true;
}

void Api::cancel() noexcept { transport_->cancel(); }
}
