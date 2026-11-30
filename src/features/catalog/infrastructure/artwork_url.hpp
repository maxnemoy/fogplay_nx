#pragma once
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
namespace fog {
constexpr std::size_t maxArtworkCandidates = 4;
namespace artwork_detail {
inline bool digits(std::string_view value, std::size_t maxLength) noexcept {
    return !value.empty() && value.size() <= maxLength &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}

inline bool steamArtwork(std::string_view url) noexcept {
    for (const std::string_view prefix : {
            "https://shared.cloudflare.steamstatic.com/store_item_assets/steam/apps/",
            "https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/",
            "https://shared.steamstatic.com/store_item_assets/steam/apps/"}) {
        if (url.compare(0, prefix.size(), prefix) != 0) continue;
        auto path = url.substr(prefix.size());
        const auto firstSlash = path.find('/');
        if (firstSlash == std::string_view::npos) return false;
        const auto appId = path.substr(0, firstSlash);
        if (!digits(appId, 10) || appId.front() == '0') return false;
        path.remove_prefix(firstSlash + 1);
        const auto versionEnd = path.find('/');
        if (versionEnd != std::string_view::npos) {
            const auto version = path.substr(0, versionEnd);
            if (version.size() != 40 || !std::all_of(version.begin(), version.end(), [](unsigned char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            })) return false;
            path.remove_prefix(versionEnd + 1);
        }
        if (path == "header.jpg" || path == "capsule_231x87.jpg") return true;
        if (path.size() <= 4 || path.substr(path.size() - 4) != ".jpg") return false;
        for (const std::string_view alternative : {"header_alt_assets_", "capsule_231x87_alt_assets_"}) {
            if (path.compare(0, alternative.size(), alternative) == 0)
                return digits(path.substr(alternative.size(), path.size() - alternative.size() - 4), 10);
        }
        return false;
    }
    return false;
}
}

inline bool validArtworkUrl(const std::string& url) noexcept {
    if (url.size() > 1024) return false;
    if (artwork_detail::steamArtwork(url)) return true;
    constexpr std::string_view vkPrefix = "https://vkplay.ru/hotbox/showcase/gamelocale/picture_horizontal/";
    constexpr std::string_view vkDraftPrefix = "https://vkplay.ru/hotbox/showcase/gamelocaledraft/picture_horizontal/";
    const std::string_view prefix = url.compare(0,vkPrefix.size(),vkPrefix) == 0 ?
        vkPrefix : url.compare(0,vkDraftPrefix.size(),vkDraftPrefix) == 0 ?
        vkDraftPrefix : std::string_view("https://fogplay.mts.ru/image/preview/");
    if (url.size() <= prefix.size() || url.size() > 1024 ||
        url.compare(0, prefix.size(), prefix) != 0 ||
        (!(url.size() >= 5 && url.compare(url.size() - 5, 5, ".webp") == 0) &&
        !(url.size() >= 4 && (url.compare(url.size() - 4, 4, ".jpg") == 0 ||
                            url.compare(url.size() - 4, 4, ".png") == 0)) &&
        !(url.size() >= 5 && url.compare(url.size() - 5, 5, ".jpeg") == 0))) return false;
    const auto path = std::string_view(url).substr(prefix.size());
    if (path.find("..") != std::string_view::npos || path.front() == '/') return false;
    return std::all_of(path.begin(), path.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '/' || c == '.' || c == '-' || c == '_';
    });
}
// Remove the Steam cache-busting timestamp while preserving the exact asset.
inline std::string fogHubArtworkUrl(const std::string& url) {
    if (validArtworkUrl(url)) return url;
    if (url.size() > 1024) return {};
    const std::string_view view(url);
    const auto query = view.find('?');
    if (query == std::string_view::npos || view.substr(query, 3) != "?t=" ||
        !artwork_detail::digits(view.substr(query + 3), 20)) return {};
    const auto asset = view.substr(0, query);
    return artwork_detail::steamArtwork(asset) ? std::string(asset) : std::string{};
}

}
