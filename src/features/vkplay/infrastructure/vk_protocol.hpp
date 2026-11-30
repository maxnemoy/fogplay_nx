#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace stream::vk {
using Bytes = std::vector<std::byte>;
inline constexpr std::size_t MaxMessage = 1024 * 1024;
inline constexpr std::uint64_t ClientVersion = 51796079;

class Writer {
public:
    Bytes bytes;
    Writer& varint(std::uint64_t value) {
        do {
            auto byte = static_cast<unsigned>(value & 127);
            value >>= 7;
            bytes.push_back(std::byte(byte | (value ? 128 : 0)));
        } while (value);
        return *this;
    }
    Writer& number(unsigned field, std::uint64_t value) {
        return varint(std::uint64_t(field) << 3).varint(value);
    }
    Writer& data(unsigned field, const Bytes& value) {
        varint((std::uint64_t(field) << 3) | 2).varint(value.size());
        bytes.insert(bytes.end(), value.begin(), value.end());
        return *this;
    }
    Writer& text(unsigned field, const std::string& value) {
        return data(field, Bytes(reinterpret_cast<const std::byte*>(value.data()),
                                 reinterpret_cast<const std::byte*>(value.data() + value.size())));
    }
};

struct Field {
    unsigned id = 0, wire = 0;
    std::uint64_t number = 0;
    Bytes bytes;
    std::string text() const {
        return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
};
inline std::uint64_t readVarint(const Bytes& bytes, std::size_t& position) {
    std::uint64_t value = 0;
    for (unsigned shift = 0; shift < 70; shift += 7) {
        if (position >= bytes.size()) throw std::runtime_error("Truncated VK protobuf");
        const auto byte = std::to_integer<unsigned>(bytes[position++]);
        if (shift == 63 && byte > 1) throw std::runtime_error("Oversized VK protobuf integer");
        value |= std::uint64_t(byte & 127) << shift;
        if (!(byte & 128)) return value;
    }
    throw std::runtime_error("Invalid VK protobuf integer");
}
class Message {
public:
    explicit Message(const Bytes& bytes) {
        if (bytes.size() > MaxMessage) throw std::runtime_error("VK message limit");
        std::size_t position = 0;
        while (position < bytes.size()) {
            const auto tag = readVarint(bytes, position);
            if ((tag >> 3) == 0 || (tag >> 3) > 0x1fffffff) throw std::runtime_error("Invalid VK field");
            Field field;
            field.id = static_cast<unsigned>(tag >> 3);
            field.wire = static_cast<unsigned>(tag & 7);
            if (field.wire == 0) field.number = readVarint(bytes, position);
            else {
                const auto length = field.wire == 2 ? readVarint(bytes, position) :
                                    field.wire == 1 ? 8 : field.wire == 5 ? 4 : MaxMessage + 1;
                if (length > bytes.size() - position) throw std::runtime_error("Invalid VK field size");
                field.bytes.assign(bytes.begin() + position, bytes.begin() + position + length);
                position += static_cast<std::size_t>(length);
            }
            fields_.push_back(std::move(field));
            if (fields_.size() > 8192) throw std::runtime_error("VK field count limit");
        }
    }
    bool has(unsigned id) const { return find(id) != nullptr; }
    std::uint64_t number(unsigned id, std::uint64_t fallback = 0) const {
        const auto* field = find(id);
        if (!field) return fallback;
        if (field->wire != 0) throw std::runtime_error("VK field wire mismatch");
        return field->number;
    }
    Bytes data(unsigned id) const {
        const auto* field = find(id);
        if (!field) return {};
        if (field->wire != 2) throw std::runtime_error("VK field wire mismatch");
        return field->bytes;
    }
    std::string text(unsigned id) const {
        const auto value = data(id);
        return std::string(reinterpret_cast<const char*>(value.data()), value.size());
    }
    std::vector<Bytes> repeated(unsigned id) const {
        std::vector<Bytes> result;
        for (const auto& field : fields_) {
            if (field.id != id) continue;
            if (field.wire != 2) throw std::runtime_error("VK repeated field wire mismatch");
            result.push_back(field.bytes);
        }
        return result;
    }
private:
    const Field* find(unsigned id) const {
        const auto it = std::find_if(fields_.begin(), fields_.end(),
                                     [id](const Field& value) { return value.id == id; });
        return it == fields_.end() ? nullptr : &*it;
    }
    std::vector<Field> fields_;
};
inline void little(Bytes& bytes, std::uint64_t value, unsigned count) {
    for (unsigned i = 0; i < count; ++i) bytes.push_back(std::byte((value >> (i * 8)) & 255));
}
inline std::uint32_t readLittle(const Bytes& bytes, std::size_t position) {
    if (position > bytes.size() || bytes.size() - position < 4) throw std::runtime_error("Truncated VK frame");
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= std::to_integer<unsigned>(bytes[position + i]) << (i * 8);
    return value;
}
struct Frame { std::uint32_t type; Bytes payload; };
inline Bytes frame(std::uint32_t type, const Bytes& payload = {}) {
    if (payload.size() > MaxMessage) throw std::runtime_error("VK frame limit");
    Bytes out;
    little(out, payload.size() + 4, 4);
    little(out, type, 4);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}
inline std::vector<Frame> frames(const Bytes& bytes) {
    if (bytes.size() > MaxMessage + 8) throw std::runtime_error("VK frame batch limit");
    std::vector<Frame> result;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto length = readLittle(bytes, offset);
        if (length < 4 || length > MaxMessage + 4 || length + 4 > bytes.size() - offset)
            throw std::runtime_error("Invalid VK frame size");
        result.push_back({readLittle(bytes, offset + 4),
                          Bytes(bytes.begin() + offset + 8, bytes.begin() + offset + 4 + length)});
        offset += length + 4;
    }
    return result;
}
inline std::string unescape(const std::string& value) {
    std::string result;
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '+') result += ' ';
        else if (value[i] == '%') {
            if (value.size() - i < 3) throw std::runtime_error("Invalid VK URL escape");
            unsigned number = 0;
            for (unsigned j = 1; j <= 2; ++j) {
                const auto c = value[i + j];
                const auto digit = c >= '0' && c <= '9' ? c - '0' :
                                   c >= 'A' && c <= 'F' ? c - 'A' + 10 :
                                   c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
                if (digit < 0) throw std::runtime_error("Invalid VK URL escape");
                number = number * 16 + static_cast<unsigned>(digit);
            }
            if (!number) throw std::runtime_error("Invalid VK URL character");
            result += static_cast<char>(number);
            i += 2;
        } else result += value[i];
    }
    return result;
}
inline std::string socketUrl(const std::string& host, unsigned port) {
    if (host.empty() || host.size() > 253 || host.find_first_of(" /@?#\\\t\r\n") != std::string::npos ||
        port == 0 || port > 65535) throw std::runtime_error("Invalid VK signaling address");
    const auto authority = host.find(':') != std::string::npos && host.front() != '[' ? '[' + host + ']' : host;
    return "wss://" + authority + ':' + std::to_string(port);
}
struct Launch {
    std::string host, token, language = "ru", exe, settings;
    unsigned port = 0;
    std::uint64_t tokenId = 0;
};
inline Launch parseLaunch(const std::string& url) {
    const std::string prefix = "playkey:///?";
    if (url.compare(0, prefix.size(), prefix) != 0 || url.size() > 65536)
        throw std::runtime_error("Invalid VK launch URL");
    std::map<std::string, std::string> query;
    for (std::size_t offset = prefix.size(); offset < url.size();) {
        const auto end = url.find('&', offset);
        const auto part = url.substr(offset, end == std::string::npos ? end : end - offset);
        const auto equal = part.find('=');
        const auto key = unescape(part.substr(0, equal));
        const auto value = equal == std::string::npos ? "" : unescape(part.substr(equal + 1));
        if (!query.emplace(key, value).second) throw std::runtime_error("Duplicate VK launch parameter");
        if (end == std::string::npos) break;
        offset = end + 1;
    }
    Launch result;
    result.host = query["host"];
    result.token = query["token"];
    const auto port = query["port"];
    if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("Invalid VK manager port");
    result.port = static_cast<unsigned>(std::stoul(port));
    socketUrl(result.host, result.port);
    if (result.token.empty()) throw std::runtime_error("Missing VK session token");
    if (query.count("language")) result.language = query["language"];
    if (result.language != "ru" && result.language != "en") throw std::runtime_error("Invalid VK language");
    if (query.count("work-mode") && query["work-mode"] != "0") throw std::runtime_error("Unsupported VK work mode");
    if (query.count("gameId") && !query["gameId"].empty() && query["gameId"] != "0")
        throw std::runtime_error("Unsupported VK game-token authentication");
    auto id = query["session-id"];
    if (!id.empty() && (id.front() < '0' || id.front() > '9')) id.erase(0, 1);
    if (!id.empty() && id.find_first_not_of("0123456789") == std::string::npos) {
        result.tokenId = std::stoull(id);
        if (result.tokenId > INT64_MAX) throw std::runtime_error("Invalid VK token identifier");
    }
    result.exe = query["exe-cmd-line"];
    result.settings = query["gcsettings"];
    return result;
}
inline std::string serverHost(const Message& server, unsigned rawField, unsigned dnsField, unsigned publicField) {
    if (!server.text(publicField).empty()) return server.text(publicField);
    auto dns = server.text(dnsField);
    if (dns.empty()) return server.text(rawField);
    const auto dot = dns.find('.');
    if (dot == std::string::npos) return dns;
    const auto end = dns.find('.', dot + 1);
    return dns.substr(dot + 1, end == std::string::npos ? end : end - dot - 1) + ".clgrtc.ru";
}
}
