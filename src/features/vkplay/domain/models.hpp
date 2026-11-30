#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace fog::vkplay {

struct Launcher {
    int id = 0;
    std::string name, slug;
    bool maintenance = false;
};

struct Game {
    int id = 0;
    std::string name, description, picture, internalId;
    bool maintenance = false, supportsGamepad = false, webRtcAvailable = true;
    std::vector<Launcher> launchers;
};

struct Page {
    std::vector<Game> items;
    std::size_t count = 0, skippedItems = 0;
    int page = 1, pageSize = 16;
    bool hasNext = false;
};

struct Tokens {
    std::string userId, accessToken, refreshToken;
    std::int64_t accessExpiresAtMs = 0, refreshExpiresAtMs = 0;
};

enum class LaunchPhase { Queued, Launching, Running };
struct PendingLaunch {
    int launcherId = 0;
    std::string userId, gameName;
    LaunchPhase phase = LaunchPhase::Queued;
};

struct SavedState {
    std::string deviceId;
    std::optional<Tokens> tokens;
    std::optional<PendingLaunch> pending;
};

struct SessionState {
    bool authenticated = false, storageFailed = false;
    std::string userId;
    std::optional<PendingLaunch> pending;
    std::int64_t accessExpiresAtMs = 0, refreshExpiresAtMs = 0;
};

struct LoginChallenge {
    std::string code, token, url;
    std::int64_t expiresAtMs = 0;
};

enum class QueueStatus { Waiting, Ready, Empty, Failed, Unknown };
struct QueueState {
    QueueStatus state = QueueStatus::Unknown;
    std::string status, message;
    // game_launcher_id describes a previous game being saved. It may remain
    // present even in an allowed response and does not establish queue ownership.
    int position = 0, savingLauncherId = 0, errorCode = 0;
    bool savingPreviousGame() const {
        return state == QueueStatus::Waiting && status == "active" && position == 0 && savingLauncherId > 0;
    }
};

struct LaunchResult { std::string playUrl; int launcherId = 0; };

}
