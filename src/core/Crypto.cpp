#include "core/Crypto.h"

#include <cstdint>

namespace st::crypto {

std::string hex(std::string_view bytes) {
    static constexpr char k[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const char c : bytes) {
        const auto b = static_cast<uint8_t>(c);
        out += k[b >> 4];
        out += k[b & 15];
    }
    return out;
}

std::string sha256Hex(std::string_view data) { return hex(sha256(data)); }

std::string base64Encode(std::string_view data) {
    static constexpr char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        const uint32_t v = (uint32_t(uint8_t(data[i])) << 16) | (uint32_t(uint8_t(data[i + 1])) << 8) | uint8_t(data[i + 2]);
        out += k[v >> 18];
        out += k[(v >> 12) & 63];
        out += k[(v >> 6) & 63];
        out += k[v & 63];
    }
    if (const size_t rest = data.size() - i) {
        uint32_t v = uint32_t(uint8_t(data[i])) << 16;
        if (rest == 2) v |= uint32_t(uint8_t(data[i + 1])) << 8;
        out += k[v >> 18];
        out += k[(v >> 12) & 63];
        out += rest == 2 ? k[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::optional<std::string> base64Decode(std::string_view text) {
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    std::string out;
    out.reserve(text.size() / 4 * 3);
    uint32_t acc = 0;
    int bits = 0;
    size_t digits = 0, padding = 0;
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') {
            ++padding;
            continue;
        }
        if (padding) return std::nullopt;   // a digit after the padding
        const int v = value(c);
        if (v < 0) return std::nullopt;
        ++digits;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((acc >> bits) & 0xFF);
        }
    }
    if (digits % 4 == 1 || padding > 2) return std::nullopt;
    if (padding && (digits + padding) % 4 != 0) return std::nullopt;
    if (bits > 0 && (acc & ((1u << bits) - 1)) != 0) return std::nullopt;   // stray bits no encoder writes
    return out;
}

std::string uuidV4() {
    std::string b = randomBytes(16);
    b[6] = static_cast<char>((static_cast<uint8_t>(b[6]) & 0x0F) | 0x40);   // version 4
    b[8] = static_cast<char>((static_cast<uint8_t>(b[8]) & 0x3F) | 0x80);   // variant 10
    const std::string h = hex(b);
    return h.substr(0, 8) + '-' + h.substr(8, 4) + '-' + h.substr(12, 4) + '-' + h.substr(16, 4) + '-' + h.substr(20);
}

} // namespace st::crypto
