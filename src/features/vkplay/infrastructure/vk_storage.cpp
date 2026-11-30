#include "features/vkplay/infrastructure/vk_storage.hpp"
#include "core/storage/storage.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fog::vkplay {
namespace {
bool text(const std::string& value, std::size_t maximum, bool empty = false) {
    return (empty || !value.empty()) && value.size() <= maximum &&
        std::none_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

std::string phaseName(LaunchPhase phase) {
    switch (phase) {
    case LaunchPhase::Queued: return "queued";
    case LaunchPhase::Launching: return "launching";
    case LaunchPhase::Running: return "running";
    }
    throw std::runtime_error("Invalid VK Play saved launch phase");
}

LaunchPhase parsePhase(const std::string& value) {
    if (value == "queued") return LaunchPhase::Queued;
    if (value == "launching") return LaunchPhase::Launching;
    if (value == "running") return LaunchPhase::Running;
    throw std::runtime_error("Invalid VK Play saved launch phase");
}

class FileStorage final : public StateStorage {
public:
    explicit FileStorage(std::string path) : path_(std::move(path)) {}
    std::optional<SavedState> load() override {
        recoverStorage(path_);
        int flags = O_RDONLY;
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
        flags |= O_NONBLOCK;
#endif
        const int descriptor = open(path_.c_str(), flags);
        if (descriptor < 0) {
            if (errno == ENOENT) return std::nullopt;
            throw std::runtime_error("Cannot read VK Play sign-in");
        }
        struct stat info{};
        if (fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 1 || info.st_size > 65536) {
            close(descriptor);
            throw std::runtime_error("Invalid VK Play sign-in file");
        }
        std::string bytes(static_cast<std::size_t>(info.st_size), '\0');
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const auto count = read(descriptor, bytes.data() + offset, bytes.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { close(descriptor); throw std::runtime_error("Cannot read VK Play sign-in"); }
            offset += static_cast<std::size_t>(count);
        }
        char extra = 0;
        ssize_t count;
        do { count = read(descriptor, &extra, 1); } while (count < 0 && errno == EINTR);
        const int closed = close(descriptor);
        if (count != 0 || closed != 0) throw std::runtime_error("Cannot read VK Play sign-in");
        const auto data = nlohmann::json::parse(bytes, nullptr, false);
        std::fill(bytes.begin(), bytes.end(), '\0');
        try {
            if (!data.is_object() || data.at("version") != 1) throw std::runtime_error("version");
            SavedState state;
            state.deviceId = data.at("device_id").get<std::string>();
            if (!data.at("tokens").is_null()) {
                const auto& token = data.at("tokens");
                state.tokens = Tokens{token.at("user_id"), token.at("access_token"), token.at("refresh_token"),
                    token.at("access_expires_at_ms"), token.at("refresh_expires_at_ms")};
            }
            if (!data.at("pending").is_null()) {
                const auto& pending = data.at("pending");
                state.pending = PendingLaunch{pending.at("launcher_id"), pending.at("user_id"),
                    pending.at("game_name"), parsePhase(pending.at("phase"))};
            }
            if (!validSavedState(state)) throw std::runtime_error("state");
            return state;
        } catch (...) { throw std::runtime_error("Invalid VK Play saved sign-in"); }
    }
    void save(const SavedState& state) override {
        if (!validSavedState(state)) throw std::runtime_error("Invalid VK Play sign-in state");
        nlohmann::json data{{"version", 1}, {"device_id", state.deviceId}, {"tokens", nullptr}, {"pending", nullptr}};
        if (state.tokens) {
            const auto& token = *state.tokens;
            data["tokens"] = {{"user_id", token.userId}, {"access_token", token.accessToken},
                {"refresh_token", token.refreshToken}, {"access_expires_at_ms", token.accessExpiresAtMs},
                {"refresh_expires_at_ms", token.refreshExpiresAtMs}};
        }
        if (state.pending) {
            const auto& pending = *state.pending;
            data["pending"] = {{"launcher_id", pending.launcherId}, {"user_id", pending.userId},
                {"game_name", pending.gameName}, {"phase", phaseName(pending.phase)}};
        }
        replaceStorage(path_, data.dump() + "\n");
    }
private:
    std::string path_;
};
}

bool validSavedState(const SavedState& state) noexcept {
    if (!text(state.deviceId, 128)) return false;
    if (state.tokens) {
        const auto& token = *state.tokens;
        if (!text(token.userId, 128) || !text(token.accessToken, 16384) ||
            !text(token.refreshToken, 16384) || token.accessExpiresAtMs <= 0 || token.refreshExpiresAtMs <= 0)
            return false;
    }
    if (state.pending) {
        const auto& pending = *state.pending;
        if (pending.launcherId <= 0 || !text(pending.userId, 128) || !text(pending.gameName, 2048, true)) return false;
        if (state.tokens && pending.userId != state.tokens->userId) return false;
        if (pending.phase != LaunchPhase::Queued && pending.phase != LaunchPhase::Launching &&
            pending.phase != LaunchPhase::Running) return false;
    }
    return true;
}

std::shared_ptr<StateStorage> makeStateStorage(const std::string& path) {
    return std::make_shared<FileStorage>(path);
}
}
