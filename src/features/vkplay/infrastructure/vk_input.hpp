#pragma once
#include "features/vkplay/infrastructure/vk_protocol.hpp"
#include "features/streaming/domain/gamepad.hpp"
#include "features/streaming/domain/remote_input.hpp"
#include <array>
#include <cmath>
#include <deque>

namespace stream::vk {
inline Bytes zlibStore(const Bytes& raw) {
    Bytes result{std::byte{0x78}, std::byte{0x01}};
    std::size_t offset = 0;
    do {
        const auto length = std::min<std::size_t>(65535, raw.size() - offset);
        result.push_back(std::byte(offset + length == raw.size() ? 1 : 0));
        little(result, length, 2);
        little(result, length ^ 65535, 2);
        result.insert(result.end(), raw.begin() + offset, raw.begin() + offset + length);
        offset += length;
    } while (offset < raw.size());
    std::uint32_t a = 1, b = 0;
    for (auto byte : raw) {
        a = (a + std::to_integer<unsigned>(byte)) % 65521;
        b = (b + a) % 65521;
    }
    const auto checksum = (b << 16) | a;
    for (int shift = 24; shift >= 0; shift -= 8) result.push_back(std::byte((checksum >> shift) & 255));
    return result;
}
// Physical DirectInput scan codes, matching the public browser player.
inline unsigned scanCode(const std::string& code) {
    static const std::map<std::string, unsigned> values = {
        {"Escape",1},{"Digit1",2},{"Digit2",3},{"Digit3",4},{"Digit4",5},{"Digit5",6},
        {"Digit6",7},{"Digit7",8},{"Digit8",9},{"Digit9",10},{"Digit0",11},{"Minus",12},
        {"Equal",13},{"Backspace",14},{"Tab",15},{"KeyQ",16},{"KeyW",17},{"KeyE",18},
        {"KeyR",19},{"KeyT",20},{"KeyY",21},{"KeyU",22},{"KeyI",23},{"KeyO",24},
        {"KeyP",25},{"BracketLeft",26},{"BracketRight",27},{"Enter",28},{"ControlLeft",29},
        {"KeyA",30},{"KeyS",31},{"KeyD",32},{"KeyF",33},{"KeyG",34},{"KeyH",35},
        {"KeyJ",36},{"KeyK",37},{"KeyL",38},{"Semicolon",39},{"Quote",40},{"Backquote",41},
        {"ShiftLeft",42},{"Backslash",43},{"KeyZ",44},{"KeyX",45},{"KeyC",46},{"KeyV",47},
        {"KeyB",48},{"KeyN",49},{"KeyM",50},{"Comma",51},{"Period",52},{"Slash",53},
        {"ShiftRight",54},{"AltLeft",56},{"Space",57},{"CapsLock",58},{"F1",59},{"F2",60},
        {"F3",61},{"F4",62},{"F5",63},{"F6",64},{"F7",65},{"F8",66},{"F9",67},{"F10",68},
        {"F11",87},{"F12",88},{"NumpadEnter",156},{"ControlRight",157},{"AltRight",184},
        {"Home",199},{"ArrowUp",200},{"PageUp",201},{"ArrowLeft",203},{"ArrowRight",205},
        {"End",207},{"ArrowDown",208},{"PageDown",209},{"Insert",210},{"Delete",211},
        {"MetaLeft",219},{"MetaRight",220}
    };
    const auto it = values.find(code);
    return it == values.end() ? 0 : it->second;
}

class InputEncoder {
public:
    void reset(std::uint32_t token) {
        *this = InputEncoder{};
        token_ = token;
    }
    std::uint32_t token() const { return token_; }
    std::uint32_t latestEventId() const { return eventId_; }
    std::uint32_t confirmedEventId() const { return confirmedId_; }
    std::size_t pendingEvents() const { return history_.size(); }
    std::uint64_t oldestPendingAgeMs(std::uint64_t now) const {
        if (history_.empty() || now < history_.back().time) return 0;
        return (now - history_.back().time) / 1000;
    }
    Bytes init() const {
        Bytes token;
        little(token, token_, 4);
        return Writer{}.data(1, token).number(2, 2).bytes;
    }
    Bytes mouseSettings() const {
        return Writer{}.number(1, 1).number(2, token_).number(3, 1).number(4, 10)
            .number(5, 1280).number(6, 720).number(7, 1).bytes;
    }
    static bool asciiText(const std::string& text) {
        if (text.size() > 512) return false;
        return std::all_of(text.begin(), text.end(), [](unsigned char value) {
            return (value >= 32 && value <= 126) || value == '\n' || value == '\t';
        });
    }
    void asciiCharacter(char character, std::uint64_t now) {
        std::string code;
        bool shift = false;
        if (character >= 'a' && character <= 'z') code = "Key" + std::string(1, character - 'a' + 'A');
        else if (character >= 'A' && character <= 'Z') { code = "Key" + std::string(1, character); shift = true; }
        else if (character >= '0' && character <= '9') code = "Digit" + std::string(1, character);
        else {
            static const std::string normal = " `-=[]\\;',./";
            static const std::string shifted = " ~_+{}|:\"<>?";
            static const std::array<const char*, 12> codes{"Space", "Backquote", "Minus", "Equal", "BracketLeft",
                "BracketRight", "Backslash", "Semicolon", "Quote", "Comma", "Period", "Slash"};
            auto position = normal.find(character);
            if (position == std::string::npos) {
                position = shifted.find(character);
                shift = position != std::string::npos;
            }
            if (position != std::string::npos) code = codes[position];
            else {
                const auto digit = std::string(")!@#$%^&*(").find(character);
                if (digit != std::string::npos) { code = "Digit" + std::to_string(digit); shift = true; }
                else if (character == '\n') code = "Enter";
                else if (character == '\t') code = "Tab";
            }
        }
        if (code.empty()) return;
        if (!englishLocale_) {
            locale_ = {std::byte{'e'},std::byte{'n'},std::byte{'-'},std::byte{'U'},std::byte{'S'},std::byte{0},std::byte{0},std::byte{0}};
            Bytes value{std::byte{12}};
            value.insert(value.end(), locale_.begin(), locale_.end());
            append(std::move(value), now);
            englishLocale_ = true;
        }
        if (shift) input(fog::remote::Key{true, "ShiftLeft"}, now);
        input(fog::remote::Key{true, code}, now);
        input(fog::remote::Key{false, code}, now);
        if (shift) input(fog::remote::Key{false, "ShiftLeft"}, now);
    }
    // Returns whether the command appended a new event.
    bool input(const fog::remote::Input& command, std::uint64_t now) {
        if (const auto* key = std::get_if<fog::remote::Key>(&command)) {
            const auto scan = scanCode(key->code);
            if (!scan || scan >= 240) return false;
            const auto bit = 1u << (scan & 7);
            const bool pressed = (std::to_integer<unsigned>(keys_[scan >> 3]) & bit) != 0;
            if (pressed == key->down) return false;
            const auto value = std::to_integer<unsigned>(keys_[scan >> 3]);
            keys_[scan >> 3] = std::byte(key->down ? value | bit : value & ~bit);
            mask_ |= 1;
            append(Bytes{std::byte(key->down ? 1 : 2), std::byte(scan), std::byte{0}}, now);
            return true;
        }
        if (const auto* mouse = std::get_if<fog::remote::AbsoluteMouse>(&command)) {
            if (mouse->width <= 0 || mouse->height <= 0) return false;
            const int x = std::clamp(static_cast<int>(std::int64_t(mouse->x) * 1280 / mouse->width), 0, 1280);
            const int y = std::clamp(static_cast<int>(std::int64_t(mouse->y) * 720 / mouse->height), 0, 720);
            if (mousePositionKnown_ && x == mouseX_ && y == mouseY_) return false;
            Bytes value{std::byte{3}};
            little(value, static_cast<std::uint16_t>(x - mouseX_), 2);
            little(value, static_cast<std::uint16_t>(y - mouseY_), 2);
            little(value, x, 2);
            little(value, y, 2);
            mouseX_ = x;
            mouseY_ = y;
            mousePositionKnown_ = true;
            mask_ |= 2;
            append(std::move(value), now);
            return true;
        }
        if (const auto* button = std::get_if<fog::remote::MouseButton>(&command)) {
            // Existing remote input uses DOM button numbering 0 left, 1 middle, 2 right.
            static constexpr std::array<unsigned, 5> mapping{0, 2, 1, 6, 5};
            if (button->button < 0 || static_cast<unsigned>(button->button) >= mapping.size()) return false;
            const auto mapped = mapping[button->button];
            const auto bit = 1u << mapped;
            if (((mouseButtons_ & bit) != 0) == button->down) return false;
            mouseButtons_ = static_cast<std::uint16_t>(button->down ? mouseButtons_ | bit : mouseButtons_ & ~bit);
            mask_ |= 2;
            append(Bytes{std::byte(button->down ? 5 : 6), std::byte(mapped)}, now);
            return true;
        }
        if (const auto* wheel = std::get_if<fog::remote::Wheel>(&command)) {
            if (!wheel->dy) return false;
            Bytes value{std::byte{4}};
            little(value, static_cast<std::uint16_t>(std::clamp(wheel->dy, -273, 273) * 120), 2);
            mask_ |= 2;
            append(std::move(value), now);
            return true;
        }
        return false;
    }
    bool gamepad(const Gamepad& gamepad, std::uint64_t now) {
        const auto previousEvent = eventId_;
        std::array<std::int32_t, 6> axes{scaled(gamepad.axes[0]), scaled(gamepad.axes[1]),
            scaled(gamepad.leftTrigger), scaled(gamepad.axes[2]), scaled(gamepad.axes[3]), scaled(gamepad.rightTrigger)};
        for (unsigned i = 0; i < axes.size(); ++i) {
            if (axes[i] == axes_[i]) continue;
            axes_[i] = axes[i];
            Bytes value{std::byte{0x19}, std::byte(i)};
            little(value, static_cast<std::uint32_t>(axes[i]), 4);
            mask_ |= 4;
            append(std::move(value), now);
        }
        for (unsigned i = 0; i < 12; ++i) {
            if (i == 6 || i == 7) continue;
            const auto bit = 1u << i;
            const bool down = gamepad.buttons[i] != 0;
            if (((buttons_ & bit) != 0) == down) continue;
            buttons_ = static_cast<std::uint16_t>(down ? buttons_ | bit : buttons_ & ~bit);
            mask_ |= 4;
            append(Bytes{std::byte(down ? 0x17 : 0x18), std::byte(i)}, now);
        }
        const bool north = gamepad.buttons[12] != 0, south = gamepad.buttons[13] != 0;
        const bool west = gamepad.buttons[14] != 0, east = gamepad.buttons[15] != 0;
        const auto pov = (north && !south ? 1u : south && !north ? 16u : 0u) |
                         (east && !west ? 256u : west && !east ? 4096u : 0u);
        if (pov != pov_) {
            pov_ = pov;
            Bytes value{std::byte{0x1b}, std::byte{0}};
            little(value, pov, 4);
            mask_ |= 4;
            append(std::move(value), now);
        }
        return eventId_ != previousEvent;
    }
    Bytes serialize(std::uint64_t now) {
        if (history_.empty()) return {};
        Bytes raw;
        little(raw, ++packetId_, 4);
        little(raw, token_, 4);
        raw.insert(raw.end(), locale_.begin(), locale_.end());
        raw.push_back(std::byte{0});
        raw.push_back(std::byte(mask_));
        if (mask_ & 1) raw.insert(raw.end(), keys_.begin(), keys_.end());
        if (mask_ & 2) little(raw, mouseButtons_, 2);
        if (mask_ & 4) {
            little(raw, buttons_, 2);
            for (const auto axis : axes_) little(raw, static_cast<std::uint32_t>(axis), 4);
            raw.push_back(std::byte(pov_ & 255));
        }
        raw.push_back(std::byte(history_.size()));
        little(raw, history_.front().id, 4);
        little(raw, history_.front().time, 8);
        for (const auto& event : history_) {
            little(raw, static_cast<std::uint32_t>(history_.front().time - event.time), 4);
            raw.insert(raw.end(), event.payload.begin(), event.payload.end());
        }
        lastFlush_ = now;
        return Writer{}.data(1, zlibStore(raw)).bytes;
    }
    Bytes flush(std::uint64_t now) {
        if (now - lastFlush_ < resendUs_) return {};
        auto bytes = serialize(now);
        resendUs_ = std::min<std::uint64_t>(resendUs_ * 2, 1000000);
        return bytes;
    }
    Bytes releaseAll(std::uint64_t now) {
        for (unsigned scan = 1; scan < 240; ++scan) {
            if (!(std::to_integer<unsigned>(keys_[scan >> 3]) & (1u << (scan & 7)))) continue;
            keys_[scan >> 3] &= std::byte(~(1u << (scan & 7)) & 255);
            append(Bytes{std::byte{2}, std::byte(scan), std::byte{0}}, now);
        }
        for (unsigned button = 0; button < 16; ++button) {
            if (!(mouseButtons_ & (1u << button))) continue;
            append(Bytes{std::byte{6}, std::byte(button)}, now);
        }
        mouseButtons_ = 0;
        gamepad(Gamepad{}, now);
        return serialize(now);
    }
    bool report(std::uint32_t id, std::uint32_t token) {
        if (token != token_ || id < confirmedId_ || id > eventId_) return false;
        confirmedId_ = id;
        while (!history_.empty() && history_.back().id <= id) history_.pop_back();
        resendUs_ = 20000;
        return true;
    }
private:
    struct Event { std::uint32_t id; std::uint64_t time; Bytes payload; };
    static std::int32_t scaled(float value) {
        if (!std::isfinite(value)) return 0;
        const auto bounded = std::clamp(value, -1.0f, 1.0f);
        return static_cast<std::int32_t>(bounded * (bounded > 0 ? 32767 : 32768));
    }
    void append(Bytes payload, std::uint64_t now) {
        history_.push_front({++eventId_, now, std::move(payload)});
        if (history_.size() > 20) history_.pop_back();
        resendUs_ = 20000;
    }
    std::uint32_t token_ = 0, packetId_ = 0, eventId_ = 0, confirmedId_ = 0;
    std::uint64_t lastFlush_ = 0, resendUs_ = 20000;
    unsigned mask_ = 0, pov_ = 0;
    std::uint16_t mouseButtons_ = 0, buttons_ = 0;
    int mouseX_ = 0, mouseY_ = 0;
    std::array<std::byte, 30> keys_{};
    std::array<std::byte, 8> locale_{};
    bool englishLocale_ = false, mousePositionKnown_ = false;
    std::array<std::int32_t, 6> axes_{};
    std::deque<Event> history_;
};
}
