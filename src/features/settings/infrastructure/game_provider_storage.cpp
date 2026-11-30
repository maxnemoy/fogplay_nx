#include "features/settings/infrastructure/game_provider_storage.hpp"
#include "core/storage/storage.hpp"
#include <cerrno>
#include <fstream>
#include <stdexcept>
#include <sys/stat.h>

namespace fog::settings {
ProviderId loadGameProvider(const std::string& path) {
    recoverStorage(path);
    struct stat info{};
    if (lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT) return ProviderId::Mts;
        throw StorageError("read-game-provider", errno);
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 1 || info.st_size > 7)
        throw std::runtime_error("Invalid game provider setting");

    std::ifstream input(path, std::ios::binary);
    char bytes[8]{};
    input.read(bytes, sizeof(bytes));
    if (!input.eof() || input.bad()) throw std::runtime_error("Cannot read game provider setting");
    const std::string value(bytes, static_cast<std::size_t>(input.gcount()));
    if (value == "mts\n") return ProviderId::Mts;
    if (value == "foghub\n") return ProviderId::FogHub;
    throw std::runtime_error("Invalid game provider setting");
}

void saveGameProvider(const std::string& path, ProviderId provider) {
    if (provider != ProviderId::Mts && provider != ProviderId::FogHub)
        throw std::runtime_error("Invalid game provider setting");
    replaceStorage(path, provider == ProviderId::FogHub ? "foghub\n" : "mts\n");
}
}
