#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace fog::media::telemetry {
// All local timestamps share the steady clock. RTP is a separate 90 kHz
// media clock. Packet receipt is observed at the RTP handler, after SRTP.
struct FrameTracePoint {
    std::uint64_t firstPacketMs=0, lastPacketMs=0, assembledMs=0;
    std::uint64_t decodeStartUs=0, decodedUs=0, readyUs=0, uploadedUs=0, presentedUs=0;
    std::uint64_t assembledOrdinal=0, decodedOrdinal=0, decoderGeneration=0;
    std::uint32_t rtpTimestamp=0;
    std::int64_t firstSequence=0, lastSequence=0;
    int width=0, height=0;
    bool hasRtp=false;
};
struct FrameTraceEvent {
    FrameTracePoint previous, current;
};
struct FrameTraceSnapshot {
    std::array<FrameTraceEvent,4> events{};
    std::uint64_t sequence=0;
};
inline std::size_t pendingFrameTraces(const FrameTraceSnapshot& snapshot, std::uint64_t after) {
    if (after >= snapshot.sequence) return 0;
    return std::min<std::uint64_t>(snapshot.sequence - after, snapshot.events.size());
}
// UI-owned. Retained redraws never reach this journal. Capture and formatting
// operate on bounded, owned copies, with no packet payload or worker pointers.
class FrameTraceJournal {
public:
    static constexpr std::uint64_t GapUs = 100000;
    void presented(const FrameTracePoint& point) {
        if (!point.hasRtp) {
            breakContinuity();
            return;
        }
        if (previous_.hasRtp && point.presentedUs >= previous_.presentedUs) {
            const auto gapUs = point.presentedUs - previous_.presentedUs;
            if (gapUs >= GapUs || point.width != previous_.width || point.height != previous_.height) {
                snapshot_.events[snapshot_.sequence % snapshot_.events.size()] = {previous_, point};
                ++snapshot_.sequence;
            }
        }
        previous_ = point;
    }
    void breakContinuity() { previous_ = {}; }
    FrameTraceSnapshot snapshot() const { return snapshot_; }
private:
    FrameTracePoint previous_;
    FrameTraceSnapshot snapshot_;
};
}
