#pragma once
#include <cstdint>
#include <string_view>

namespace stream::vk {
enum class TlsHandshakeFailure : std::uint8_t {
    Ignored, Certificate, PeerAlert, ProtocolVersion, Record, Allocation, Other
};

// Pinned libdatachannel logs mbedtls_strerror() after this fixed TLS prefix.
// Retain only an enum: never forward SDK log text, endpoints or certificates.
inline TlsHandshakeFailure classifyTlsHandshake(std::string_view message) noexcept {
    constexpr std::string_view prefix = "TLS recv: Handshake failed: ";
    if (message.size() > 1536) return TlsHandshakeFailure::Ignored;
    const auto at = message.find(prefix);
    if (at == std::string_view::npos) return TlsHandshakeFailure::Ignored;
    if (at && message[at - 1] != ' ' && message[at - 1] != ':' && message[at - 1] != '|')
        return TlsHandshakeFailure::Ignored; // In particular, exclude DTLS.
    const auto detail = message.substr(at + prefix.size());
    if (detail == "X509 - Certificate verification failed, e.g. CRL, CA or signature check failed")
        return TlsHandshakeFailure::Certificate;
    if (detail == "SSL - A fatal alert message was received from our peer")
        return TlsHandshakeFailure::PeerAlert;
    if (detail == "SSL - Handshake protocol not within min/max boundaries")
        return TlsHandshakeFailure::ProtocolVersion;
    if (detail == "SSL - Verification of the message MAC failed" ||
        detail == "SSL - An invalid SSL record was received") return TlsHandshakeFailure::Record;
    if (detail == "SSL - Memory allocation failed" || detail == "X509 - Allocation of memory failed")
        return TlsHandshakeFailure::Allocation;
    return TlsHandshakeFailure::Other;
}
}
