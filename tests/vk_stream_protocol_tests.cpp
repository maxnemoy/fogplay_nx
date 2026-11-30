#include "features/vkplay/infrastructure/vk_input.hpp"
#include "features/streaming/domain/h264_rtp.hpp"
#include "features/streaming/domain/rtp_repair.hpp"
#include <cassert>
#include <iostream>

using namespace stream::vk;
namespace {
Bytes hex(const std::string& input) {
    Bytes bytes;
    for (std::size_t i = 0; i < input.size(); i += 2)
        bytes.push_back(std::byte(std::stoul(input.substr(i, 2), nullptr, 16)));
    return bytes;
}
template <typename Function> void rejects(Function function) {
    bool failed = false;
    try { function(); } catch (const std::exception&) { failed = true; }
    assert(failed);
}
}
void unnegotiatedNackKeepsReorderPolicy() {
    stream::RtpRepairConfig config;
    config.media.emplace(102, false);
    stream::RtpRepair repair(config);
    stream::H264RtpAssembler assembler;
    assembler.enableNack(config.nack());
    const auto feed = [&](unsigned sequence, unsigned timestamp, bool marker, std::initializer_list<unsigned> payload, std::uint64_t now) {
        Bytes bytes{std::byte{0x80}, std::byte((marker ? 128 : 0) | 102), std::byte(sequence >> 8), std::byte(sequence),
            std::byte{0}, std::byte{0}, std::byte(timestamp >> 8), std::byte(timestamp),
            std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
        for (const auto byte : payload) bytes.push_back(std::byte(byte));
        assert(repair.normalize(bytes, [](std::uint16_t) { return false; }));
        assembler.receive(bytes.data(), bytes.size(), now);
    };
    feed(1, 100, true, {0x61, 0x11}, 0);
    feed(2, 200, true, {0x65, 0x22}, 1);
    stream::H264RtpAssembler::Frame frame;
    assert(assembler.poll(frame) && !assembler.waiting());
    feed(3, 300, false, {0x7c, 0x81, 0x11}, 2);
    feed(5, 300, true, {0x7c, 0x41, 0x33}, 3);
    assert(assembler.takeNacks(23).empty());
    assert(repair.nack({4}).empty());
    assembler.tick(23);
    assert(assembler.waiting() && assembler.stats().gaps == 1);
    feed(4, 300, false, {0x7c, 0x01, 0x22}, 53);
    assert(!assembler.poll(frame) && assembler.waiting());
    std::cout << "VK unnegotiated NACK: no feedback,20ms loss damages chain;50ms late packet cannot repair\n";
}
void unchangedGamepadResendPolicy() {
    constexpr std::uint32_t token = 123;
    InputEncoder previous, current;
    previous.reset(token);
    current.reset(token);
    stream::Gamepad pad;
    pad.buttons[0] = 1;
    unsigned previousPackets = 0, currentPackets = 0;
    for (unsigned frame = 0; frame < 60; ++frame) {
        const auto now = 1000000 + frame * 16666;
        previous.gamepad(pad, now);
        if (!previous.serialize(now).empty()) ++previousPackets;
        const bool changed = current.gamepad(pad, now);
        if (!(changed ? current.serialize(now) : current.flush(now)).empty()) ++currentPackets;
    }
    assert(previousPackets == 60 && currentPackets == 6);
    assert(current.pendingEvents() == 1 && current.oldestPendingAgeMs(2000000) == 1000);
    // Actual movement bypasses the pending resend delay.
    pad.axes[0] = 0.5f;
    assert(current.gamepad(pad, 2000001));
    assert(!current.serialize(2000001).empty());
    assert(current.latestEventId() == 2);
    assert(!current.report(2, token + 1) && current.pendingEvents() == 2);
    assert(current.report(2, token) && current.pendingEvents() == 0);
    assert(current.confirmedEventId() == 2);
    assert(!current.gamepad(pad, 2000002) && current.flush(4000000).empty());
    // Releasing a held axis and button remains an immediate transition.
    assert(current.gamepad(stream::Gamepad{}, 4000001));
    assert(!current.serialize(4000001).empty());
    assert(current.pendingEvents() == 2);
    assert(current.report(current.latestEventId(), token));
    assert(current.flush(6000000).empty());
    assert(current.input(fog::remote::Key{true, "KeyA"}, 6000001));
    assert(!current.input(fog::remote::Key{true, "KeyA"}, 6000002));
    assert(current.input(fog::remote::Key{false, "KeyA"}, 6000003));
    assert(!current.input(fog::remote::Key{false, "KeyA"}, 6000004));
    assert(current.input(fog::remote::MouseButton{true, 0}, 6000005));
    assert(!current.input(fog::remote::MouseButton{true, 0}, 6000006));
    assert(current.input(fog::remote::MouseButton{false, 0}, 6000007));
    assert(!current.input(fog::remote::MouseButton{false, 0}, 6000008));
    assert(current.input(fog::remote::AbsoluteMouse{0, 0, 1280, 720, 0, 0}, 6000009));
    assert(!current.input(fog::remote::AbsoluteMouse{0, 0, 1280, 720, 0, 0}, 6000010));
    std::cout << "VK unchanged held pad without ACK: previous=60 packets/s current=6 packets/s; movement/release immediate\n";
}
int main() {
    unnegotiatedNackKeepsReorderPolicy();
    unchangedGamepadResendPolicy();
    const auto raw = Writer{}.number(1, UINT64_MAX).text(2, "hello").data(3, Bytes{}).bytes;
    const Message message(raw);
    assert(message.number(1) == UINT64_MAX && message.text(2) == "hello" && message.has(3));
    auto wire = frame(2053, raw);
    auto decoded = frames(wire);
    assert(decoded.size() == 1 && decoded[0].type == 2053 && decoded[0].payload == raw);
    wire.pop_back();
    rejects([&] { frames(wire); });
    rejects([] { Message bad(Bytes{std::byte{0}}); });
    rejects([] { Message bad(Bytes{std::byte{8},std::byte{128}}); });
    const auto launch = parseLaunch("playkey:///?host=example.test&port=443&token=a%2Bb&session-id=s123&language=ru");
    assert(launch.host == "example.test" && launch.token == "a+b" && launch.tokenId == 123);
    rejects([] { parseLaunch("playkey:///?host=x&host=y&port=443&token=x"); });
    rejects([] { parseLaunch("playkey:///?host=x&port=65536&token=x"); });
    rejects([] { parseLaunch("playkey:///?host=x%2Fy&port=443&token=x"); });
    rejects([] { parseLaunch("playkey:///?host=x&port=443&token=x&gameId=8"); });

    InputEncoder input;
    input.reset(0x12345678);
    const Message init(input.init());
    assert(init.data(1) == hex("78563412") && init.number(2) == 2);
    assert(input.input(fog::remote::Key{true, "KeyA"}, 1000000));
    const auto press = input.serialize(1000000);
    // Independent PC serializer vector at the same token and microsecond clock.
    assert(press == hex("0a4f7801014400bbff010000007856341200000000000000000001000000400000000000000000000000000000000000000000000000000000010100000040420f000000000000000000011e00590c0209"));
    assert(input.releaseAll(1000000) == hex("0a567801014b00b4ff020000007856341200000000000000000001000000000000000000000000000000000000000000000000000000000000020200000040420f000000000000000000021e0000000000011e005a9401ec"));
    input.report(2, 1);
    assert(!input.flush(2000000).empty());
    input.report(2, 0x12345678);
    assert(input.flush(4000000).empty());
    assert(!input.input(fog::remote::Key{true, "Unknown"}, 5000000));
    assert(!input.input(fog::remote::AbsoluteMouse{0,0,0,0,0,0}, 5000000));
    assert(InputEncoder::asciiText("Steam123!@\n\t"));
    assert(!InputEncoder::asciiText("\xd0\x90"));
    for (int character = 32; character <= 126; ++character) {
        input.asciiCharacter(static_cast<char>(character), 6000000 + character);
        assert(!input.serialize(6000000 + character).empty());
    }
    std::cout << "VK protocol and independent input vectors passed\n";
}
