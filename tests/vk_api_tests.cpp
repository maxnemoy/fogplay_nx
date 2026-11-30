#include "features/vkplay/infrastructure/vk_api.hpp"
#include <nlohmann/json.hpp>
#include <cassert>
#include <deque>
#include <fstream>
#include <iostream>
#include <unistd.h>

using namespace fog::vkplay;
using Json = nlohmann::json;

namespace {
constexpr std::int64_t now = 1700000000000;
class MemoryStorage final : public StateStorage {
public:
    std::optional<SavedState> state;
    bool fail = false;
    bool loadFailure = false;
    int writes = 0;
    std::optional<SavedState> load() override {
        if (loadFailure) throw std::runtime_error("read failed");
        return state;
    }
    void save(const SavedState& value) override {
        if (fail) throw std::runtime_error("disk full");
        state = value;
        ++writes;
    }
};

class FakeTransport final : public Transport {
public:
    std::deque<fog::HttpResponse> responses;
    std::vector<Request> requests;
    std::function<void(const Request&)> inspect;
    bool failed = false, cancelled = false;
    fog::HttpResponse request(const Request& value) override {
        if (inspect) inspect(value);
        requests.push_back(value);
        if (failed) throw std::runtime_error("network failure");
        assert(!responses.empty());
        auto response = responses.front();
        responses.pop_front();
        return response;
    }
    void cancel() noexcept override { cancelled = true; }
    void reply(Json value, long status = 200) { responses.push_back({status, value.dump()}); }
};

struct Fixture {
    std::shared_ptr<FakeTransport> transport = std::make_shared<FakeTransport>();
    std::shared_ptr<MemoryStorage> storage = std::make_shared<MemoryStorage>();
    Api api{transport, storage, [] { return now; }};
    Fixture() {
        storage->state = SavedState{"stable-device", Tokens{"123", "old-access", "old-refresh", now + 3600000, now + 86400000}, {}};
    }
    void restore() {
        transport->reply(Json::object());
        assert(api.restore());
    }
};

template<typename Action> void rejects(Action action) {
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    assert(rejected);
}

Json game(int id = 229) {
    return {{"id", id}, {"name", "Steam"}, {"gc_internal_id", "0.2002443"},
        {"short_descr", "first line\nsecond line"}, {"picture", "https://vkplay.ru/image.jpeg"},
        {"game_launchers", Json::array({{{"id", 237}, {"launcher", "Steam"}, {"slug", "steam"}, {"maintenance", false}}})},
        {"maintenance", false}, {"gamepad_support", true}};
}

void localStopReceiptCompletion() {
    Fixture fixture;
    const PendingLaunch expected{237,"123","Steam",LaunchPhase::Running};
    fixture.storage->state->pending=expected;
    fixture.restore();
    const auto requests=fixture.transport->requests.size();
    for (const auto& mismatch : {PendingLaunch{238,"123","Steam",LaunchPhase::Running},
            PendingLaunch{237,"other","Steam",LaunchPhase::Running},
            PendingLaunch{237,"123","Steam",LaunchPhase::Launching}}) {
        rejects([&] {fixture.api.completeStopped(mismatch);});
        assert(fixture.api.snapshot().pending);
    }
    fixture.storage->fail=true;
    rejects([&] {fixture.api.completeStopped(expected);});
    assert(fixture.api.snapshot().pending&&fixture.storage->state->pending);
    fixture.storage->fail=false;
    fixture.api.completeStopped(expected);
    fixture.api.completeStopped(expected);
    assert(!fixture.api.snapshot().pending&&!fixture.storage->state->pending);
    assert(fixture.transport->requests.size()==requests);
}

void catalog() {
    Fixture fixture;
    fixture.transport->reply({{"results", Json::array({game()})}, {"count", 351}});
    const auto page = fixture.api.games("a & б", 2, 16);
    assert(page.page == 2 && page.pageSize == 16 && page.count == 351 && page.hasNext);
    assert(page.items.front().launchers.front().id == 237);
    assert(page.items.front().description == "first line second line");
    assert(fixture.transport->requests.front().query.back().second == "a & б");
    assert(fixture.transport->requests.front().accessToken.empty());
    fixture.transport->reply(game());
    assert(fixture.api.game(229).internalId == "0.2002443");
    assert(fixture.transport->requests.back().path == "/api/games/single/229");
    fixture.transport->reply({{"results", Json::array({game(), game()})}, {"count", 2}});
    const auto duplicate = fixture.api.games();
    assert(duplicate.items.size() == 1 && duplicate.skippedItems == 1);
    fixture.transport->reply({{"results", Json::array({game()})}, {"count", -1}});
    rejects([&] { fixture.api.games(); });
    rejects([&] { fixture.api.games("", 0); });
    rejects([&] { fixture.api.games("", 1, 65); });
    rejects([&] { fixture.api.game(0); });
}

void tolerantCatalog() {
    Fixture fixture;
    auto numericFlags = game(1);
    numericFlags["gamepad_support"] = 1;
    numericFlags["params"] = {{"is_unavailable_for_webrtc", 1}};
    auto stringFlags = game(2);
    stringFlags["gamepad_support"] = "0";
    stringFlags["params"] = {{"is_unavailable_for_webrtc", "1"}};
    auto badName = game(3);
    badName["name"] = "bad\nname";
    auto badLauncher = game(4);
    badLauncher["game_launchers"][0]["id"] = nullptr;
    auto longPicture = game(5);
    longPicture["picture"] = std::string(4097, 'x');
    fixture.transport->reply({{"results", Json::array({numericFlags, stringFlags, badName, badLauncher, longPicture, "invalid"})}, {"count", 65}});
    const auto page = fixture.api.games("", 1, 64);
    assert(page.items.size() == 2 && page.skippedItems == 4 && page.hasNext && page.count == 65);
    assert(page.items[0].supportsGamepad && !page.items[0].webRtcAvailable);
    assert(!page.items[1].supportsGamepad && !page.items[1].webRtcAvailable);
    fixture.transport->reply({{"results", Json::object()}, {"count", 1}});
    rejects([&] { fixture.api.games(); });
    fixture.transport->reply({{"results", Json::array({game()})}});
    rejects([&] { fixture.api.games(); });
}

void loginAndRefresh() {
    Fixture fixture;
    fixture.storage->state = SavedState{"stable-device", {}, {}};
    fixture.transport->reply({{"status", "ok"}, {"code", "AB CD"}, {"token", "poll-secret"}});
    const auto challenge = fixture.api.beginLogin();
    assert(challenge.url == "https://cloud.vkplay.ru/tv?code=AB%20CD");
    assert(challenge.expiresAtMs == now + 1800000);
    assert(Json::parse(fixture.transport->requests.back().body).at("target") == "stable-device");
    fixture.transport->reply({{"status", "pending"}});
    bool terminalVerificationError = false;
    try { fixture.api.pollLogin(challenge); }
    catch (const ApiError& error) { terminalVerificationError = error.status() == 200; }
    assert(terminalVerificationError);
    fixture.transport->reply({{"status", "ok"}});
    rejects([&] { fixture.api.pollLogin(challenge); });
    fixture.transport->reply({{"status", "fail"}, {"error", "token not verified"}}, 400);
    assert(!fixture.api.pollLogin(challenge));
    fixture.transport->reply({{"status", "fail"}, {"error", "invalid token"}}, 400);
    rejects([&] { fixture.api.pollLogin(challenge); });
    fixture.transport->reply({{"status", "ok"}, {"oauth2_code", "auth-code"}});
    fixture.transport->reply({{"user_id", 123}, {"access_token", "access"}, {"refresh_token", "refresh & value"},
        {"access_token_expires_in", 3600}, {"refresh_token_expires_in", 86400}});
    assert(fixture.api.pollLogin(challenge));
    assert(fixture.transport->requests.back().host == Host::OAuthExchange);
    assert(fixture.api.snapshot().accessExpiresAtMs == now + 3600000);
    fixture.transport->reply({{"access_token", "new"}, {"expires_in", 1800}});
    fixture.api.refresh();
    assert(fixture.storage->state->tokens->refreshToken == "refresh & value");
    assert(fixture.storage->state->tokens->accessToken == "new");
    assert(fixture.transport->requests.back().body.find("refresh_token=refresh%20%26%20value") != std::string::npos);
    assert(fixture.transport->requests.back().contentType == "application/x-www-form-urlencoded");
    fixture.transport->failed = true;
    rejects([&] { fixture.api.refresh(); });
    assert(fixture.storage->state->tokens->accessToken == "new");
    assert(fixture.storage->state->tokens->refreshToken == "refresh & value");
}


void loginErrorDiagnostics() {
    assert(ApiError("private-token-and-url").reason() == ErrorReason::Other);
    assert(ApiError("VK Play sign-in verification failed").reason() == ErrorReason::VerificationStatus);
    assert(ApiError("Incomplete VK Play response").reason() == ErrorReason::ResponseField);
    for (const auto expectedStage : {AuthStage::Verify, AuthStage::Exchange, AuthStage::Save}) {
        Fixture fixture;
        fixture.storage->state = SavedState{"stable-device", {}, {}};
        fixture.transport->reply({{"code", "private-code"}, {"token", "private-poll"}});
        const auto challenge = fixture.api.beginLogin();
        if (expectedStage == AuthStage::Verify) {
            fixture.transport->reply(Json::object(), 503);
        } else {
            fixture.transport->reply({{"status", "ok"}, {"oauth2_code", "private-oauth"}});
            if (expectedStage == AuthStage::Exchange) fixture.transport->reply(Json::object(), 403);
            else {
                fixture.transport->reply({{"user_id", 123}, {"access_token", "private-access"}, {"refresh_token", "private-refresh"},
                    {"access_token_expires_in", 3600}, {"refresh_token_expires_in", 86400}});
                fixture.storage->fail = true;
            }
        }
        bool failed = false;
        try { fixture.api.pollLogin(challenge); }
        catch (const ApiError& error) {
            failed = true;
            assert(error.stage() == expectedStage);
            assert(error.status() == (expectedStage == AuthStage::Verify ? 503 : expectedStage == AuthStage::Exchange ? 403 : 0));
            assert(error.diagnosticStatus() == (expectedStage == AuthStage::Verify ? 503 : expectedStage == AuthStage::Exchange ? 403 : 200));
            assert(error.curlCode() == 0);
            if(expectedStage == AuthStage::Save)assert(error.reason() == ErrorReason::Storage);
        }
        assert(failed);
    }
    Fixture fixture;
    fixture.transport->reply({{"code", "code"}, {"token", "poll"}});
    const auto challenge = fixture.api.beginLogin();
    fixture.transport->inspect = [](const Request&) { throw ApiError("HTTPS failure", 0, 7, AuthStage::None, 0, 24); };
    try { fixture.api.pollLogin(challenge); assert(false); }
    catch (const ApiError& error) { assert(error.stage() == AuthStage::Verify && error.curlCode() == 7 && error.status() == 0 && error.osError() == 24); }
}


void resumedLoginTransaction() {
    Fixture fixture;
    fixture.storage->state = SavedState{"stable-device", {}, {}};
    fixture.transport->reply({{"code", "first"}, {"token", "first-poll"}});
    const auto challenge = fixture.api.beginLogin();
    fixture.transport->reply({{"status", "ok"}, {"oauth2_code", "consumed-tv-code"}});
    fixture.transport->inspect = [](const Request& request) {
        if (request.host == Host::OAuthExchange) throw ApiError("VK Play HTTPS request failed", 0, 60);
    };
    try { fixture.api.pollLogin(challenge); assert(false); }
    catch (const ApiError& error) { assert(error.stage() == AuthStage::Exchange && error.curlCode() == 60); }
    fixture.transport->inspect = {};
    const auto requestCount = fixture.transport->requests.size();
    fixture.transport->reply({{"user_id", 123}, {"access_token", "access"}, {"refresh_token", "refresh"},
        {"access_token_expires_in", 3600}, {"refresh_token_expires_in", 86400}});
    fixture.storage->fail = true;
    try { fixture.api.pollLogin(challenge); assert(false); }
    catch (const ApiError& error) { assert(error.stage() == AuthStage::Save && error.reason() == ErrorReason::Storage); }
    assert(fixture.transport->requests.size() == requestCount + 1);
    const auto& exchange = fixture.transport->requests.back();
    assert(exchange.host == Host::OAuthExchange);
    assert(Json::parse(exchange.body).at("code") == "consumed-tv-code");
    assert(!fixture.api.snapshot().authenticated);
    fixture.storage->fail = false;
    assert(fixture.api.pollLogin(challenge));
    assert(fixture.transport->requests.size() == requestCount + 1);
    assert(fixture.api.snapshot().authenticated);
    assert(fixture.storage->state->tokens->accessToken == "access");
    rejects([&] { fixture.api.pollLogin(challenge); });
    assert(fixture.transport->requests.size() == requestCount + 1);
}

void loginChallengeIsolation() {
    auto transport = std::make_shared<FakeTransport>();
    auto storage = std::make_shared<MemoryStorage>();
    storage->state = SavedState{"stable-device", {}, {}};
    auto time = now;
    Api api(transport, storage, [&] { return time; });
    transport->reply({{"code", "first"}, {"token", "first-poll"}});
    const auto first = api.beginLogin();
    transport->reply({{"status", "ok"}, {"oauth2_code", "first-oauth"}});
    transport->inspect = [](const Request& request) {
        if (request.host == Host::OAuthExchange) throw ApiError("TLS failure", 0, 60);
    };
    rejects([&] { api.pollLogin(first); });
    transport->inspect = {};
    auto mismatch = first;
    mismatch.token = "unrelated-poll";
    const auto beforeMismatch = transport->requests.size();
    rejects([&] { api.pollLogin(mismatch); });
    assert(transport->requests.size() == beforeMismatch);
    transport->reply({{"code", "second"}, {"token", "second-poll"}});
    const auto second = api.beginLogin();
    const auto beforeOldChallenge = transport->requests.size();
    rejects([&] { api.pollLogin(first); });
    assert(transport->requests.size() == beforeOldChallenge);
    // The new challenge cannot inherit the previous OAuth code.
    transport->reply({{"status", "fail"}, {"error", "token not verified"}}, 400);
    assert(!api.pollLogin(second));
    assert(transport->requests.back().host == Host::Cloud);
    assert(Json::parse(transport->requests.back().body).at("token") == "second-poll");
    transport->reply({{"status", "ok"}, {"oauth2_code", "second-oauth"}});
    transport->inspect = [](const Request& request) {
        if (request.host == Host::OAuthExchange) throw ApiError("TLS failure", 0, 60);
    };
    rejects([&] { api.pollLogin(second); });
    transport->inspect = {};
    time = second.expiresAtMs;
    const auto beforeExpiry = transport->requests.size();
    rejects([&] { api.pollLogin(second); });
    assert(transport->requests.size() == beforeExpiry);
    time = now;
    rejects([&] { api.pollLogin(second); });
    assert(transport->requests.size() == beforeExpiry);
}

void earlyRefreshAndUnauthorized() {
    Fixture fixture;
    fixture.storage->state->tokens->accessExpiresAtMs = now + 1000;
    fixture.transport->reply({{"access_token", "renewed"}, {"expires_in", 3600}});
    fixture.transport->reply(Json::object());
    assert(fixture.api.restore());
    assert(fixture.transport->requests.front().host == Host::OAuth);
    assert(fixture.transport->requests.back().accessToken == "renewed");
    fixture.transport->reply(Json::object(), 401);
    fixture.transport->reply({{"access_token", "after-401"}, {"expires_in", 3600}});
    fixture.transport->reply({{"status", "allowed"}, {"game_launcher_id", 237}});
    assert(fixture.api.enqueue(237, "Steam").state == QueueStatus::Ready);
    assert(fixture.transport->requests.back().accessToken == "after-401");
}

void refreshOutageWithValidAccess() {
    Fixture fixture;
    fixture.storage->state->tokens->accessExpiresAtMs = now + 1000;
    fixture.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
    fixture.transport->reply(Json::object(), 503);
    fixture.transport->reply(Json::object());
    fixture.api.stopPending();
    assert(!fixture.api.snapshot().pending);
    assert(fixture.transport->requests.back().accessToken == "old-access");
    assert(fixture.transport->requests.back().path == "/api/game_launchers/237/force_kill_sessions");
    assert(fixture.transport->requests.back().host == Host::BrowserCloud);
    assert(fixture.transport->requests.back().body.empty());

    Fixture expired;
    expired.storage->state->tokens->accessExpiresAtMs = now;
    expired.transport->reply(Json::object(), 503);
    rejects([&] { expired.api.restore(); });
    assert(expired.transport->requests.size() == 1);

    Fixture unauthorized;
    unauthorized.storage->state->tokens->accessExpiresAtMs = now + 1000;
    unauthorized.transport->reply(Json::object(), 503);
    unauthorized.transport->reply(Json::object(), 401);
    unauthorized.transport->reply(Json::object(), 503);
    rejects([&] { unauthorized.api.restore(); });
    assert(unauthorized.transport->requests.size() == 3);
    assert(unauthorized.transport->requests.back().host == Host::OAuth);
}

void rejectedAndAmbiguousEnqueue() {
    for (const long status : {400, 401, 402, 403, 404, 422}) {
        Fixture fixture;
        if (status == 401) {
            fixture.transport->reply(Json::object(), 401);
            fixture.transport->reply({{"access_token", "renewed"}, {"expires_in", 3600}});
        }
        fixture.transport->reply(Json::object(), status);
        rejects([&] { fixture.api.enqueue(237, "Steam"); });
        assert(!fixture.api.snapshot().pending);
    }
    for (const long status : {408, 409, 425, 429, 500, 503}) {
        Fixture fixture;
        fixture.transport->reply(Json::object(), status);
        rejects([&] { fixture.api.enqueue(237, "Steam"); });
        assert(fixture.api.snapshot().pending);
    }
    Fixture malformed;
    malformed.transport->responses.push_back({200, "not json"});
    rejects([&] { malformed.api.enqueue(237, "Steam"); });
    assert(malformed.api.snapshot().pending);
    Fixture network;
    network.transport->failed = true;
    rejects([&] { network.api.enqueue(237, "Steam"); });
    assert(network.api.snapshot().pending);
    Fixture rejectedBeforeRefresh;
    rejectedBeforeRefresh.transport->reply(Json::object(), 401);
    rejectedBeforeRefresh.transport->reply(Json::object(), 503);
    rejects([&] { rejectedBeforeRefresh.api.enqueue(237, "Steam"); });
    assert(!rejectedBeforeRefresh.api.snapshot().pending);
    Fixture ambiguousRetry;
    ambiguousRetry.transport->reply(Json::object(), 401);
    ambiguousRetry.transport->reply({{"access_token", "renewed"}, {"expires_in", 3600}});
    ambiguousRetry.transport->reply(Json::object(), 503);
    rejects([&] { ambiguousRetry.api.enqueue(237, "Steam"); });
    assert(ambiguousRetry.api.snapshot().pending);
}

void mutationJournal() {
    Fixture fixture;
    fixture.restore();
    fixture.transport->inspect = [&](const Request& request) {
        if (request.path.find("/queue/") != std::string::npos && request.method == "POST") {
            assert(fixture.storage->state->pending->launcherId == 237);
            assert(fixture.storage->state->pending->phase == LaunchPhase::Queued);
        }
        if (request.path.find("/run/") != std::string::npos) {
            assert(fixture.storage->state->pending->phase == LaunchPhase::Launching);
            assert(request.host == Host::BrowserCloud && request.method == "POST");
            assert(request.contentType == "application/json");
            assert(Json::parse(request.body) == Json({{"type", "webrtc_client"}}));
        }
    };
    fixture.transport->reply({{"status", "denied"}, {"number", 8}, {"game_launcher_id", 237}});
    assert(fixture.api.enqueue(237, "Steam").state == QueueStatus::Waiting);
    fixture.transport->reply({{"status", "allowed"}, {"game_launcher_id", 999}});
    assert(fixture.api.queue().state == QueueStatus::Ready);
    fixture.transport->failed = true;
    const auto requests = fixture.transport->requests.size();
    rejects([&] { fixture.api.launch(237, "Steam"); });
    assert(fixture.transport->requests.size() == requests + 1);
    assert(fixture.api.snapshot().pending->phase == LaunchPhase::Launching);
    rejects([&] { fixture.api.launch(237, "Steam"); });
    assert(fixture.transport->requests.size() == requests + 1);
    rejects([&] { fixture.api.forget(); });
    rejects([&] { fixture.api.stopPending(); });
    assert(fixture.api.snapshot().pending.has_value());
    fixture.transport->failed = false;
    fixture.transport->reply(Json::object());
    fixture.api.stopPending();
    assert(!fixture.api.snapshot().pending);
    assert(fixture.transport->requests.back().path == "/api/game_launchers/237/force_kill_sessions");
}


void browserLaunchUnauthorizedRetry() {
    Fixture fixture;
    fixture.transport->reply({{"status", "allowed"}, {"game_launcher_id", 237}});
    fixture.api.enqueue(237, "Steam");
    fixture.transport->reply(Json::object(), 401);
    fixture.transport->reply({{"access_token", "renewed"}, {"expires_in", 3600}});
    fixture.transport->reply({{"play_url", "playkey://browser-session"}});
    const auto before = fixture.transport->requests.size();
    fixture.transport->inspect = [&](const Request& request) {
        if (request.host == Host::BrowserCloud) {
            assert(fixture.storage->state->pending->phase == LaunchPhase::Launching);
            assert(request.path == "/api/game_launchers/237/run/" && request.method == "POST");
            assert(Json::parse(request.body) == Json({{"type", "webrtc_client"}}));
        }
    };
    assert(fixture.api.launch(237, "Steam").playUrl == "playkey://browser-session");
    assert(fixture.transport->requests.size() == before + 3);
    const auto& first = fixture.transport->requests[before];
    const auto& refresh = fixture.transport->requests[before + 1];
    const auto& retry = fixture.transport->requests[before + 2];
    assert(first.host == Host::BrowserCloud && first.accessToken == "old-access");
    assert(refresh.host == Host::OAuth);
    assert(retry.host == Host::BrowserCloud && retry.accessToken == "renewed");
    assert(first.body == retry.body && first.path == retry.path);
    assert(fixture.api.snapshot().pending->phase == LaunchPhase::Running);
    rejects([&] { fixture.api.launch(237, "Steam"); });
    assert(fixture.transport->requests.size() == before + 3);
}

void successfulLaunchAndDiskFailure() {
    Fixture fixture;
    fixture.restore();
    fixture.storage->fail = true;
    const auto previous = fixture.transport->requests.size();
    rejects([&] { fixture.api.enqueue(237, "Steam"); });
    assert(fixture.transport->requests.size() == previous);
    fixture.storage->fail = false;
    fixture.transport->reply({{"status", "allowed"}});
    fixture.api.enqueue(237, "Steam");
    fixture.transport->reply({{"play_url", "playkey://session-private-url"}});
    const auto launch = fixture.api.launch(237, "Steam");
    assert(fixture.transport->requests.back().host == Host::BrowserCloud);
    assert(fixture.transport->requests.back().path == "/api/game_launchers/237/run/");
    assert(Json::parse(fixture.transport->requests.back().body) == Json({{"type", "webrtc_client"}}));
    assert(launch.playUrl == "playkey://session-private-url");
    assert(fixture.api.snapshot().pending->phase == LaunchPhase::Running);
    fixture.transport->reply(Json::object());
    fixture.storage->fail = true;
    rejects([&] { fixture.api.stopPending(); });
    assert(fixture.api.snapshot().pending.has_value());
    fixture.storage->fail = false;
    fixture.transport->reply(Json::object());
    fixture.api.stopPending();
    fixture.api.forget();
    assert(!fixture.api.snapshot().authenticated);
    fixture.api.cancel();
    assert(fixture.transport->cancelled);
}

void previousGameSavingQueue() {
    Fixture fixture;
    fixture.restore();
    const Json saving{{"status", "active"}, {"number", 0}, {"game_name", "Previous game"},
        {"game_launcher_id", 912}, {"played_minutes", 8}};
    fixture.transport->reply(saving);
    const auto waiting = fixture.api.enqueue(237, "Steam");
    assert(waiting.state == QueueStatus::Waiting && waiting.savingPreviousGame() && waiting.savingLauncherId == 912);
    assert(fixture.api.snapshot().pending->launcherId == 237);
    fixture.transport->reply(saving);
    assert(fixture.api.queue().state == QueueStatus::Waiting);
    fixture.transport->reply({{"status", "allowed"}, {"number", 3}, {"game_name", "Previous game"},
        {"game_launcher_id", 912}, {"played_minutes", 8}});
    const auto ready = fixture.api.queue();
    assert(ready.state == QueueStatus::Ready && ready.position == 3 && ready.savingLauncherId == 912 && !ready.savingPreviousGame());
    assert(fixture.api.snapshot().pending->launcherId == 237);
    fixture.transport->reply({{"play_url", "playkey://fixture-launch"}});
    assert(fixture.api.launch(237, "Steam").launcherId == 237);
    assert(fixture.transport->requests.back().path == "/api/game_launchers/237/run/");
    for (const auto& request : fixture.transport->requests)
        assert(request.path.find("force_kill_sessions") == std::string::npos);
}
void queueCancellation() {
    Fixture fixture;
    fixture.restore();
    fixture.transport->reply({{"status", "active"}, {"number", 0}, {"game_launcher_id", 912}});
    assert(fixture.api.enqueue(237, "Steam").savingPreviousGame());
    assert(fixture.api.snapshot().pending->launcherId == 237);
    fixture.transport->reply({{"status", "active"}, {"number", 0}, {"game_launcher_id", 912}});
    fixture.transport->reply(Json::object(), 503);
    rejects([&] { fixture.api.cancelQueue(); });
    assert(fixture.transport->requests.back().method == "DELETE");
    assert(fixture.api.snapshot().pending.has_value());
    fixture.transport->reply({{"status", "allowed"}, {"number", 3}, {"game_launcher_id", 912}});
    fixture.transport->reply(Json::object());
    fixture.api.cancelQueue();
    assert(fixture.transport->requests.back().method == "DELETE");
    assert(!fixture.api.snapshot().pending);
    fixture.transport->reply({{"status", "active"}, {"number", 5}});
    fixture.api.enqueue(237, "Steam");
    fixture.transport->reply({{"status", "active"}, {"number", 5}});
    fixture.transport->reply(Json::object());
    fixture.api.cancelQueue();
    assert(fixture.transport->requests.back().method == "DELETE");
    assert(!fixture.api.snapshot().pending);
    fixture.transport->reply({{"status", "active"}});
    fixture.api.enqueue(237, "Steam");
    fixture.transport->reply({{"status", "canceled"}, {"game_launcher_id", 912}});
    fixture.api.cancelQueue();
    assert(fixture.transport->requests.back().method == "GET");
    assert(!fixture.api.snapshot().pending);
    for (const auto& request : fixture.transport->requests)
        assert(request.path.find("force_kill_sessions") == std::string::npos);
    Fixture otherAccount;
    otherAccount.storage->state->pending = PendingLaunch{237, "other-user", "Steam", LaunchPhase::Queued};
    rejects([&] { otherAccount.api.cancelQueue(); });
    assert(otherAccount.storage->state->pending && otherAccount.transport->requests.empty());
    Fixture recovered;
    recovered.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Queued};
    recovered.transport->reply({{"status", "allowed"}, {"number", 3}, {"game_launcher_id", 912}});
    recovered.transport->reply(Json::object());
    recovered.api.stopPending();
    assert(!recovered.api.snapshot().pending && recovered.transport->requests.size() == 2);
    assert(recovered.transport->requests[0].method == "GET" && recovered.transport->requests[1].method == "DELETE");
}


void browserStopInspection() {
    Fixture stopped;
    stopped.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
    stopped.transport->reply(Json::object(), 404);
    stopped.transport->reply(Json::object());
    stopped.api.stopPending();
    assert(!stopped.api.snapshot().pending);
    assert(stopped.transport->requests.size() == 2);
    const auto& stop = stopped.transport->requests[0];
    assert(stop.host == Host::BrowserCloud && stop.method == "POST");
    assert(stop.path == "/api/game_launchers/237/force_kill_sessions" && stop.body.empty());
    const auto& inspection = stopped.transport->requests[1];
    assert(inspection.host == Host::BrowserCloud && inspection.method == "GET");
    assert(inspection.path == "/api/game_sessions/active" && inspection.accessToken == "old-access");
    stopped.api.stopPending();
    assert(stopped.transport->requests.size() == 2);

    const std::vector<fog::HttpResponse> unresolved = {
        {200, R"({"session":123})"}, {200, "[]"}, {200, "null"},
        {200, "invalid-json"}, {201, "{}"}, {204, ""}, {404, "{}"}, {503, "{}"}
    };
    for (const auto& activeResponse : unresolved) {
        Fixture fixture;
        fixture.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
        fixture.transport->reply(Json::object(), 404);
        fixture.transport->responses.push_back(activeResponse);
        rejects([&] { fixture.api.stopPending(); });
        assert(fixture.api.snapshot().pending->phase == LaunchPhase::Running);
        assert(fixture.storage->state->pending);
        assert(fixture.transport->requests.size() == 2);
    }
    Fixture failedRead;
    failedRead.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
    failedRead.transport->reply(Json::object(), 404);
    bool inspectionAttempted = false;
    failedRead.transport->inspect = [&](const Request& request) {
        if (request.path == "/api/game_sessions/active") {
            inspectionAttempted = true;
            throw ApiError("VK Play HTTPS request failed", 0, 7);
        }
    };
    rejects([&] { failedRead.api.stopPending(); });
    assert(inspectionAttempted && failedRead.api.snapshot().pending);

    Fixture launching;
    launching.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Launching};
    launching.transport->reply(Json::object(), 404);
    rejects([&] { launching.api.stopPending(); });
    assert(launching.api.snapshot().pending->phase == LaunchPhase::Launching);
    assert(launching.transport->requests.size() == 1);

    Fixture otherStopError;
    otherStopError.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
    otherStopError.transport->reply(Json::object(), 503);
    rejects([&] { otherStopError.api.stopPending(); });
    assert(otherStopError.api.snapshot().pending && otherStopError.transport->requests.size() == 1);

    Fixture disk;
    disk.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
    disk.restore();
    disk.storage->fail = true;
    disk.transport->reply(Json::object(), 404);
    disk.transport->reply(Json::object());
    rejects([&] { disk.api.stopPending(); });
    assert(disk.api.snapshot().pending && disk.api.snapshot().storageFailed);
    assert(disk.storage->state->pending);
}

void explicitForgetPending() {
    Fixture fixture;
    fixture.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
    fixture.api.forgetPending();
    assert(!fixture.api.snapshot().pending && fixture.api.snapshot().authenticated);
    assert(fixture.storage->state->deviceId == "stable-device");
    assert(fixture.transport->requests.empty());

    Fixture corrupt;
    corrupt.storage->loadFailure = true;
    rejects([&] { corrupt.api.restore(); });
    corrupt.api.forgetPending();
    assert(!corrupt.api.snapshot().storageFailed && !corrupt.api.snapshot().authenticated && !corrupt.api.snapshot().pending);
    assert(!corrupt.storage->state->deviceId.empty());
    assert(corrupt.transport->requests.empty());

    Fixture disk;
    disk.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
    disk.restore();
    disk.storage->fail = true;
    rejects([&] { disk.api.forgetPending(); });
    assert(disk.api.snapshot().storageFailed && disk.api.snapshot().pending);

    Fixture noSessions;
    noSessions.storage->state->pending = PendingLaunch{237, "123", "Steam", LaunchPhase::Running};
    noSessions.transport->reply(Json::object(), 404);
    noSessions.transport->reply({{"session", 1}});
    rejects([&] { noSessions.api.stopPending(); });
    assert(noSessions.api.snapshot().pending);
    noSessions.api.forgetPending();
    assert(!noSessions.api.snapshot().pending);
}

void persistedState() {
    char directory[] = "/tmp/vk-api-storage-XXXXXX";
    assert(mkdtemp(directory));
    const std::string path = std::string(directory) + "/state.json";
    auto storage = makeStateStorage(path);
    assert(!storage->load());
    SavedState state{"uuid", Tokens{"123", "access", "refresh", now, now + 1},
        PendingLaunch{237, "123", "Steam", LaunchPhase::Launching}};
    storage->save(state);
    const auto restored = storage->load();
    assert(restored->tokens->refreshToken == "refresh");
    assert(restored->pending->phase == LaunchPhase::Launching);
    assert(restored->pending->launcherId == 237);
    state.tokens.reset();
    storage->save(state);
    assert(!storage->load()->tokens && storage->load()->pending);
    std::ofstream(path) << "{bad json";
    rejects([&] { storage->load(); });
    auto transport = std::make_shared<FakeTransport>();
    Api api{transport, storage, [] { return now; }};
    rejects([&] { api.restore(); });
    assert(api.snapshot().storageFailed);
    api.forgetPending();
    assert(!api.snapshot().storageFailed && !api.snapshot().authenticated && !api.snapshot().pending);
    assert(storage->load() && !storage->load()->tokens && !storage->load()->pending);
    assert(transport->requests.empty());
    unlink(path.c_str());
    rmdir(directory);
}

void failedLoadCanBeRetried() {
    Fixture fixture;
    fixture.storage->loadFailure = true;
    rejects([&] { fixture.api.restore(); });
    assert(fixture.api.snapshot().storageFailed);
    assert(fixture.transport->requests.empty());
    fixture.storage->loadFailure = false;
    fixture.transport->reply(Json::object());
    assert(fixture.api.restore());
    assert(!fixture.api.snapshot().storageFailed);
    Fixture invalid;
    invalid.storage->state->pending = PendingLaunch{237, "another-account", "Steam", LaunchPhase::Running};
    rejects([&] { invalid.api.restore(); });
    assert(invalid.api.snapshot().storageFailed);
    assert(invalid.transport->requests.empty());
}
}

int main(int argc, char** argv) {
    previousGameSavingQueue();
    localStopReceiptCompletion();
    catalog();
    tolerantCatalog();
    loginAndRefresh();
    loginErrorDiagnostics();
    resumedLoginTransaction();
    loginChallengeIsolation();
    earlyRefreshAndUnauthorized();
    refreshOutageWithValidAccess();
    rejectedAndAmbiguousEnqueue();
    mutationJournal();
    browserLaunchUnauthorizedRetry();
    successfulLaunchAndDiskFailure();
    queueCancellation();
    browserStopInspection();
    explicitForgetPending();
    persistedState();
    failedLoadCanBeRetried();
    if (argc == 2) {
        std::ifstream file(argv[1]);
        Json data;
        file >> data;
        Fixture fixture;
        fixture.transport->reply(data);
        const auto page = fixture.api.games("", 1, 64);
        assert(!page.items.empty());
        std::cout << "Live public catalog fixture parsed " << page.items.size() << " games\n";
    }
    std::cout << "VK Play API, token refresh, mutation journal and storage checks passed\n";
}
