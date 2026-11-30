#include "features/vkplay/infrastructure/vk_stream.hpp"
#include "features/vkplay/infrastructure/vk_protocol.hpp"
#include "features/streaming/infrastructure/stream_protocol.hpp"
#include <rtc/rtc.hpp>
#include <nlohmann/json.hpp>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <fstream>
#include <sstream>
#include <mutex>
#include <thread>

using namespace stream::vk;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace {
void send(const std::shared_ptr<rtc::WebSocket>& socket, unsigned type, const Bytes& payload = {}) {
    const auto bytes = frame(type, payload);
    socket->send(bytes.data(), bytes.size());
}
struct Incoming { unsigned role; Frame frame; };
struct Fixture {
    std::mutex mutex;
    std::deque<Incoming> incoming;
    std::array<std::shared_ptr<rtc::WebSocket>, 2> sockets;
    std::array<std::shared_ptr<rtc::PeerConnection>, 4> peers;
    std::shared_ptr<rtc::DataChannel> input;
    std::shared_ptr<rtc::Track> video, audio;
    std::atomic<unsigned> inputPackets{0}, inputInits{0}, closeRequests{0}, pingPackets{0}, videoNacks{0};
    Bytes repairRtx;
    unsigned pingPort = 0, stalledPingPort = 0;
    bool pingsReceived = false, gameCapabilitiesReceived = false, platformReceived = false;
    bool fastRedirect = false, closeGameOnAuth = false;
    std::shared_ptr<fog::vkplay::StopReceipt> receipt;
    std::atomic<bool> failed{false}, acknowledgeInput{true};
    void client(unsigned role, std::shared_ptr<rtc::WebSocket> socket) {
        sockets[role] = socket;
        socket->onMessage([this, role](rtc::message_variant value) {
            try {
                auto frames = stream::vk::frames(std::get<rtc::binary>(value));
                std::lock_guard<std::mutex> lock(mutex);
                for (auto& frame : frames) incoming.push_back({role, std::move(frame)});
            } catch (...) { failed = true; }
        });
        auto greeted = std::make_shared<std::atomic<bool>>(false);
        const auto greet = [socket, greeted] {
            if (!greeted->exchange(true)) send(socket, 3);
        };
        socket->onOpen(greet);
        if (socket->isOpen()) greet();
    }
    void offer(const Message& message) {
        const auto type = message.number(1);
        assert(type == 2 || type == 3);
        rtc::Configuration config;
        config.disableAutoNegotiation = true;
        auto peer = std::make_shared<rtc::PeerConnection>(config);
        peers[type] = peer;
        if (type == 2) {
            rtc::Description::Video description("0", rtc::Description::Direction::SendOnly);
            // Mirror the real browser answer's dynamic High-profile payload.
            description.addH264Codec(118, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=64001f");
            description.addH264Codec(116, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=4d001f");
            description.addH264Codec(102, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f");
            description.addH264Codec(108, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f");
            description.addRtxCodec(119, 118, 90000);
            description.addRtxCodec(117, 116, 90000);
            description.addRtxCodec(103, 102, 90000);
            description.addRtxCodec(109, 108, 90000);
            description.addSSRC(1, "fixture-video");
            description.addSSRC(3, "fixture-rtx");
            description.addAttribute("ssrc-group:FID 1 3");
            video = peer->addTrack(description);
            video->onMessage([this](rtc::message_variant value) {
                const auto* bytes = std::get_if<rtc::binary>(&value);
                if (!bytes || bytes->size() < 16 || (*bytes)[1] != std::byte{205}) return;
                const auto requested = (std::to_integer<unsigned>((*bytes)[12]) << 8) | std::to_integer<unsigned>((*bytes)[13]);
                if (requested != 4) return;
                ++videoNacks;
                Bytes resend;
                { std::lock_guard<std::mutex> lock(mutex); resend = repairRtx; }
                if (resend.empty()) return;
                // The recovery arrives after the old 20 ms reorder deadline.
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                video->send(resend.data(), resend.size());
            });
            rtc::Description::Audio sound("1", rtc::Description::Direction::SendOnly);
            sound.addOpusCodec(111);
            sound.addSSRC(2, "fixture-audio");
            audio = peer->addTrack(sound);
        }
        peer->onLocalDescription([this, type](rtc::Description description) {
            send(sockets[1], 1081, Writer{}.number(1, type).text(2, static_cast<std::string>(description)).number(3, 42).bytes);
        });
        peer->onLocalCandidate([this, type](rtc::Candidate candidate) {
            const Json object{{"candidate",static_cast<std::string>(candidate)},{"sdpMid",candidate.mid()}};
            send(sockets[1], 1082, Writer{}.number(1,type).text(2,object.dump()).bytes);
        });
        peer->onDataChannel([this](std::shared_ptr<rtc::DataChannel> channel) {
            input = channel;
            channel->onMessage([this, channel](rtc::message_variant value) {
                try {
                    for (const auto& frame : frames(std::get<rtc::binary>(value))) {
                        if (frame.type == 789) {
                            const Message init(frame.payload);
                            assert(init.number(2) == 2);
                            ++inputInits;
                            const auto accepted = stream::vk::frame(11);
                            channel->send(accepted.data(), accepted.size());
                        } else if (frame.type == 3880) {
                            ++inputPackets;
                            if (acknowledgeInput) {
                                const auto compressed = Message(frame.payload).data(1);
                                assert(compressed.size() > 11 && compressed[2] == std::byte{1});
                                const Bytes raw(compressed.begin() + 7, compressed.end() - 4);
                                const auto mask = std::to_integer<unsigned>(raw.at(17));
                                const auto countOffset = 18 + ((mask & 1) ? 30 : 0) + ((mask & 2) ? 2 : 0) + ((mask & 4) ? 27 : 0);
                                const auto latestEvent = readLittle(raw, countOffset + 1);
                                const auto report = stream::vk::frame(1061, Writer{}.number(1, latestEvent).number(2, 42).number(3, 1).bytes);
                                channel->send(report.data(), report.size());
                            }
                        }
                    }
                } catch (...) { failed = true; }
            });
        });
        auto sdp = message.text(2);
        const auto cloudgaming = sdp.find("cloudgaming:");
        if (cloudgaming != std::string::npos) sdp.erase(cloudgaming);
        peer->setRemoteDescription(rtc::Description(sdp, "offer"));
        peer->setLocalDescription(rtc::Description::Type::Answer);
    }
    void redirect(unsigned gamePort) {
        send(sockets[0], 2053, Writer{}.number(1,1).data(2,Bytes{std::byte{1}}).number(3,gamePort)
            .data(4,Bytes{std::byte{2}}).text(5,"localhost").number(6,2).number(7,3).text(23,"localhost").bytes);
    }
    void pump(unsigned gamePort) {
        std::deque<Incoming> events;
        { std::lock_guard<std::mutex> lock(mutex); events.swap(incoming); }
        for (const auto& event : events) {
            const Message message(event.frame.payload);
            const auto role = event.role;
            switch (event.frame.type) {
                case 17:
                    if (role == 1) {
                        assert(message.number(2) == 1);
                        gameCapabilitiesReceived = true;
                    }
                    send(sockets[role], 17);
                    break;
                case 1801:
                    assert(role == 0 && message.number(1) == 0 && message.number(2) == 1);
                    break;
                case 1809:
                    assert(role == 0 && message.number(1) == 6);
                    platformReceived = true;
                    break;
                case 1797: send(sockets[0], 2054, Writer{}.number(1, ClientVersion).number(2, 0).bytes); break;
                case 1799:
                    send(sockets[0], 2049);
                    if (fastRedirect) { redirect(gamePort); break; }
                    send(sockets[0], 2051, Writer{}
                        .data(1, Writer{}.text(1,"localhost").number(2,pingPort).number(3,11).bytes)
                        .data(1, Writer{}.text(1,"localhost").number(2,stalledPingPort).number(3,12).bytes).bytes);
                    break;
                case 1795: {
                    const auto pings = message.repeated(1);
                    assert(pings.size() == 2);
                    const Message echoed(pings[0]), stalled(pings[1]);
                    assert(echoed.number(3) == 11 && echoed.number(2) >= 10000 && echoed.number(2) < 500000);
                    assert(stalled.number(3) == 12 && stalled.number(2) == INT32_MAX);
                    assert(pingPackets == 10);
                    pingsReceived = true;
                    redirect(gamePort);
                    break;
                }
                case 769:
                    if (closeGameOnAuth) { send(sockets[1], 22); sockets[1]->close(); }
                    else send(sockets[1], 1025);
                    break;
                case 1804: send(sockets[0], 2062); break;
                case 792: offer(message); break;
                case 793: {
                    const auto type = message.number(1);
                    const auto object = Json::parse(message.text(2));
                    peers[type]->addRemoteCandidate(rtc::Candidate(object.at("candidate").get<std::string>(), object.at("sdpMid").get<std::string>()));
                    break;
                }
                case 21:
                    if (receipt) assert(receipt->outcome() == fog::vkplay::StopOutcome::Pending);
                    ++closeRequests;
                    send(sockets[role], 22);
                    break;
                default: break;
            }
        }
    }
};
std::uint64_t inputMetric(const stream::VkStreamingClient& client, const std::string& key) {
    const auto text = client.diagnostics();
    const auto begin = text.find(key + "=");
    assert(begin != std::string::npos);
    return std::stoull(text.substr(begin + key.size() + 1));
}
void browserAnswerCodecFixture() {
    std::ifstream file("tests/fixtures/vk_browser_answer_codecs.json");
    assert(file);
    const auto fixture = Json::parse(file);
    std::string payloads, attributes;
    for (const auto& entry : fixture.at("codecs")) {
        const auto pt = entry.at("pt").is_string() ? entry.at("pt").get<std::string>() : std::to_string(entry.at("pt").get<int>());
        if (entry.contains("codec")) {
            payloads += " " + pt;
            attributes += "a=rtpmap:" + pt + " " + entry.at("codec").get<std::string>() + "/90000\r\n";
        } else if (entry.contains("feedback")) {
            attributes += "a=rtcp-fb:" + pt + " " + entry.at("feedback").get<std::string>() + "\r\n";
        } else if (entry.contains("fmtp") && !entry.at("fmtp").empty()) {
            attributes += "a=fmtp:" + pt + " ";
            bool first = true;
            for (const auto& parameter : entry.at("fmtp").items()) {
                if (!first) attributes += ";";
                first = false;
                attributes += parameter.key() + "=" + parameter.value().get<std::string>();
            }
            attributes += "\r\n";
        }
    }
    const auto answer = "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF" + payloads + "\r\na=mid:0\r\na=sendonly\r\n" + attributes;
    const auto filtered = stream::protocol::filterOffer(answer, stream::VideoCodec::H264);
    const auto config = stream::protocol::videoRepairConfig(filtered);
    assert(stream::protocol::offeredVideoCodec(filtered) == stream::VideoCodec::H264);
    assert(config.media.size() == 4 && config.media.count(118) && config.media.count(116) && config.nack());
    assert(config.rtx.size() == 4 && config.rtx.at(119) == 118 && config.rtx.at(117) == 116);
    assert(filtered.find("red/90000") == std::string::npos && filtered.find("ulpfec/90000") == std::string::npos);
    bool rejected = false;
    try {
        (void)stream::protocol::filterOffer("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=sendonly\r\na=rtpmap:96 VP8/90000\r\n", stream::VideoCodec::H264);
    } catch (const stream::protocol::Error&) { rejected = true; }
    assert(rejected);
    rejected = false;
    try {
        (void)stream::protocol::filterOffer("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 118\r\na=sendonly\r\na=rtpmap:118 H264/90000\r\na=fmtp:118 packetization-mode=2\r\n", stream::VideoCodec::H264);
    } catch (const stream::protocol::Error&) { rejected = true; }
    assert(rejected);
    std::cout << "VK real sanitized browser codec table retains dynamic H264/RTX, rejects unsupported video/packetization\n";
}
void realTlsCertificateRejection(const std::string& caPath, unsigned port) {
    // The separate Python TLS fixture avoids collecting server-side SDK logs.
    // The certificate is trusted, but its localhost SAN does not match this IP.
    stream::VkStreamingClient client("playkey:///?host=127.0.0.1&port=" + std::to_string(port) + "&token=fixture", caPath);
    assert(client.start({}));
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    while (Clock::now() < deadline) {
        const auto current = client.diagnostics();
        if (!client.error().empty() && current.find("managerError=tls") != std::string::npos &&
            current.find("tlsHandshakeLast=1") != std::string::npos) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto diagnostic = client.diagnostics();
    if (diagnostic.find("tlsHandshakeLast=1") == std::string::npos || diagnostic.find("managerError=tls") == std::string::npos)
        std::cerr << diagnostic << " failure=" << client.error() << '\n';
    assert(!client.ready() && !client.error().empty());
    assert(diagnostic.find("managerError=tls") != std::string::npos);
    assert(inputMetric(client, "tlsHandshakeErrors") >= 1);
    assert(inputMetric(client, "tlsHandshakeLast") == 1);
    assert(diagnostic.find("127.0.0.1") == std::string::npos && diagnostic.find("fixture") == std::string::npos);
    client.close();
    std::cout << "VK real verified TLS hostname rejection classified Certificate1 without raw SDK log\n";
}
void signalingDiagnostics(const rtc::WebSocketServerConfiguration& config, const std::string& caPath) {
    rtc::WebSocketServer server(config);
    std::mutex mutex;
    std::vector<std::shared_ptr<rtc::WebSocket>> sockets;
    server.onClient([&](std::shared_ptr<rtc::WebSocket> socket) {
        { std::lock_guard<std::mutex> lock(mutex); sockets.push_back(socket); }
        socket->onMessage([socket](rtc::message_variant value) {
            for (const auto& message : frames(std::get<rtc::binary>(value)))
                if (message.type == 21) send(socket, 22);
        });
    });
    const std::array<std::pair<const char*, const char*>, 6> cases{{
        {"TCP connection failed", "tcp"}, {"TLS connection failed", "tls"},
        {"WebSocket connection failed", "websocket"}, {"Connection timed out", "timeout"},
        {"TLS connection failed token=secret-error-value https://private.example/launch", "other"},
        {"Connection timed out", "timeout"}
    }};
    for (unsigned index = 0; index < cases.size(); ++index) {
        stream::VkStreamingClient client("playkey:///?host=localhost&port=" + std::to_string(server.port()) + "&token=secret-launch-token", caPath);
        assert(client.start({}));
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (client.diagnostics().find("managerOpened=1") == std::string::npos && Clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto before = client.diagnostics();
        assert(before.find("managerAttempted=1") != std::string::npos);
        assert(before.find("managerPort=" + std::to_string(server.port())) != std::string::npos);
        assert(before.find("managerOpened=1") != std::string::npos);
        assert(before.find("managerError=none") != std::string::npos);
        assert(before.find("gameAttempted=0") != std::string::npos);
        std::string event;
        assert(client.pollControlDiagnostic(event));
        unsigned initialEvents = 1;
        while (client.pollControlDiagnostic(event)) assert(++initialEvents <= 2);
        const unsigned role = index == cases.size() - 1 ? 1 : 0;
        client.signalingErrorForTesting(role, cases[index].first);
        const auto diagnostic = client.diagnostics();
        const auto key = role == 0 ? "managerError=" : "gameError=";
        assert(diagnostic.find(std::string(key) + cases[index].second) != std::string::npos);
        assert(client.pollControlDiagnostic(event, true));
        assert(event.find("VK Play signaling ") == 0);
        assert(client.pollControlDiagnostic(event, true));
        assert(event.find("vk_rtp ") == 0);
        assert(!client.pollControlDiagnostic(event, true));
        for (const auto& value : {diagnostic, event, client.error()}) {
            assert(value.size() < 1024);
            assert(value.find("secret-") == std::string::npos);
            assert(value.find("https://") == std::string::npos);
            assert(value.find("localhost") == std::string::npos);
        }
        if (role == 1) assert(client.error().find("игровому серверу") != std::string::npos);
        client.close();
    }
    {
        stream::VkStreamingClient initial("playkey:///?host=localhost&port=" + std::to_string(server.port()) + "&token=fixture", caPath);
        assert(initial.start({}));
        const auto openDeadline = Clock::now() + std::chrono::seconds(3);
        while (initial.diagnostics().find("managerOpened=1") == std::string::npos && Clock::now() < openDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(initial.error().empty() && !initial.ready());
        initial.connectionAgeForTesting(121000000);
        const auto timeoutDeadline = Clock::now() + std::chrono::seconds(1);
        while (initial.error().empty() && Clock::now() < timeoutDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(initial.error() == "VK Play connection timed out");
        initial.close();
    }
    server.stop();
    { std::lock_guard<std::mutex> lock(mutex);
        for (auto& socket : sockets) { socket->resetCallbacks(); socket->close(); }
    }
}
void earlyGameCloseIsUnconfirmed(const rtc::WebSocketServerConfiguration& config, const std::string& caPath) {
    rtc::WebSocketServer manager(config), game(config);
    Fixture fixture;
    fixture.fastRedirect = fixture.closeGameOnAuth = true;
    fixture.receipt = std::make_shared<fog::vkplay::StopReceipt>(2, fog::vkplay::PendingLaunch{1,"fixture","fixture",fog::vkplay::LaunchPhase::Running});
    manager.onClient([&](std::shared_ptr<rtc::WebSocket> socket) { fixture.client(0,std::move(socket)); });
    game.onClient([&](std::shared_ptr<rtc::WebSocket> socket) { fixture.client(1,std::move(socket)); });
    stream::VkStreamingClient client("playkey:///?host=localhost&port=" + std::to_string(manager.port()) + "&token=fixture", caPath, fixture.receipt);
    assert(client.start({}));
    const auto deadline = Clock::now() + std::chrono::seconds(4);
    while (client.error().empty() && Clock::now() < deadline) {
        fixture.pump(game.port());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(!client.error().empty());
    assert(client.error() == "VK Play game signaling closed");
    assert(client.diagnostics().find("gameClosed=1") != std::string::npos);
    assert(fixture.receipt->outcome() == fog::vkplay::StopOutcome::Pending);
    std::atomic<bool> closed{false};
    std::thread closer([&] {client.close();closed=true;});
    while (!closed) {
        fixture.pump(game.port());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    closer.join();
    assert(fixture.receipt->outcome() == fog::vkplay::StopOutcome::Unconfirmed);
    for (auto& peer : fixture.peers) if (peer) {peer->resetCallbacks();peer->close();}
    for (auto& socket : fixture.sockets) if (socket) {socket->resetCallbacks();socket->close();}
}
void pingCancellation(const rtc::WebSocketServerConfiguration& config, const std::string& caPath) {
    rtc::WebSocketServer manager(config), stalled(config);
    Fixture fixture;
    fixture.pingPort = fixture.stalledPingPort = stalled.port();
    manager.onClient([&](std::shared_ptr<rtc::WebSocket> socket) { fixture.client(0, std::move(socket)); });
    std::mutex mutex;
    std::vector<std::shared_ptr<rtc::WebSocket>> sockets;
    std::atomic<unsigned> accepted{0};
    stalled.onClient([&](std::shared_ptr<rtc::WebSocket> socket) {
        std::lock_guard<std::mutex> lock(mutex);
        sockets.push_back(std::move(socket));
        ++accepted;
    });
    fixture.receipt = std::make_shared<fog::vkplay::StopReceipt>(3, fog::vkplay::PendingLaunch{1,"fixture","fixture",fog::vkplay::LaunchPhase::Running});
    stream::VkStreamingClient client("playkey:///?host=localhost&port=" + std::to_string(manager.port()) + "&token=fixture", caPath, fixture.receipt);
    assert(client.start({}));
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    while (!accepted && Clock::now() < deadline) {
        fixture.pump(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(accepted);
    const auto started = Clock::now();
    std::atomic<bool> closed{false};
    std::thread closer([&] { client.close(); closed = true; });
    while (!closed && Clock::now() - started < std::chrono::seconds(2)) {
        fixture.pump(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(closed);
    closer.join();
    assert(Clock::now() - started < std::chrono::seconds(1));
    assert(!fixture.pingsReceived && fixture.closeRequests > 0);
    assert(fixture.receipt->outcome() == fog::vkplay::StopOutcome::Unconfirmed);
    stalled.stop();
    { std::lock_guard<std::mutex> lock(mutex);
        for (auto& socket : sockets) { socket->resetCallbacks(); socket->close(); }
    }
    for (auto& socket : fixture.sockets) if (socket) { socket->resetCallbacks(); socket->close(); }
}
Bytes rtp(unsigned payloadType, unsigned sequence, unsigned timestamp, unsigned ssrc,
          std::initializer_list<unsigned> payload) {
    Bytes bytes(12);
    bytes[0] = std::byte{0x80};
    bytes[1] = std::byte(0x80 | payloadType);
    bytes[2] = std::byte(sequence >> 8);
    bytes[3] = std::byte(sequence & 255);
    for (unsigned i = 0; i < 4; ++i) {
        bytes[4 + i] = std::byte((timestamp >> (24 - 8 * i)) & 255);
        bytes[8 + i] = std::byte((ssrc >> (24 - 8 * i)) & 255);
    }
    for (auto byte : payload) bytes.push_back(std::byte(byte));
    return bytes;
}
}
int main(int argc, char** argv) {
    assert(argc == 4);
    browserAnswerCodecFixture();
    realTlsCertificateRejection(argv[1], static_cast<unsigned>(std::stoul(argv[3])));
    rtc::WebSocketServerConfiguration config;
    config.port = 0;
    config.enableTls = true;
    config.certificatePemFile = argv[1];
    config.keyPemFile = argv[2];
    config.bindAddress = "127.0.0.1";
    signalingDiagnostics(config, argv[1]);
    rtc::WebSocketServer manager(config), game(config), ping(config), stalledPing(config);
    Fixture fixture;
    fixture.pingPort = ping.port();
    fixture.stalledPingPort = stalledPing.port();
    std::mutex pingMutex;
    std::vector<std::shared_ptr<rtc::WebSocket>> pingSockets;
    const auto acceptPing = [&](std::shared_ptr<rtc::WebSocket> socket, bool echo) {
        { std::lock_guard<std::mutex> lock(pingMutex); pingSockets.push_back(socket); }
        if (echo) socket->onMessage([socket, &fixture](rtc::message_variant value) {
            ++fixture.pingPackets;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const auto& bytes = std::get<rtc::binary>(value);
            socket->send(bytes.data(), bytes.size());
        });
    };
    ping.onClient([&](std::shared_ptr<rtc::WebSocket> socket) { acceptPing(std::move(socket), true); });
    stalledPing.onClient([&](std::shared_ptr<rtc::WebSocket> socket) { acceptPing(std::move(socket), false); });
    manager.onClient([&fixture](std::shared_ptr<rtc::WebSocket> socket) { fixture.client(0, std::move(socket)); });
    game.onClient([&fixture](std::shared_ptr<rtc::WebSocket> socket) { fixture.client(1, std::move(socket)); });
    fixture.receipt = std::make_shared<fog::vkplay::StopReceipt>(1, fog::vkplay::PendingLaunch{1,"fixture","fixture",fog::vkplay::LaunchPhase::Running});
    stream::VkStreamingClient client("playkey:///?host=localhost&port=" + std::to_string(manager.port()) + "&token=fixture", argv[1], fixture.receipt);
    fog::video::Settings video;
    video.codec = stream::VideoCodec::H264;
    assert(client.configureVideo(video));
    assert(client.start({}));
    const auto deadline = Clock::now() + std::chrono::seconds(15);
    while (!client.ready() && client.error().empty() && Clock::now() < deadline) {
        fixture.pump(game.port());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!client.ready()) std::cerr << "status=" << client.status() << " error=" << client.error() << '\n';
    assert(client.ready() && fixture.inputInits > 0 && !fixture.failed && fixture.pingsReceived);
    assert(fixture.gameCapabilitiesReceived && fixture.platformReceived);
    assert(fixture.video && fixture.audio);
    const auto first = rtp(118, 1, 100, 1, {0x61, 0x22});
    const auto second = rtp(118, 2, 200, 1, {0x65, 0x11});
    fixture.video->send(first.data(), first.size());
    fixture.video->send(second.data(), second.size());
    const auto audio = rtp(111, 1, 960, 2, {0xf8, 0xff, 0xfe});
    fixture.audio->send(audio.data(), audio.size());
    const auto mediaDeadline = Clock::now() + std::chrono::seconds(2);
    stream::Packet videoPacket, audioPacket;
    bool hasVideo = false, hasAudio = false;
    while ((!hasVideo || !hasAudio) && Clock::now() < mediaDeadline) {
        if (!hasVideo) hasVideo = client.pollVideo(videoPacket);
        if (!hasAudio) hasAudio = client.pollAudio(audioPacket);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(hasVideo && hasAudio && videoPacket.timestamp == 200 && audioPacket.timestamp == 960);
    client.setDecoderWaitingForKeyframe(false);
    auto fragmentStart = rtp(118, 3, 300, 1, {0x7c, 0x81, 0x11});
    fragmentStart[1] &= std::byte{0x7f};
    const auto fragmentEnd = rtp(118, 5, 300, 1, {0x7c, 0x41, 0x33});
    auto retransmission = rtp(119, 1, 300, 3, {0, 4, 0x7c, 0x01, 0x22});
    retransmission[1] &= std::byte{0x7f};
    { std::lock_guard<std::mutex> lock(fixture.mutex); fixture.repairRtx = retransmission; }
    fixture.video->send(fragmentStart.data(), fragmentStart.size());
    fixture.video->send(fragmentEnd.data(), fragmentEnd.size());
    const auto repairDeadline = Clock::now() + std::chrono::seconds(2);
    bool repairedFrame = false;
    while (!repairedFrame && Clock::now() < repairDeadline) {
        repairedFrame = client.pollVideo(videoPacket);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!repairedFrame) std::cerr << client.videoDiagnostics() << '\n';
    assert(repairedFrame && videoPacket.timestamp == 300 && fixture.videoNacks > 0);
    assert(videoPacket.firstSequence == 3 && videoPacket.lastSequence == 5 && videoPacket.assembledOrdinal == 2);
    assert(videoPacket.firstPacketMs > 0 && videoPacket.lastPacketMs > videoPacket.firstPacketMs);
    assert(videoPacket.lastPacketMs <= videoPacket.assembledMs && videoPacket.assembledMs <= videoPacket.enqueueMs);
    const auto repairStats = client.videoDiagnostics();
    assert(repairStats.find("gaps=0") != std::string::npos);
    assert(repairStats.find("waitIdr=0") != std::string::npos);
    assert(repairStats.find("rtxRestored=1") != std::string::npos);
    assert(repairStats.find("118:n1,") != std::string::npos);
    assert(repairStats.find("119:a118,") != std::string::npos);
    std::cout << "VK actual PT118/RTX119 RTCP NACK + negotiated RTX repaired missing FU-A after50ms without IDR fallback\n";
    send(fixture.sockets[1], 1068, Writer{}.number(1, 2).text(2, "private-game-description").bytes);
    send(fixture.sockets[1], 1055, Writer{}.number(1, 90).text(2, "private-account-notice").bytes);
    const auto eventDeadline = Clock::now() + std::chrono::seconds(1);
    while (client.diagnostics().find("subscriptionSeconds=90 ") == std::string::npos && Clock::now() < eventDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto sessionDiagnostic = client.diagnostics();
    assert(sessionDiagnostic.find("sessionEvent=2 ") != std::string::npos);
    assert(sessionDiagnostic.find("subscriptionSeconds=90 ") != std::string::npos);
    assert(sessionDiagnostic.find("private-") == std::string::npos);
    // GAMECLOSED is informational; it must not close the launcher stream.
    assert(client.ready() && client.error().empty());
    client.pauseNextVideoTickForTesting();
    const auto pauseDeadline = Clock::now() + std::chrono::seconds(1);
    while (!client.videoTickPausedForTesting() && Clock::now() < pauseDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(client.videoTickPausedForTesting());
    // Cross a millisecond boundary after periodic's clock sample. A media
    // callback now starts an AU while the periodic worker remains paused.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    auto interleavedStart = rtp(118, 6, 400, 1, {0x7c, 0x81, 0x44});
    interleavedStart[1] &= std::byte{0x7f};
    const auto interleavedEnd = rtp(118, 7, 400, 1, {0x7c, 0x41, 0x55});
    fixture.video->send(interleavedStart.data(), interleavedStart.size());
    const auto callbackDeadline = Clock::now() + std::chrono::milliseconds(100);
    while (!client.videoAssemblyBytesForTesting() && Clock::now() < callbackDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(client.videoAssemblyBytesForTesting());
    // Return only after the resumed worker completes its real tickVideo call.
    assert(client.resumeVideoTickForTesting());
    const auto interleavedStats = client.videoDiagnostics();
    if (interleavedStats.find("timeout=0 ") == std::string::npos) std::cerr << interleavedStats << '\n';
    assert(interleavedStats.find("timeout=0 ") != std::string::npos);
    assert(interleavedStats.find("waitIdr=0 ") != std::string::npos);
    fixture.video->send(interleavedEnd.data(), interleavedEnd.size());
    const auto frameDeadline = Clock::now() + std::chrono::milliseconds(100);
    bool interleavedFrame = false;
    while (!interleavedFrame && Clock::now() < frameDeadline) {
        interleavedFrame = client.pollVideo(videoPacket);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(interleavedFrame && videoPacket.timestamp == 400 && videoPacket.firstSequence == 6 && videoPacket.lastSequence == 7);
    assert(!client.waitingForVideoKeyframe());
    std::cout << "VK periodic/media callback interleaving retains new FU-A without stale-clock timeout\n";
    client.connectionAgeForTesting(121000000);
    client.peerStateForTesting(2, static_cast<int>(rtc::PeerConnection::State::Disconnected));
    client.peerStateForTesting(3, static_cast<int>(rtc::PeerConnection::State::Connected));
    const auto mixedDeadline = Clock::now() + std::chrono::seconds(1);
    while (!client.disconnected() && Clock::now() < mixedDeadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(client.disconnected() && !client.ready());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    assert(client.error().empty());
    assert(!client.sendGamepad(stream::Gamepad{}));
    client.peerStateForTesting(2, static_cast<int>(rtc::PeerConnection::State::Connected));
    const auto recoveredDeadline = Clock::now() + std::chrono::seconds(1);
    while (!client.ready() && Clock::now() < recoveredDeadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(client.ready() && !client.disconnected() && client.error().empty());
    std::cout << "VK initial121s timeout retained; established121s transient disconnect survives\n";
    assert(client.sendInput(fog::remote::Key{true,"KeyA"}));
    assert(client.sendInput(fog::remote::UnicodeText{"Steam@example.test!"}));
    assert(!client.sendInput(fog::remote::UnicodeText{"\xd0\x90"}));
    stream::Gamepad pad;
    pad.buttons[0] = 1;
    assert(client.sendGamepad(pad));
    const auto inputDeadline = Clock::now() + std::chrono::seconds(2);
    while (!fixture.inputPackets && Clock::now() < inputDeadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(fixture.inputPackets > 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    assert(inputMetric(client, "inputAcks") > 0 && inputMetric(client, "inputAckRejected") == 0);
    fixture.acknowledgeInput = false;
    const auto packetsBefore = fixture.inputPackets.load();
    const auto ackBefore = inputMetric(client, "inputAcks");
    pad.axes[0] = 0.5f;
    for (unsigned frame = 0; frame < 60; ++frame) {
        assert(client.sendGamepad(pad));
        std::this_thread::sleep_for(std::chrono::milliseconds(17));
    }
    const auto unacknowledgedPackets = fixture.inputPackets.load() - packetsBefore;
    assert(unacknowledgedPackets >= 4 && unacknowledgedPackets <= 8);
    assert(inputMetric(client, "inputAcks") == ackBefore && inputMetric(client, "inputResends") > 0);
    fixture.acknowledgeInput = true;
    const auto ackDeadline = Clock::now() + std::chrono::seconds(2);
    while (inputMetric(client, "inputAcks") == ackBefore && Clock::now() < ackDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(inputMetric(client, "inputAcks") > ackBefore);
    const auto stablePackets = fixture.inputPackets.load();
    for (unsigned frame = 0; frame < 20; ++frame) {
        assert(client.sendGamepad(pad));
        std::this_thread::sleep_for(std::chrono::milliseconds(17));
    }
    assert(fixture.inputPackets == stablePackets);
    // close waits for peer confirmation, serviced by the fixture owner.
    std::atomic<bool> closed{false};
    std::thread closer([&] { client.close(); closed = true; });
    while (!closed) {
        fixture.pump(game.port());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    closer.join();
    assert(fixture.closeRequests > 0 && !client.ready());
    assert(fixture.receipt->outcome() == fog::vkplay::StopOutcome::Confirmed);
    for (auto& peer : fixture.peers) if (peer) { peer->resetCallbacks(); peer->close(); }
    ping.stop();
    stalledPing.stop();
    { std::lock_guard<std::mutex> lock(pingMutex);
        for (auto& socket : pingSockets) { socket->resetCallbacks(); socket->close(); }
    }
    for (auto& socket : fixture.sockets) if (socket) { socket->resetCallbacks(); socket->close(); }
    if (fixture.input) fixture.input->resetCallbacks();
    fixture.input.reset();
    earlyGameCloseIsUnconfirmed(config, argv[1]);
    pingCancellation(config, argv[1]);
    std::cout << "VK game21/22 confirms only after join; manager-only/early game22+close stay unconfirmed\n";
    std::cout << "VK ACK scheduling and bounded input counters, safe classified signaling diagnostics, Steam capability, parallel TLS zone probes, microsecond RTT, cancellation, local TLS signaling, two WebRTC peers, H264/Opus RTP, token ACK, input and close passed\n";
}
