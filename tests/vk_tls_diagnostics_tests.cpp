#include "features/vkplay/infrastructure/vk_tls_diagnostics.hpp"
#include <cassert>
#include <iostream>
#include <string>

int main() {
    using stream::vk::classifyTlsHandshake;
    using F = stream::vk::TlsHandshakeFailure;
    const std::string prefix = "rtc::impl::TlsTransport::doRecv: TLS recv: Handshake failed: ";
    assert(classifyTlsHandshake(prefix + "X509 - Certificate verification failed, e.g. CRL, CA or signature check failed") == F::Certificate);
    assert(classifyTlsHandshake(prefix + "SSL - A fatal alert message was received from our peer") == F::PeerAlert);
    assert(classifyTlsHandshake(prefix + "SSL - Handshake protocol not within min/max boundaries") == F::ProtocolVersion);
    assert(classifyTlsHandshake(prefix + "SSL - Verification of the message MAC failed") == F::Record);
    assert(classifyTlsHandshake(prefix + "SSL - An invalid SSL record was received") == F::Record);
    assert(classifyTlsHandshake(prefix + "SSL - Memory allocation failed") == F::Allocation);
    assert(classifyTlsHandshake(prefix + "X509 - Allocation of memory failed") == F::Allocation);
    assert(classifyTlsHandshake("TLS recv: Handshake failed: unknown token=private https://private.example") == F::Other);
    assert(classifyTlsHandshake("DTLS recv: Handshake failed: SSL - Memory allocation failed") == F::Ignored);
    assert(classifyTlsHandshake("rtc::doRecv: DTLS recv: Handshake failed: SSL - Memory allocation failed") == F::Ignored);
    assert(classifyTlsHandshake("TLS handshake failed") == F::Ignored);
    assert(classifyTlsHandshake("unrelated token=private") == F::Ignored);
    assert(classifyTlsHandshake(prefix + std::string(1600, 'x')) == F::Ignored);
    std::cout << "VK bounded TLS handshake classification passed\n";
}
