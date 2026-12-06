#include "base64_utils.hpp"
#include <cctype>

namespace chisel {

namespace {
    const std::string b64_chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    inline bool is_base64(const unsigned char c) {
        return (std::isalnum(c) || (c == '+') || (c == '/'));
    }
} // namespace

std::vector<uint8_t> Base64Utils::decode(const std::string_view encoded_string) {
    std::vector<uint8_t> ret;
    ret.reserve(encoded_string.size() / 4 * 3);
    uint32_t group = 0;
    int count = 0;
    for (const char c : encoded_string) {
        if (c == '=' || !is_base64(static_cast<unsigned char>(c))) break;
        group = group << 6 | static_cast<uint32_t>(b64_chars.find(c));
        if (++count == 4) {
            ret.push_back(static_cast<uint8_t>(group >> 16));
            ret.push_back(static_cast<uint8_t>(group >> 8));
            ret.push_back(static_cast<uint8_t>(group));
            group = 0;
            count = 0;
        }
    }
    // a final group of two or three characters carries one or two bytes; a lone character carries none
    if (count > 1) {
        group <<= 6 * (4 - count);
        ret.push_back(static_cast<uint8_t>(group >> 16));
        if (count == 3) ret.push_back(static_cast<uint8_t>(group >> 8));
    }
    return ret;
}

std::string Base64Utils::encode(const std::vector<uint8_t>& bytes_to_encode) {
    std::string ret;
    ret.reserve((bytes_to_encode.size() + 2) / 3 * 4);
    const std::size_t size = bytes_to_encode.size();
    std::size_t i = 0;
    for (; i + 3 <= size; i += 3) {
        const uint32_t group = uint32_t{bytes_to_encode[i]} << 16 | uint32_t{bytes_to_encode[i + 1]} << 8 |
                               uint32_t{bytes_to_encode[i + 2]};
        for (int shift = 18; shift >= 0; shift -= 6) ret += b64_chars[group >> shift & 0x3f];
    }
    if (const std::size_t left = size - i) {
        uint32_t group = uint32_t{bytes_to_encode[i]} << 16;
        if (left == 2) group |= uint32_t{bytes_to_encode[i + 1]} << 8;
        ret += b64_chars[group >> 18 & 0x3f];
        ret += b64_chars[group >> 12 & 0x3f];
        ret += left == 2 ? b64_chars[group >> 6 & 0x3f] : '=';
        ret += '=';
    }
    return ret;
}

std::optional<std::vector<uint8_t>> Base64Utils::decode_canonical(const std::string_view compact) {
    if (compact.empty() || compact.size() % 4 != 0) return std::nullopt;
    auto bytes = decode(compact);
    if (bytes.empty() || encode(bytes) != compact) return std::nullopt;
    return bytes;
}

} // namespace chisel
