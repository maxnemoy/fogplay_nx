#include "features/vkplay/infrastructure/vk_stream.hpp"
#include "features/vkplay/infrastructure/vk_input.hpp"
#include "features/vkplay/infrastructure/vk_tls_diagnostics.hpp"
#include "features/streaming/domain/h264_rtp.hpp"
#include "features/streaming/infrastructure/stream_protocol.hpp"
#include "features/streaming/infrastructure/video_rtp_handler.hpp"
#include <rtc/rtc.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace stream {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
std::uint64_t nowUs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now().time_since_epoch()).count());
}
enum class SignalingFailure { None, Tcp, Tls, WebSocket, Timeout, Other };
SignalingFailure classifySignalingFailure(const std::string& error) noexcept {
    if (error == "TCP connection failed") return SignalingFailure::Tcp;
    if (error == "TLS connection failed") return SignalingFailure::Tls;
    if (error == "WebSocket connection failed") return SignalingFailure::WebSocket;
    if (error == "Connection timed out") return SignalingFailure::Timeout;
    return SignalingFailure::Other;
}
const char* signalingFailureLabel(SignalingFailure failure) noexcept {
    switch (failure) {
        case SignalingFailure::None: return "none";
        case SignalingFailure::Tcp: return "tcp";
        case SignalingFailure::Tls: return "tls";
        case SignalingFailure::WebSocket: return "websocket";
        case SignalingFailure::Timeout: return "timeout";
        case SignalingFailure::Other: return "other";
    }
    return "other";
}
const char* signalingFailureMessage(unsigned role, SignalingFailure failure) noexcept {
    switch (failure) {
        case SignalingFailure::Tcp:
            return role == 0 ? "VK Play: не удалось подключиться к серверу управления." :
                               "VK Play: не удалось подключиться к игровому серверу.";
        case SignalingFailure::Tls:
            return role == 0 ? "VK Play: ошибка защищённого соединения с сервером управления." :
                               "VK Play: ошибка защищённого соединения с игровым сервером.";
        case SignalingFailure::WebSocket:
            return role == 0 ? "VK Play: сервер управления не открыл WebSocket-соединение." :
                               "VK Play: игровой сервер не открыл WebSocket-соединение.";
        case SignalingFailure::Timeout:
            return role == 0 ? "VK Play: истекло время подключения к серверу управления." :
                               "VK Play: истекло время подключения к игровому серверу.";
        case SignalingFailure::None:
        case SignalingFailure::Other:
            return role == 0 ? "VK Play: ошибка подключения к серверу управления." :
                               "VK Play: ошибка подключения к игровому серверу.";
    }
    return "VK Play: ошибка подключения.";
}
struct SignalingSocket {
    unsigned port = 0;
    bool attempted = false, opened = false, closed = false;
    std::uint32_t lastMessage = 0;
    SignalingFailure failure = SignalingFailure::None;
};
struct Event {
    enum class Type { SocketOpen, SocketData, SocketClosed, Failure, Description, Candidate, Peer, InputOpen, InputData, PingOpen, PingData, PingFailed
#ifdef VK_STREAM_TESTING
        , ConnectionAge
#endif
    };
    Type type;
    unsigned role = 0;
    vk::Bytes bytes;
    std::string text, mid;
    int state = 0;
    std::uint64_t receivedAt = 0;
    Event(Type value, unsigned source = 0) : type(value), role(source) {}
};
struct Shared {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Event> events;
    std::deque<fog::remote::Input> inputs;
    Gamepad pad{};
    bool padPending = false;
    std::size_t textQueued = 0;
    std::string state = "VK Play", failure;
    std::atomic<bool> stopped{false}, stopRequested{false}, ready{false}, inputReady{false}, disconnected{false}, pli{false};
    std::atomic<std::uint64_t> signalsReceived{0}, tlsHandshakeErrors{0};
    std::atomic<unsigned> tlsHandshakeLast{0};
    std::atomic<std::uint32_t> lastMessage{0}, lastRole{0};
    std::uint64_t inputSent = 0, inputRejected = 0, inputPackets = 0, inputResends = 0;
    std::uint64_t inputReports = 0, inputAcks = 0, inputAckRejected = 0, inputBufferedBytes = 0, inputBufferedMax = 0;
    std::uint64_t inputOldestMs = 0, inputAckIdleMs = 0;
    std::size_t inputPending = 0;
    unsigned sessionEvent = 4;
    std::uint64_t sessionEventCount = 0;
    std::int64_t subscriptionSeconds = -1;
    std::uint32_t inputLatestEvent = 0, inputConfirmedEvent = 0;
    int videoPeerState = 0, inputPeerState = 0;
    std::array<SignalingSocket, 2> signaling;
    std::uint64_t diagnosticRevision = 0, publishedDiagnosticRevision = 0;
    bool finalDiagnosticPublished = false;
    std::mutex mediaMutex;
    H264RtpAssembler assembler{VideoCodec::H264, [] { return nowUs() / 1000; }};
    RtpRepair repair;
    rtc::message_callback videoFeedback;
    std::uint64_t nackSendErrors = 0, pliRequests = 0;
    std::string rtpDiagnostic;
    std::uint64_t rtpRevision = 0, publishedRtpRevision = 0;
    std::deque<Packet> video, audio;
    std::size_t videoBytes = 0;
    std::atomic<bool> decoderWaiting{true};
    std::shared_ptr<MediaSignals> mediaSignals;
    void push(Event event) {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopped) return;
        if (events.size() >= 256) {
            failure = "VK Play event queue overflow";
            stopRequested = true;
        } else events.push_back(std::move(event));
        wake.notify_one();
    }
    void fail(const char* message) {
        std::lock_guard<std::mutex> lock(mutex);
        if (failure.empty()) failure = message;
        state = "VK Play connection failed";
        ready = false;
        inputReady = false;
        stopRequested = true;
        ++diagnosticRevision;
        wake.notify_one();
        mediaSignals->notifyAll();
    }
    void signalingFailed(unsigned role, SignalingFailure error) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (role < signaling.size() && signaling[role].failure == SignalingFailure::None) {
                signaling[role].failure = error;
                ++diagnosticRevision;
            }
        }
        fail(signalingFailureMessage(role, error));
    }
    void status(const char* value) {
        std::lock_guard<std::mutex> lock(mutex);
        state = value;
    }
    // The caller holds mutex so a published event and its revision agree.
    std::string diagnosticsLocked() const {
        const auto& manager = signaling[0];
        const auto& game = signaling[1];
        return "vk_signals=" + std::to_string(signalsReceived.load()) +
            " managerAttempted=" + std::to_string(manager.attempted) +
            " managerPort=" + std::to_string(manager.port) +
            " managerOpened=" + std::to_string(manager.opened) +
            " managerClosed=" + std::to_string(manager.closed) +
            " managerMessage=" + std::to_string(manager.lastMessage) +
            " managerError=" + signalingFailureLabel(manager.failure) +
            " gameAttempted=" + std::to_string(game.attempted) +
            " gamePort=" + std::to_string(game.port) +
            " gameOpened=" + std::to_string(game.opened) +
            " gameClosed=" + std::to_string(game.closed) +
            " gameMessage=" + std::to_string(game.lastMessage) +
            " gameError=" + signalingFailureLabel(game.failure) +
            " peer2State=" + std::to_string(videoPeerState) +
            " peer3State=" + std::to_string(inputPeerState) +
            " ready=" + std::to_string(ready.load() && !stopRequested.load()) +
            " inputReady=" + std::to_string(inputReady.load()) +
            " disconnected=" + std::to_string(disconnected.load()) +
            " lastRole=" + std::to_string(lastRole.load()) +
            " lastMessage=" + std::to_string(lastMessage.load()) +
            " sessionEvent=" + std::to_string(sessionEvent) +
            " sessionEventCount=" + std::to_string(sessionEventCount) +
            " subscriptionSeconds=" + std::to_string(subscriptionSeconds) +
            " inputSent=" + std::to_string(inputSent) +
            " tlsHandshakeErrors=" + std::to_string(tlsHandshakeErrors.load()) +
            " tlsHandshakeLast=" + std::to_string(tlsHandshakeLast.load()) +
            " inputRejected=" + std::to_string(inputRejected) +
            " inputPackets=" + std::to_string(inputPackets) +
            " inputResends=" + std::to_string(inputResends) +
            " inputReports=" + std::to_string(inputReports) +
            " inputAcks=" + std::to_string(inputAcks) +
            " inputAckRejected=" + std::to_string(inputAckRejected) +
            " inputPending=" + std::to_string(inputPending) +
            " inputOldestMs=" + std::to_string(inputOldestMs) +
            " inputAckIdleMs=" + std::to_string(inputAckIdleMs) +
            " inputLatestEvent=" + std::to_string(inputLatestEvent) +
            " inputConfirmedEvent=" + std::to_string(inputConfirmedEvent) +
            " inputBufferedBytes=" + std::to_string(inputBufferedBytes) +
            " inputBufferedMax=" + std::to_string(inputBufferedMax);
    }
    bool normalizeVideo(rtc::binary& packet, bool control) {
        std::lock_guard<std::mutex> lock(mediaMutex);
        if (stopped) return false;
        if (control) return repair.acceptControl(packet);
        const auto now = nowUs() / 1000;
        return repair.normalize(packet, [this, now](std::uint16_t sequence) {
            return assembler.missingSequence(sequence) || assembler.requestedSequence(sequence, now);
        });
    }
    void transmitNack(vk::Bytes packet, const rtc::message_callback& send) {
        if (packet.empty() || !send) return;
        try { send(rtc::make_message(std::move(packet), rtc::Message::Control)); }
        catch (...) { std::lock_guard<std::mutex> lock(mediaMutex); ++nackSendErrors; }
    }
    void receiveVideo(const std::byte* bytes, std::size_t size, std::uint64_t receivedMs,
                      const rtc::message_callback& send) {
        if (stopped) return;
        vk::Bytes feedback;
        {
            std::lock_guard<std::mutex> lock(mediaMutex);
            videoFeedback = send;
            const auto now = nowUs() / 1000;
            assembler.receive(bytes, size, now, 8, receivedMs);
            drainVideo();
            feedback = repair.nack(assembler.takeNacks(now));
        }
        transmitNack(std::move(feedback), send);
    }
    void tickVideo() {
        vk::Bytes feedback;
        rtc::message_callback send;
        {
            std::lock_guard<std::mutex> lock(mediaMutex);
            // RTP callbacks can start an AU while periodic processes input.
            // Sample under the same lock so its time cannot predate that AU.
            const auto now = nowUs() / 1000;
            feedback = repair.nack(assembler.takeNacks(now));
            assembler.tick(now, 8);
            drainVideo();
            send = videoFeedback;
        }
        transmitNack(std::move(feedback), send);
    }
    std::string rtpDiagnostics() {
        std::lock_guard<std::mutex> lock(mediaMutex);
        const auto& stats = assembler.stats();
        return "vk_rtp received=" + std::to_string(stats.received) +
            " gaps=" + std::to_string(stats.gaps) + " missing=" + std::to_string(stats.missing) +
            " reordered=" + std::to_string(stats.reordered) + " late=" + std::to_string(stats.late) +
            " malformed=" + std::to_string(stats.malformed) + " foreignSsrc=" + std::to_string(stats.foreignSsrc) +
            " pressure=" + std::to_string(stats.pressure) + " timeout=" + std::to_string(stats.timeout) +
            " waitIdr=" + std::to_string(assembler.waiting()) + " auOut=" + std::to_string(stats.emitted) +
            " nackPackets=" + std::to_string(assembler.numericSnapshot().nackPackets) +
            " repaired=" + std::to_string(assembler.repairedPackets()) +
            " pliRequests=" + std::to_string(pliRequests) + " nackSendErrors=" + std::to_string(nackSendErrors) +
            repair.diagnostics();
    }
    void drainVideo() {
        H264RtpAssembler::Frame frame;
        while (assembler.poll(frame)) {
            if (video.size() >= 8 || frame.data.size() > 8 * 1024 * 1024 - videoBytes) {
                video.clear();
                videoBytes = 0;
                assembler.requestResync(nowUs() / 1000);
                pli = true;
                decoderWaiting = true;
                break;
            }
            Packet packet;
            packet.kind = Kind::Video;
            packet.data = std::move(frame.data);
            packet.timestamp = frame.timestamp;
            packet.firstSequence = frame.firstSequence;
            packet.lastSequence = frame.lastSequence;
            packet.firstPacketMs = frame.firstPacketMs;
            packet.lastPacketMs = frame.lastPacketMs;
            packet.assembledMs = frame.assembledMs;
            packet.assembledOrdinal = frame.assembledOrdinal;
            packet.enqueueMs = nowUs() / 1000;
            videoBytes += packet.data.size();
            video.push_back(std::move(packet));
            mediaSignals->video.notify();
        }
    }
};
template <typename Work> void callback(const std::weak_ptr<Shared>& weak, Work work) noexcept {
    if (auto shared = weak.lock()) {
        if (shared->stopped) return;
        try { work(*shared); }
        catch (...) { shared->fail("VK Play callback failed"); }
    }
}
}

struct VkStreamingClient::Impl {
    struct Peer {
        std::shared_ptr<rtc::PeerConnection> connection;
        bool offered = false, answered = false, connected = false;
        rtc::PeerConnection::State state = rtc::PeerConnection::State::New;
        std::vector<std::pair<std::string, std::string>> pendingIce, localIce;
    };
    struct PingProbe {
        std::shared_ptr<rtc::WebSocket> socket;
        std::uint64_t serverId = 0, sentAt = 0, nextAt = 0, totalUs = 0;
        unsigned sent = 0, replies = 0, result = INT32_MAX;
        bool opened = false, finished = false, awaitingEcho = false;
    };
    std::vector<PingProbe> probes;
    bool probesActive = false;
    int probeEpoch = 0;
    std::string playUrl, caPath;
    std::shared_ptr<fog::vkplay::StopReceipt> stopReceipt;
    bool gameStopConfirmed = false;
    fog::video::Settings videoSettings;
    std::shared_ptr<Shared> shared;
    std::thread worker;
    vk::Launch launch;
    std::array<std::shared_ptr<rtc::WebSocket>, 2> sockets;
    std::array<bool, 2> socketOpened{}, expectedClose{}, closeConfirmed{}, closeRequested{};
    std::array<std::uint64_t, 2> closeRequestedAt{};
    std::array<Peer, 4> peers;
    std::shared_ptr<rtc::DataChannel> channel;
    std::shared_ptr<rtc::Track> videoTrack, audioTrack;
    vk::Bytes playPayload;
    vk::InputEncoder encoder;
    bool hasToken = false, offersStarted = false, established = false;
    std::uint64_t startedAt = 0, keepaliveAt = 0, initAt = 0, pliAt = 0;
    std::deque<char> typedText;
    std::uint64_t typedAt = 0, inputDiagnosticAt = 0, inputAckAt = 0;
    std::uint32_t lastSentEvent = 0;
#ifdef VK_STREAM_TESTING
    // One-shot periodic/media callback interleaving, absent from device builds.
    // 0 idle, 1 armed, 2 worker paused, 3 release requested.
    std::atomic<unsigned> videoTickBarrier{0};
#endif

    Impl(std::string url, std::string ca, std::shared_ptr<fog::vkplay::StopReceipt> receipt)
        : playUrl(std::move(url)), caPath(std::move(ca)), stopReceipt(std::move(receipt)) {
        videoSettings.codec = VideoCodec::H264;
    }
    void send(unsigned role, std::uint32_t type, const vk::Bytes& payload = {}) {
        const auto& socket = sockets.at(role);
        if (!socket || !socket->isOpen()) throw std::runtime_error("VK signaling unavailable");
        const auto bytes = vk::frame(type, payload);
        // false means accepted into the library's bounded send buffer.
        socket->send(bytes.data(), bytes.size());
    }
    void openSocket(unsigned role, const std::string& host, unsigned port) {
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            shared->signaling.at(role).port = port;
            shared->signaling.at(role).attempted = true;
            ++shared->diagnosticRevision;
        }
        rtc::WebSocketConfiguration config;
        if (!caPath.empty()) config.caCertificatePemFile = caPath;
        config.connectionTimeout = std::chrono::milliseconds(15000);
        config.maxMessageSize = vk::MaxMessage + 8;
        auto socket = std::make_shared<rtc::WebSocket>(config);
        sockets[role] = socket;
        const std::weak_ptr<Shared> weak(shared);
        socket->onOpen([weak, role] {
            callback(weak, [role](Shared& state) {
                {
                    std::lock_guard<std::mutex> lock(state.mutex);
                    state.signaling.at(role).opened = true;
                    ++state.diagnosticRevision;
                }
                state.push(Event(Event::Type::SocketOpen, role));
            });
        });
        socket->onClosed([weak, role] {
            callback(weak, [role](Shared& state) { state.push(Event(Event::Type::SocketClosed, role)); });
        });
        socket->onError([weak, role](std::string error) {
            const auto failure = classifySignalingFailure(error);
            callback(weak, [role, failure](Shared& state) { state.signalingFailed(role, failure); });
        });
        socket->onMessage([weak, role](rtc::message_variant value) {
            callback(weak, [role, &value](Shared& state) {
                auto* bytes = std::get_if<rtc::binary>(&value);
                if (!bytes || bytes->size() > vk::MaxMessage + 8) {
                    state.fail("Invalid VK Play signaling message");
                    return;
                }
                Event event(Event::Type::SocketData, role);
                event.receivedAt = nowUs();
                event.bytes = std::move(*bytes);
                state.push(std::move(event));
            });
        });
        try { socket->open(vk::socketUrl(host, port)); }
        catch (...) {
            shared->signalingFailed(role, SignalingFailure::Other);
            throw;
        }
    }
    void initializePeers() {
        const std::weak_ptr<Shared> weak(shared);
        for (const auto type : {2u, 3u}) {
            rtc::Configuration config;
            config.disableAutoNegotiation = true;
            config.iceServers.emplace_back("stun:stun.l.google.com:19302");
            auto peer = std::make_shared<rtc::PeerConnection>(config);
            peers[type].connection = peer;
            peer->onLocalDescription([weak, type](rtc::Description description) {
                callback(weak, [type, &description](Shared& state) {
                    Event event(Event::Type::Description, type);
                    event.text = static_cast<std::string>(description);
                    state.push(std::move(event));
                });
            });
            peer->onLocalCandidate([weak, type](rtc::Candidate candidate) {
                callback(weak, [type, &candidate](Shared& state) {
                    const auto wire = static_cast<std::string>(candidate);
                    if (wire.find(" udp ") == std::string::npos && wire.find(" UDP ") == std::string::npos) return;
                    Event event(Event::Type::Candidate, type);
                    event.text = wire;
                    event.mid = candidate.mid();
                    state.push(std::move(event));
                });
            });
            peer->onStateChange([weak, type](rtc::PeerConnection::State value) {
                callback(weak, [type, value](Shared& state) {
                    Event event(Event::Type::Peer, type);
                    event.state = static_cast<int>(value);
                    state.push(std::move(event));
                });
            });
        }
        rtc::DataChannelInit init;
        init.reliability.unordered = true;
        init.reliability.maxPacketLifeTime = std::chrono::milliseconds(1);
        channel = peers[3].connection->createDataChannel("InputStream", init);
        channel->onOpen([weak] {
            callback(weak, [](Shared& state) { state.push(Event(Event::Type::InputOpen)); });
        });
        channel->onClosed([weak] {
            callback(weak, [](Shared& state) { state.fail("VK Play input channel closed"); });
        });
        channel->onError([weak](std::string) {
            callback(weak, [](Shared& state) { state.fail("VK Play input channel failed"); });
        });
        channel->onMessage([weak](rtc::message_variant value) {
            callback(weak, [&value](Shared& state) {
                auto* bytes = std::get_if<rtc::binary>(&value);
                if (!bytes || bytes->size() > vk::MaxMessage) {
                    state.fail("Invalid VK Play input response");
                    return;
                }
                Event event(Event::Type::InputData);
                event.bytes = std::move(*bytes);
                state.push(std::move(event));
            });
        });
        rtc::Description::Video video("0", rtc::Description::Direction::RecvOnly);
        video.addH264Codec(102, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640c1f");
        video.addH264Codec(104, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f");
        video.addRtxCodec(103, 102, 90000);
        video.addRtxCodec(105, 104, 90000);
        video.setBitrate(videoSettings.bitrateMbps * 1000);
        videoTrack = peers[2].connection->addTrack(video);
        auto receiver = std::make_shared<rtc::RtcpReceivingSession>();
        auto handler = std::make_shared<VideoRtpHandler>(receiver,
            [weak](rtc::binary& packet, bool control) {
                bool accepted = false;
                callback(weak, [&packet, control, &accepted](Shared& state) { accepted = state.normalizeVideo(packet, control); });
                return accepted;
            },
            [weak](const std::byte* bytes, std::size_t size, std::uint64_t arrived,
                   const rtc::message_callback& send) {
                callback(weak, [bytes, size, arrived, &send](Shared& state) { state.receiveVideo(bytes, size, arrived, send); });
            });
        videoTrack->setMediaHandler(handler);
        rtc::Description::Audio audio("1", rtc::Description::Direction::RecvOnly);
        audio.addOpusCodec(111, "minptime=10;useinbandfec=1;stereo=1;sprop-stereo=1");
        audioTrack = peers[2].connection->addTrack(audio);
        auto opus = std::make_shared<rtc::OpusRtpDepacketizer>();
        opus->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
        audioTrack->setMediaHandler(opus);
        audioTrack->onFrame([weak](rtc::binary bytes, rtc::FrameInfo info) {
            callback(weak, [&bytes, info](Shared& state) {
                if (bytes.empty() || bytes.size() > 8192) return;
                Packet packet;
                packet.kind = Kind::Audio;
                packet.data = std::move(bytes);
                packet.timestamp = info.timestamp;
                packet.enqueueMs = nowUs() / 1000;
                std::lock_guard<std::mutex> lock(state.mediaMutex);
                if (state.audio.size() >= 100) state.audio.pop_front();
                state.audio.push_back(std::move(packet));
                state.mediaSignals->audio.notify();
            });
        });
    }
    void sendCandidate(unsigned type, const std::string& candidate, const std::string& mid) {
        const Json object{{"candidate", candidate}, {"sdpMid", mid}, {"sdpMLineIndex", mid == "1" ? 1 : 0}};
        send(1, 793, vk::Writer{}.number(1, type).text(2, object.dump()).bytes);
    }
    void inputSend(unsigned type, const vk::Bytes& payload = {}) {
        if (!channel || !channel->isOpen()) return;
        const auto buffered = channel->bufferedAmount();
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            shared->inputBufferedBytes = buffered;
            shared->inputBufferedMax = std::max<std::uint64_t>(shared->inputBufferedMax, buffered);
            if (buffered > 21000) { ++shared->inputRejected; return; }
        }
        const auto bytes = vk::frame(type, payload);
        channel->send(bytes.data(), bytes.size());
        std::lock_guard<std::mutex> lock(shared->mutex);
        ++shared->inputSent;
        if (type == 3880) {
            ++shared->inputPackets;
            if (lastSentEvent == encoder.latestEventId()) ++shared->inputResends;
            lastSentEvent = encoder.latestEventId();
        }
    }
    void publishInputDiagnostics(std::uint64_t now) {
        if (now - inputDiagnosticAt < 5000000) return;
        inputDiagnosticAt = now;
        const auto buffered = channel ? channel->bufferedAmount() : 0;
        const auto rtp = shared->rtpDiagnostics();
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->inputPending = encoder.pendingEvents();
        shared->inputOldestMs = encoder.oldestPendingAgeMs(now);
        shared->inputLatestEvent = encoder.latestEventId();
        shared->inputConfirmedEvent = encoder.confirmedEventId();
        shared->inputAckIdleMs = (now - (inputAckAt ? inputAckAt : startedAt)) / 1000;
        shared->inputBufferedBytes = buffered;
        shared->inputBufferedMax = std::max(shared->inputBufferedMax, shared->inputBufferedBytes);
        ++shared->diagnosticRevision;
        shared->rtpDiagnostic = rtp;
        ++shared->rtpRevision;
    }
    void dispatch(unsigned role, const vk::Frame& frame) {
        const auto type = frame.type;
        shared->lastMessage = type;
        shared->lastRole = role;
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            shared->signaling[role].lastMessage = type;
        }
        if (type == 4) return;
        if (type == 22) { if (closeRequested[role]) closeConfirmed[role] = true; return; }
        if (type == 2 || type == 5 || type == 18) throw std::runtime_error("VK protocol rejected");
        if (type == 20) throw std::runtime_error("VK server ended connection");
        const vk::Message data(frame.payload);
        if (role == 0) {
            switch (type) {
                case 3:
                    send(0, 17, vk::Writer{}.text(1, "UDP_INPUTS").bytes);
                    return;
                case 17: {
                    send(0, 1798, vk::Writer{}.number(1, launch.language == "ru" ? 2 : 1).bytes);
                    const auto width = vk::Writer{}.text(1, "monitor-width-1").text(2, "1280").bytes;
                    const auto height = vk::Writer{}.text(1, "monitor-height-1").text(2, "720").bytes;
                    send(0, 1800, vk::Writer{}.data(1, width).data(1, height).bytes);
                    send(0, 1801, vk::Writer{}.number(1, 0).number(2, 1).bytes);
                    send(0, 1809, vk::Writer{}.number(1, 6).bytes);
                    send(0, 1797, vk::Writer{}.text(1, "webrtc-mailru").number(2, vk::ClientVersion).bytes);
                    return;
                }
                case 2054:
                    if (data.number(2) && data.number(1) != vk::ClientVersion)
                        throw std::runtime_error("VK protocol update required");
                    if (!launch.exe.empty()) send(0, 1806, vk::Writer{}.text(1, "--exe-cmd-line=" + launch.exe).bytes);
                    if (!launch.settings.empty()) send(0, 1808, vk::Writer{}.text(1, launch.settings).bytes);
                    send(0, 1799, vk::Writer{}.text(1, launch.token).number(2, 0).bytes);
                    return;
                case 2049: shared->status("VK Play authenticated"); return;
                case 2050: throw std::runtime_error("VK authentication rejected");
                case 2051: pingServers(data); return;
                case 2052: throw std::runtime_error("VK servers busy");
                case 2053:
                    if (!playPayload.empty()) throw std::runtime_error("Repeated VK server redirection");
                    for (const auto field : {1u, 2u, 3u, 4u, 5u, 6u, 7u})
                        if (!data.has(field)) throw std::runtime_error("Incomplete VK server redirection");
                    playPayload = frame.payload;
                    initializePeers();
                    openSocket(1, vk::serverHost(data, 5, 22, 23), static_cast<unsigned>(data.number(3)));
                    shared->status("Connecting to VK Play server");
                    return;
                case 2062:
                    send(0, 20);
                    expectedClose[0] = true;
                    sockets[0]->close();
                    return;
                case 2059: case 2065: shared->status("Waiting in VK Play queue"); return;
                case 2057: case 2058: case 2060: shared->status("Preparing VK Play computer"); return;
                default: return;
            }
        }
        switch (type) {
            case 3: return;
            case 1025:
                // Game Capabilities field 2 requests Steam Big Picture. The
                // manager's platform remains WebRTC (1809 field 1 = 6).
                send(1, 17, vk::Writer{}.number(2, 1).bytes);
                return;
            case 17:
                if (offersStarted) throw std::runtime_error("Repeated VK negotiation");
                offersStarted = true;
                peers[2].connection->setLocalDescription(rtc::Description::Type::Offer);
                peers[3].connection->setLocalDescription(rtc::Description::Type::Offer);
                shared->status("Negotiating VK Play video");
                return;
            case 1081: answer(data); return;
            case 1082: remoteCandidate(data); return;
            case 1068: {
                // Numeric GAME_SESSION_EVENT only; remote descriptions may
                // contain account or game details and are never retained.
                const auto value = data.number(1);
                std::lock_guard<std::mutex> lock(shared->mutex);
                shared->sessionEvent = value <= 3 ? static_cast<unsigned>(value) : 4;
                ++shared->sessionEventCount;
                ++shared->diagnosticRevision;
                return;
            }
            case 1055: {
                const auto seconds = data.number(1);
                std::lock_guard<std::mutex> lock(shared->mutex);
                shared->subscriptionSeconds = seconds <= 604800 ? static_cast<std::int64_t>(seconds) : -1;
                ++shared->diagnosticRevision;
                return;
            }
            case 1038: case 1039: case 1076:
                throw std::runtime_error("VK stream restart requires reconnect");
            case 1028: case 1029: case 1030: case 1031: case 1040: case 1048: case 1052: case 1057: case 1080:
                shared->fail("VK Play session ended");
                return;
            default: return;
        }
    }
    void answer(const vk::Message& data) {
        const auto type = data.number(1);
        if ((type != 2 && type != 3) || !peers[type].offered || peers[type].answered)
            throw std::runtime_error("Unexpected VK answer");
        auto& peer = peers[type];
        auto sdp = data.text(2);
        if (sdp.empty() || sdp.size() > 256 * 1024) throw std::runtime_error("Invalid VK SDP answer");
        if (type == 3) {
            if (!data.has(3)) throw std::runtime_error("Missing VK input token");
            encoder.reset(static_cast<std::uint32_t>(data.number(3)));
            hasToken = true;
        }
        if (type == 2) {
            // VK answers include the server's full codec table, with dynamic
            // payload IDs that can differ from our offer. This existing filter
            // operates on remote-sending media directions in offers and answers.
            // Retain supported H264/RTX and Opus without rewriting payload IDs.
            sdp = protocol::filterOffer(sdp, VideoCodec::H264);
        }
        rtc::Description remote(sdp, "answer");
        if (type == 2) {
            bool foundVideo = false;
            for (int index = 0; index < remote.mediaCount(); ++index) {
                auto entry = remote.media(index);
                const auto media = std::get_if<rtc::Description::Media*>(&entry);
                if (!media || (*media)->type() != "video" || (*media)->isRemoved()) continue;
                if (foundVideo) throw std::runtime_error("Repeated VK video track");
                foundVideo = true;
                const auto mediaSdp = static_cast<std::string>(**media);
                if (protocol::offeredVideoCodec(mediaSdp) != VideoCodec::H264)
                    throw std::runtime_error("Unsupported VK selected video codec");
                const auto config = protocol::videoRepairConfig(mediaSdp);
                // Match MTS demux registration for explicitly negotiated FID sources.
                if (!config.rtx.empty() && config.mediaSsrc && config.rtxSsrc) {
                    if (!(*media)->hasSSRC(config.mediaSsrc)) (*media)->addSSRC(config.mediaSsrc, std::nullopt);
                    if (!(*media)->hasSSRC(config.rtxSsrc)) (*media)->addSSRC(config.rtxSsrc, std::nullopt);
                }
                std::lock_guard<std::mutex> lock(shared->mediaMutex);
                shared->repair = RtpRepair(config);
                shared->assembler.enableNack(config.nack());
            }
            if (!foundVideo) throw std::runtime_error("Missing VK selected video track");
        }
        peer.connection->setRemoteDescription(remote);
        peer.answered = true;
        for (const auto& candidate : peer.pendingIce)
            peer.connection->addRemoteCandidate(rtc::Candidate(candidate.first, candidate.second));
        peer.pendingIce.clear();
    }
    void remoteCandidate(const vk::Message& data) {
        const auto type = data.number(1);
        if (type != 2 && type != 3) throw std::runtime_error("Invalid VK ICE stream");
        const auto object = Json::parse(data.text(2));
        const auto candidate = object.at("candidate").get<std::string>();
        const auto mid = object.value("sdpMid", std::string{});
        if (candidate.empty()) return;
        if (candidate.size() > 8192 || mid.size() > 32) throw std::runtime_error("VK ICE size limit");
        auto& peer = peers[type];
        if (peer.answered) peer.connection->addRemoteCandidate(rtc::Candidate(candidate, mid));
        else {
            if (peer.pendingIce.size() >= 64) throw std::runtime_error("VK ICE queue limit");
            peer.pendingIce.emplace_back(candidate, mid);
        }
    }
    void finishProbe(PingProbe& probe, unsigned result = INT32_MAX) noexcept {
        probe.finished = true;
        probe.result = result;
        if (!probe.socket) return;
        try { probe.socket->resetCallbacks(); probe.socket->close(); } catch (...) {}
        probe.socket.reset();
    }
    void cancelPings() noexcept {
        for (auto& probe : probes) finishProbe(probe);
        probes.clear();
        probesActive = false;
    }
    void pingServers(const vk::Message& data) {
        const auto servers = data.repeated(1);
        if (servers.size() > 32) throw std::runtime_error("VK zone server count limit");
        if (probesActive) throw std::runtime_error("VK zone latency probes already active");
        probes.clear();
        probes.resize(servers.size());
        probesActive = true;
        const auto epoch = ++probeEpoch;
        const std::weak_ptr<Shared> weak(shared);
        for (unsigned index = 0; index < servers.size(); ++index) {
            const vk::Message server(servers[index]);
            auto& probe = probes[index];
            probe.serverId = server.number(3);
            probe.nextAt = nowUs() + 5000000;
            rtc::WebSocketConfiguration config;
            if (!caPath.empty()) config.caCertificatePemFile = caPath;
            config.connectionTimeout = std::chrono::milliseconds(5000);
            auto socket = std::make_shared<rtc::WebSocket>(config);
            probe.socket = socket;
            const auto notify = [weak, index, epoch](Event::Type type) {
                callback(weak, [index, epoch, type](Shared& state) {
                    Event event(type, index);
                    event.state = epoch;
                    state.push(std::move(event));
                });
            };
            socket->onOpen([notify] { notify(Event::Type::PingOpen); });
            socket->onClosed([notify] { notify(Event::Type::PingFailed); });
            socket->onError([notify](std::string) { notify(Event::Type::PingFailed); });
            socket->onMessage([weak, index, epoch](rtc::message_variant value) {
                const auto receivedAt = nowUs();
                callback(weak, [index, epoch, receivedAt, &value](Shared& state) {
                    const auto* bytes = std::get_if<rtc::binary>(&value);
                    Event event(bytes && bytes->size() == 4 ? Event::Type::PingData : Event::Type::PingFailed, index);
                    event.state = epoch;
                    event.receivedAt = receivedAt;
                    if (bytes && bytes->size() == 4) event.bytes = *bytes;
                    state.push(std::move(event));
                });
            });
            try {
                socket->open(vk::socketUrl(vk::serverHost(server, 1, 4, 5), static_cast<unsigned>(server.number(2))));
            } catch (...) { finishProbe(probe); }
        }
    }
    void pingEvent(const Event& event) {
        if (!probesActive || event.state != probeEpoch || event.role >= probes.size()) return;
        auto& probe = probes[event.role];
        if (probe.finished) return;
        if (event.type == Event::Type::PingFailed) { finishProbe(probe); return; }
        if (event.type == Event::Type::PingOpen) {
            probe.opened = true;
            probe.nextAt = nowUs();
            return;
        }
        unsigned echoed = 0;
        for (unsigned i = 0; i < 4; ++i) echoed |= std::to_integer<unsigned>(event.bytes[i]) << (8 * i);
        if (!probe.awaitingEcho || echoed != probe.sent - 1 || event.receivedAt < probe.sentAt) return;
        probe.awaitingEcho = false;
        probe.totalUs += event.receivedAt - probe.sentAt;
        ++probe.replies;
        probe.nextAt = nowUs();
    }
    void advancePings(std::uint64_t now) {
        if (!probesActive) return;
        bool finished = true;
        for (auto& probe : probes) {
            if (probe.finished) continue;
            if (now >= probe.nextAt) {
                if (!probe.opened) finishProbe(probe);
                else if (probe.sent == 10) {
                    unsigned result = INT32_MAX;
                    if (probe.replies) result = static_cast<unsigned>(std::min<std::uint64_t>(INT32_MAX, probe.totalUs / probe.replies));
                    finishProbe(probe, result);
                } else {
                    vk::Bytes packet;
                    vk::little(packet, probe.sent++, 4);
                    probe.sentAt = nowUs();
                    probe.awaitingEcho = true;
                    probe.nextAt = probe.sentAt + 500000;
                    try { probe.socket->send(packet.data(), packet.size()); }
                    catch (...) { finishProbe(probe); }
                }
            }
            finished = finished && probe.finished;
        }
        if (!finished) return;
        std::stable_sort(probes.begin(), probes.end(), [](const auto& left, const auto& right) { return left.result < right.result; });
        vk::Writer pings;
        for (const auto& probe : probes)
            pings.data(1, vk::Writer{}.number(2, probe.result).number(3, probe.serverId).bytes);
        cancelPings();
        send(0, 1795, pings.bytes);
    }
    void updateReady() {
        const bool ready = peers[2].connected && peers[3].connected && shared->inputReady;
        shared->ready = ready;
        established = established || ready;
    }
    void event(Event event) {
        switch (event.type) {
#ifdef VK_STREAM_TESTING
            case Event::Type::ConnectionAge: startedAt = nowUs() - event.receivedAt; return;
#endif
            case Event::Type::PingOpen:
            case Event::Type::PingData:
            case Event::Type::PingFailed: pingEvent(event); return;
            case Event::Type::SocketOpen:
                socketOpened[event.role] = true;
                if (event.role == 1) {
                    const vk::Message play(playPayload);
                    send(1, 769, vk::Writer{}.number(1, play.number(6)).number(2, play.number(1))
                        .data(3, play.data(4)).data(4, play.data(2)).number(5, play.number(7)).bytes);
                    send(0, 1804, vk::Writer{}.text(1, vk::serverHost(play, 5, 22, 23)).number(2, play.number(3))
                        .number(3, play.number(6)).number(4, launch.tokenId).number(5, 1).bytes);
                }
                return;
            case Event::Type::SocketData:
                for (const auto& frame : vk::frames(event.bytes)) {
                    ++shared->signalsReceived;
                    dispatch(event.role, frame);
                }
                return;
            case Event::Type::SocketClosed:
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->signaling[event.role].closed = true;
                    ++shared->diagnosticRevision;
                }
                if (!expectedClose[event.role]) shared->fail(event.role == 0 ?
                    "VK Play manager signaling closed" : "VK Play game signaling closed");
                return;
            case Event::Type::Description: {
                const auto type = event.role;
                if (peers[type].offered) throw std::runtime_error("Repeated VK offer");
                if (type == 2) event.text += "cloudgaming:fps=" + std::to_string(videoSettings.framesPerSecond) +
                    ";streamwidth=1280;streamheight=720;refframes=1;slices=1;rgbrange=0;";
                const vk::Message play(playPayload);
                send(1, 792, vk::Writer{}.number(1, type).text(2, event.text).number(3, 0).text(4, play.text(5)).bytes);
                peers[type].offered = true;
                for (const auto& candidate : peers[type].localIce) sendCandidate(type, candidate.first, candidate.second);
                peers[type].localIce.clear();
                return;
            }
            case Event::Type::Candidate:
                if (peers[event.role].offered) sendCandidate(event.role, event.text, event.mid);
                else {
                    auto& pending = peers[event.role].localIce;
                    if (pending.size() >= 64) throw std::runtime_error("VK local ICE queue limit");
                    pending.emplace_back(event.text, event.mid);
                }
                return;
            case Event::Type::Peer: {
                const auto state = static_cast<rtc::PeerConnection::State>(event.state);
                peers[event.role].state = state;
                peers[event.role].connected = state == rtc::PeerConnection::State::Connected;
                shared->disconnected = peers[2].state == rtc::PeerConnection::State::Disconnected ||
                    peers[3].state == rtc::PeerConnection::State::Disconnected;
                updateReady();
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    if (event.role == 2) shared->videoPeerState = event.state;
                    else shared->inputPeerState = event.state;
                    ++shared->diagnosticRevision;
                }
                if (state == rtc::PeerConnection::State::Failed || state == rtc::PeerConnection::State::Closed) {
                    shared->fail("VK Play WebRTC connection failed");
                    return;
                }
                if (peers[2].connected && peers[3].connected) {
                    send(1, 783, vk::Writer{}.number(1, 7).bytes);
                    shared->status("VK Play connected");
                    updateReady();
                }
                return;
            }
            case Event::Type::InputOpen: initAt = 0; return;
            case Event::Type::InputData:
                for (const auto& frame : vk::frames(event.bytes)) {
                    if (frame.type == 11) {
                        if (!hasToken) throw std::runtime_error("Unexpected VK token acceptance");
                        shared->inputReady = true;
                        updateReady();
                        {
                            std::lock_guard<std::mutex> lock(shared->mutex);
                            ++shared->diagnosticRevision;
                        }
                        inputSend(3845, encoder.mouseSettings());
                    } else if (frame.type == 1061) {
                        const vk::Message report(frame.payload);
                        const bool accepted = encoder.report(static_cast<std::uint32_t>(report.number(1)), static_cast<std::uint32_t>(report.number(2)));
                        if (accepted) inputAckAt = nowUs();
                        {
                            std::lock_guard<std::mutex> lock(shared->mutex);
                            ++shared->inputReports;
                            if (accepted) ++shared->inputAcks;
                            else ++shared->inputAckRejected;
                        }
                        if (accepted && report.number(3) < 1) inputSend(3845, encoder.mouseSettings());
                    } else if (frame.type == 2) shared->fail("VK Play input initialization rejected");
                }
                return;
            case Event::Type::Failure: shared->fail("VK Play transport failed"); return;
        }
    }
    void periodic() {
        const auto now = nowUs();
#ifdef VK_STREAM_TESTING
        unsigned armed = 1;
        const bool pausedVideoTick = videoTickBarrier.compare_exchange_strong(armed, 2);
        if (pausedVideoTick) {
            const auto deadline = Clock::now() + std::chrono::seconds(2);
            while (videoTickBarrier == 2 && !shared->stopRequested && Clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
#endif
        advancePings(now);
        if (!established && now - startedAt > 120000000) {
            shared->fail("VK Play connection timed out");
            return;
        }
        if (now - keepaliveAt >= 6000000) {
            for (unsigned role = 0; role < sockets.size(); ++role)
                if (sockets[role] && sockets[role]->isOpen() && !expectedClose[role]) send(role, 4);
            keepaliveAt = now;
        }
        if (hasToken && channel && channel->isOpen() && !shared->inputReady && now - initAt >= 100000) {
            inputSend(789, encoder.init());
            initAt = now;
        }
        if (shared->inputReady) {
            std::deque<fog::remote::Input> inputs;
            Gamepad pad;
            bool padPending;
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                inputs.swap(shared->inputs);
                pad = shared->pad;
                padPending = shared->padPending;
                shared->padPending = false;
            }
            bool changed = false;
            for (const auto& input : inputs) {
                if (const auto* text = std::get_if<fog::remote::UnicodeText>(&input))
                    typedText.insert(typedText.end(), text->utf8.begin(), text->utf8.end());
                else changed = encoder.input(input, now) || changed;
            }
            if (!typedText.empty() && now - typedAt >= 20000) {
                encoder.asciiCharacter(typedText.front(), now);
                typedText.pop_front();
                typedAt = now;
                { std::lock_guard<std::mutex> lock(shared->mutex); --shared->textQueued; }
                changed = true;
            }
            if (padPending) changed = encoder.gamepad(pad, now) || changed;
            auto bytes = changed ? encoder.serialize(now) : encoder.flush(now);
            if (!bytes.empty()) inputSend(3880, bytes);
        }
        publishInputDiagnostics(now);
        shared->tickVideo();
#ifdef VK_STREAM_TESTING
        if (pausedVideoTick) videoTickBarrier = 0;
#endif
        if (videoTrack && videoTrack->isOpen() && now - pliAt > 500000 &&
            (shared->pli.exchange(false) || shared->decoderWaiting || waitingForVideo())) {
            if (videoTrack->requestKeyframe()) {
                std::lock_guard<std::mutex> lock(shared->mediaMutex);
                ++shared->pliRequests;
            }
            pliAt = now;
        }
    }
    bool waitingForVideo() const {
        std::lock_guard<std::mutex> lock(shared->mediaMutex);
        return shared->assembler.waiting();
    }
    void closeMedia() noexcept {
        if (channel) {
            try { channel->resetCallbacks(); channel->close(); } catch (...) {}
            channel.reset();
        }
        for (auto& peer : peers) {
            if (!peer.connection) continue;
            try { peer.connection->resetCallbacks(); peer.connection->close(); } catch (...) {}
            peer.connection.reset();
        }
        videoTrack.reset();
        audioTrack.reset();
    }
    void cleanup() noexcept {
        cancelPings();
        shared->ready = false;
        shared->inputReady = false;
        shared->stopped = true;
        for (auto& socket : sockets) {
            if (!socket) continue;
            try { socket->resetCallbacks(); socket->close(); } catch (...) {}
            socket.reset();
        }
        closeMedia();
        shared->mediaSignals->notifyAll();
    }
    void gracefulClose() {
        cancelPings();
        if (shared->inputReady) inputSend(3880, encoder.releaseAll(nowUs()));
        shared->ready = false;
        shared->inputReady = false;
        closeMedia();
        // The official player closes media first, then asks signaling to end
        // this connection. Only the game server's matching reply is a receipt.
        for (unsigned role = 0; role < sockets.size(); ++role) {
            if (!sockets[role] || !sockets[role]->isOpen() || expectedClose[role]) continue;
            closeRequestedAt[role] = nowUs();
            send(role, 21);
            closeRequested[role] = true;
        }
        const auto deadline = nowUs() + 2000000;
        for (;;) {
            std::deque<Event> events;
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                events.swap(shared->events);
            }
            for (const auto& event : events) {
                if (event.type != Event::Type::SocketData || !closeRequested[event.role] ||
                    event.receivedAt < closeRequestedAt[event.role] || event.receivedAt > deadline) continue;
                for (const auto& frame : vk::frames(event.bytes))
                    if (frame.type == 22) closeConfirmed[event.role] = true;
            }
            bool waiting = false;
            for (unsigned role = 0; role < sockets.size(); ++role)
                if (closeRequested[role] && sockets[role] && sockets[role]->isOpen() && !closeConfirmed[role]) waiting = true;
            if (!waiting || nowUs() >= deadline) break;
            std::unique_lock<std::mutex> lock(shared->mutex);
            shared->wake.wait_for(lock, std::chrono::milliseconds(20));
        }
        gameStopConfirmed = closeRequested[1] && closeConfirmed[1];
        // cleanup() closes WebSockets normally; no M_BYE or HTTP kill is sent.
    }
    void run() noexcept {
        try {
            launch = vk::parseLaunch(playUrl);
            shared->status("Opening VK Play signaling");
            startedAt = keepaliveAt = nowUs();
            openSocket(0, launch.host, launch.port);
            while (!shared->stopRequested) {
                std::deque<Event> events;
                {
                    std::unique_lock<std::mutex> lock(shared->mutex);
                    shared->wake.wait_for(lock, std::chrono::milliseconds(10), [&] { return !shared->events.empty() || shared->stopRequested; });
                    events.swap(shared->events);
                }
                for (auto& value : events) {
                    if (shared->stopRequested) break;
                    event(std::move(value));
                }
                if (!shared->stopRequested) periodic();
            }
            gracefulClose();
        } catch (...) {
            shared->fail("VK Play connection or protocol failed");
        }
        cleanup();
    }
};

VkStreamingClient::VkStreamingClient(std::string playUrl, std::string caPath,
        std::shared_ptr<fog::vkplay::StopReceipt> stopReceipt)
    : impl_(std::make_unique<Impl>(std::move(playUrl), std::move(caPath), std::move(stopReceipt))) {}
VkStreamingClient::~VkStreamingClient() { close(); }
bool VkStreamingClient::start(const StreamConnection&) {
    if (impl_->worker.joinable() || (impl_->stopReceipt &&
        impl_->stopReceipt->outcome() != fog::vkplay::StopOutcome::Pending)) return false;
    try { (void)vk::parseLaunch(impl_->playUrl); }
    catch (...) { return false; }
    impl_->shared = std::make_shared<Shared>();
    impl_->shared->mediaSignals = mediaSignals();
    const std::weak_ptr<Shared> weak(impl_->shared);
    rtc::InitLogger(rtc::LogLevel::Error, [weak](rtc::LogLevel, std::string message) {
        const auto failure = vk::classifyTlsHandshake(message);
        if (failure == vk::TlsHandshakeFailure::Ignored) return;
        if (const auto state = weak.lock()) {
            state->tlsHandshakeLast.store(static_cast<unsigned>(failure), std::memory_order_relaxed);
            state->tlsHandshakeErrors.fetch_add(1, std::memory_order_relaxed);
        }
    });
    impl_->socketOpened = {};
    impl_->expectedClose = {};
    impl_->closeConfirmed = {};
    impl_->closeRequested = {};
    impl_->closeRequestedAt = {};
    impl_->gameStopConfirmed = false;
    impl_->peers = {};
    impl_->hasToken = false;
    impl_->offersStarted = false;
    impl_->established = false;
    impl_->playPayload.clear();
    impl_->encoder.reset(0);
    impl_->initAt = impl_->pliAt = 0;
    impl_->typedText.clear();
    impl_->typedAt = 0;
    impl_->inputDiagnosticAt = impl_->inputAckAt = 0;
    impl_->lastSentEvent = 0;
    try { impl_->worker = std::thread([impl = impl_.get()] { impl->run(); }); }
    catch (...) { impl_->shared->fail("VK Play worker startup failed"); return false; }
    return true;
}
bool VkStreamingClient::configureVideo(const fog::video::Settings& value) {
    if (impl_->worker.joinable() || !fog::video::valid(value) || value.codec != VideoCodec::H264) return false;
    impl_->videoSettings = value;
    return true;
}
bool VkStreamingClient::configureRelay(bool relay) { return !relay; }
bool VkStreamingClient::configureController(ControllerProfile profile) {
    return !impl_->worker.joinable() && profile == ControllerProfile::Xbox;
}
bool VkStreamingClient::updateVideoSettings(const fog::video::Settings& value) {
    return value == impl_->videoSettings;
}
std::string VkStreamingClient::qualityStatus() const {
    return "VK Play 1280x720 H264 " + std::to_string(impl_->videoSettings.framesPerSecond) + " FPS";
}
void VkStreamingClient::pump() {}
bool VkStreamingClient::poll(Packet& packet) { return pollVideo(packet) || pollAudio(packet); }
bool VkStreamingClient::pollVideo(Packet& packet) {
    const auto state = impl_->shared;
    if (!state) return false;
    std::lock_guard<std::mutex> lock(state->mediaMutex);
    if (state->video.empty()) return false;
    packet = std::move(state->video.front());
    state->video.pop_front();
    state->videoBytes -= packet.data.size();
    return true;
}
bool VkStreamingClient::pollAudio(Packet& packet) {
    const auto state = impl_->shared;
    if (!state) return false;
    std::lock_guard<std::mutex> lock(state->mediaMutex);
    if (state->audio.empty()) return false;
    packet = std::move(state->audio.front());
    state->audio.pop_front();
    return true;
}
bool VkStreamingClient::mediaAdmissionAllowed() const { return ready(); }
std::uint64_t VkStreamingClient::queuedVideoAgeMs() const {
    const auto state = impl_->shared;
    if (!state) return 0;
    std::lock_guard<std::mutex> lock(state->mediaMutex);
    return state->video.empty() ? 0 : nowUs() / 1000 - state->video.front().enqueueMs;
}
std::size_t VkStreamingClient::queuedVideoPackets() const {
    const auto state = impl_->shared;
    if (!state) return 0;
    std::lock_guard<std::mutex> lock(state->mediaMutex);
    return state->video.size();
}
bool VkStreamingClient::ready() const { return impl_->shared && impl_->shared->ready && !impl_->shared->stopRequested; }
std::string VkStreamingClient::status() const {
    if (!impl_->shared) return "VK Play";
    std::lock_guard<std::mutex> lock(impl_->shared->mutex);
    return impl_->shared->state;
}
std::string VkStreamingClient::error() const {
    if (!impl_->shared) return {};
    std::lock_guard<std::mutex> lock(impl_->shared->mutex);
    return impl_->shared->failure;
}
bool VkStreamingClient::disconnected() const { return impl_->shared && impl_->shared->disconnected; }
std::string VkStreamingClient::diagnostics() const {
    if (!impl_->shared) return "vk_started=0";
    std::lock_guard<std::mutex> lock(impl_->shared->mutex);
    return impl_->shared->diagnosticsLocked();
}
bool VkStreamingClient::pollControlDiagnostic(std::string& event, bool final) {
    if (!impl_->shared) return false;
    auto& state = *impl_->shared;
    bool captureFinal = false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (final && !state.finalDiagnosticPublished) {
            state.finalDiagnosticPublished = true;
            captureFinal = true;
        }
    }
    if (captureFinal) {
        // Refresh terminal counters even when failure precedes the next 5s
        // periodic publication. Do not nest the media and control locks.
        auto rtp = state.rtpDiagnostics();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.rtpDiagnostic = std::move(rtp);
        ++state.rtpRevision;
        ++state.diagnosticRevision;
    }
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.publishedDiagnosticRevision != state.diagnosticRevision) {
        event = "VK Play signaling " + state.diagnosticsLocked();
        state.publishedDiagnosticRevision = state.diagnosticRevision;
        return true;
    }
    if (state.publishedRtpRevision == state.rtpRevision) return false;
    event = state.rtpDiagnostic;
    state.publishedRtpRevision = state.rtpRevision;
    return true;
}

std::string VkStreamingClient::videoDiagnostics() const {
    return impl_->shared ? impl_->shared->rtpDiagnostics() : "vk_rtp=unavailable";
}
std::string VkStreamingClient::queueDiagnostics() const { return "vk_videoQueued=" + std::to_string(queuedVideoPackets()); }
std::string VkStreamingClient::inputDiagnostics() const { return diagnostics(); }
bool VkStreamingClient::waitingForVideoKeyframe() const {
    return !impl_->shared || impl_->shared->decoderWaiting || impl_->waitingForVideo();
}
bool VkStreamingClient::requestVideoKeyframe() {
    if (!impl_->shared || impl_->shared->stopped) return false;
    impl_->shared->pli = true;
    impl_->shared->wake.notify_one();
    return true;
}
void VkStreamingClient::setDecoderWaitingForKeyframe(bool value) {
    if (impl_->shared) impl_->shared->decoderWaiting = value;
}
bool VkStreamingClient::sendGamepad(const Gamepad& value) {
    const auto state = impl_->shared;
    if (!state || !state->ready || !state->inputReady || state->stopRequested) return false;
    std::lock_guard<std::mutex> lock(state->mutex);
    state->pad = value;
    state->padPending = true;
    state->wake.notify_one();
    return true;
}
bool VkStreamingClient::sendInput(const fog::remote::Input& value) {
    const auto state = impl_->shared;
    if (!state || !state->ready || !state->inputReady || state->stopRequested) return false;
    const auto* text = std::get_if<fog::remote::UnicodeText>(&value);
    if (text && !vk::InputEncoder::asciiText(text->utf8)) return false;
    if (const auto* key = std::get_if<fog::remote::Key>(&value))
        if (!vk::scanCode(key->code)) return false;
    if (const auto* mouse = std::get_if<fog::remote::AbsoluteMouse>(&value))
        if (mouse->width <= 0 || mouse->height <= 0) return false;
    if (const auto* button = std::get_if<fog::remote::MouseButton>(&value))
        if (button->button < 0 || button->button > 4) return false;
    if (!text && !std::holds_alternative<fog::remote::Key>(value) && !std::holds_alternative<fog::remote::MouseButton>(value) &&
        !std::holds_alternative<fog::remote::AbsoluteMouse>(value) && !std::holds_alternative<fog::remote::Wheel>(value)) return false;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->inputs.size() >= 128) return false;
    if (text) {
        if (text->utf8.size() > 512 - state->textQueued) return false;
        state->textQueued += text->utf8.size();
    }
    state->inputs.push_back(value);
    state->wake.notify_one();
    return true;
}
void VkStreamingClient::close() {
    if (!impl_->worker.joinable()) {
        if (impl_->stopReceipt) impl_->stopReceipt->publishJoined(false);
        return;
    }
    impl_->shared->stopRequested = true;
    impl_->shared->wake.notify_one();
    impl_->worker.join();
    if (impl_->stopReceipt) impl_->stopReceipt->publishJoined(impl_->gameStopConfirmed);
    wakeMediaWaiters();
}
#ifdef VK_STREAM_TESTING
void VkStreamingClient::pauseNextVideoTickForTesting() {
    impl_->videoTickBarrier = 1;
    if (impl_->shared) impl_->shared->wake.notify_one();
}
bool VkStreamingClient::videoTickPausedForTesting() const {
    return impl_->videoTickBarrier == 2;
}
std::size_t VkStreamingClient::videoAssemblyBytesForTesting() const {
    if (!impl_->shared) return 0;
    std::lock_guard<std::mutex> lock(impl_->shared->mediaMutex);
    return impl_->shared->assembler.assemblyBytes();
}
bool VkStreamingClient::resumeVideoTickForTesting() {
    unsigned paused = 2;
    if (!impl_->videoTickBarrier.compare_exchange_strong(paused, 3)) return false;
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (impl_->videoTickBarrier != 0 && Clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return impl_->videoTickBarrier == 0;
}
void VkStreamingClient::connectionAgeForTesting(std::uint64_t ageUs) {
    if (!impl_->shared) return;
    Event event(Event::Type::ConnectionAge);
    event.receivedAt = ageUs;
    impl_->shared->push(std::move(event));
}
void VkStreamingClient::signalingErrorForTesting(unsigned role, const std::string& error) {
    if (!impl_->shared || role >= impl_->shared->signaling.size()) return;
    impl_->shared->signalingFailed(role, classifySignalingFailure(error));
}
void VkStreamingClient::peerStateForTesting(unsigned type, int state) {
    if (!impl_->shared || (type != 2 && type != 3)) return;
    Event event(Event::Type::Peer, type);
    event.state = state;
    impl_->shared->push(std::move(event));
}
#endif
}
