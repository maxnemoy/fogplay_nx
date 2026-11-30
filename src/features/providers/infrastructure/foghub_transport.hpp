#pragma once

#include "core/network/http.hpp"

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fog::foghub {

struct WebResponse {
    long status = 0;
    std::string body;
    std::string location;
    std::string contentType;
};

enum class TransportFailure { InvalidRequest, CookieRejected, Cancelled, Network, NotSubmitted, ResponseTooLarge, Internal, Unsupported };

class TransportError final : public std::runtime_error {
public:
    explicit TransportError(TransportFailure kind);
    TransportFailure kind() const noexcept { return kind_; }
private:
    TransportFailure kind_;
};

inline bool validGamerToken(std::string_view token) noexcept {
    if (token.empty() || token.size() > 4096) return false;
    const auto padding = token.find('=');
    const auto base = token.substr(0, padding);
    return !base.empty() && std::all_of(base.begin(), base.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
            c == '~' || c == '+' || c == '/';
    }) && (padding == std::string_view::npos || token.find_first_not_of('=', padding) == std::string_view::npos);
}

// Calls are serialized. Cancel is thread-safe and permanently cancels the instance.
// A null body is GET. A non-null JSON body is POST.
class WebTransport {
public:
    virtual ~WebTransport() = default;
    virtual bool usesGamerApi() const noexcept { return false; }
    virtual WebResponse gamerRequest(const std::string&, const std::string*, const std::string&) {
        throw TransportError(TransportFailure::Unsupported);
    }
    virtual WebResponse get(const std::string& relativePath) = 0;
    virtual WebResponse submitLogin(const Query& fields) = 0;
    // Mutating routes have dedicated operations; get() must never accept close.
    virtual WebResponse submitPairing(const std::string&, const Query&) {
        throw TransportError(TransportFailure::Unsupported);
    }
    virtual WebResponse submitPairing(const std::string& computer, const Query& fields, bool freshPair) {
        if (freshPair) throw TransportError(TransportFailure::Unsupported);
        return submitPairing(computer,fields);
    }
    virtual WebResponse closeRental(const std::string&) {
        throw TransportError(TransportFailure::Unsupported);
    }
    virtual WebResponse submitSessionRating(const std::string&,const Query&) {
        throw TransportError(TransportFailure::Unsupported);
    }
    virtual std::vector<std::string> cookies() = 0;
    virtual void restoreCookies(const std::vector<std::string>& cookies) = 0;
    virtual void clearCookies() = 0;
    virtual void cancel() noexcept = 0;
};

std::unique_ptr<WebTransport> makeWebTransport();
std::unique_ptr<WebTransport> makeGamerTransport();

namespace detail {
// Shared by the transport and its offline validation tests, not a URL fetch API.
std::string canonicalReadPath(const std::string& path);
std::string normalizeCookie(const std::string& cookie);
}

}
