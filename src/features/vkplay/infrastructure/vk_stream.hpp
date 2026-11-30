#pragma once
#include "features/streaming/domain/streaming_client.hpp"
#include "features/vkplay/domain/stop_receipt.hpp"
#include <memory>
#include <string>

namespace stream {
class VkStreamingClient final : public StreamingClient {
public:
    explicit VkStreamingClient(std::string playUrl, std::string caPath = {},
        std::shared_ptr<fog::vkplay::StopReceipt> stopReceipt = {});
    ~VkStreamingClient() override;
    bool start(const StreamConnection&) override;
    bool configureVideo(const fog::video::Settings&) override;
    bool configureRelay(bool) override;
    bool configureController(ControllerProfile) override;
    bool updateVideoSettings(const fog::video::Settings&) override;
    VideoCodec selectedVideoCodec() const override { return VideoCodec::H264; }
    std::string qualityStatus() const override;
    void pump() override;
    void observePlayback(const PlaybackObservation&) override {}
    bool poll(Packet&) override;
    bool pollVideo(Packet&) override;
    bool pollAudio(Packet&) override;
    bool mediaAdmissionAllowed() const override;
    std::uint64_t queuedVideoAgeMs() const override;
    std::size_t queuedVideoPackets() const override;
    bool ready() const override;
    std::string status() const override;
    std::string error() const override;
    bool retryableError() const override { return false; }
    bool disconnected() const override;
    bool disconnectForRetry() override { return false; }
    std::string diagnostics() const override;
    bool pollControlDiagnostic(std::string&, bool final = false) override;
    std::string transportTimings() const override { return {}; }
    std::string videoDiagnostics() const override;
    std::string gapDiagnostics() const override { return {}; }
    std::string queueDiagnostics() const override;
    std::string mutexDiagnostics() const override { return {}; }
    std::string dtlsDiagnostics() const override { return {}; }
    std::string rtcpDiagnostics() const override { return {}; }
    std::string inputDiagnostics() const override;
    bool pollVideoDiagnostic(std::string&) override { return false; }
    bool waitingForVideoKeyframe() const override;
    bool requestVideoKeyframe() override;
    void setDecoderWaitingForKeyframe(bool) override;
    bool sendGamepad(const Gamepad&) override;
    bool sendInput(const fog::remote::Input&) override;
    void close() override;
#ifdef VK_STREAM_TESTING
    void peerStateForTesting(unsigned type, int state);
    void connectionAgeForTesting(std::uint64_t ageUs);
    void signalingErrorForTesting(unsigned role, const std::string& error);
    void pauseNextVideoTickForTesting();
    bool videoTickPausedForTesting() const;
    std::size_t videoAssemblyBytesForTesting() const;
    bool resumeVideoTickForTesting();
#endif
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
