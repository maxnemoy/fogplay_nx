#pragma once
#include "features/vkplay/domain/models.hpp"
#include "features/vkplay/domain/stop_receipt.hpp"
#include <chrono>
#include <functional>
#include <future>
#include <memory>

namespace fog::vkplay { class Api; }
namespace fogplay {
enum class VkOperation { Restore, Catalog, Detail, Login, Verify, Refresh, Enqueue, Queue, Launch, Stop, Forget, ForgetPending };
struct VkResult {
    fog::vkplay::SessionState session;
    fog::vkplay::Page page;
    fog::vkplay::Game game;
    fog::vkplay::LoginChallenge challenge;
    fog::vkplay::QueueState queue;
    fog::vkplay::LaunchResult launch;
    bool verified = false;
    long errorStatus = 0;
    long errorHttpStatus = 0;
    long errorOsCode = 0;
    int errorCurlCode = 0, errorAuthStage = 0;
    int errorReason = 0;
    std::string error;
};
// UI owns this state. Only the serialized worker may access Api; cancel is
// thread-safe. No credentials or launch URLs are copied into generic app logs.
struct VkPlayState {
    std::shared_ptr<fog::vkplay::Api> api;
    std::future<VkResult> work;
    VkOperation operation = VkOperation::Restore;
    fog::vkplay::SessionState session;
    fog::vkplay::Page catalog;
    fog::vkplay::Game game;
    fog::vkplay::LoginChallenge challenge;
    fog::vkplay::QueueState queue;
    std::shared_ptr<fog::vkplay::StopReceipt> stopReceipt;
    std::uint64_t streamGeneration = 0;
    std::string search, error, message, playUrl;
    std::size_t selected = 0, launcher = 0;
    bool initialized = false, catalogLoaded = false, loginActive = false;
    bool launchIntent = false, stopping = false, stopAttempted = false, streaming = false;
    bool loginReturnDetail = false, shutdown = false, closingTransport = false;
    bool confirmForgetPending = false;
    unsigned pollFailures = 0;
    std::chrono::steady_clock::time_point pollAt{}, refreshAt{};
    bool pending() const { return launchIntent || session.pending.has_value(); }
};
}
