/**
 * @file base64_utils.hpp
 * @brief Standard Base64 encoding, decoding, and canonical round-trip validation helpers.
 */
#ifndef CHISEL_BASE64_UTILS_HPP
#define CHISEL_BASE64_UTILS_HPP

#include <string>
#include <vector>
#include <string_view>
#include <cstdint>
#include <optional>

namespace chisel {

/**
 * @brief Static standard-alphabet Base64 encoder, decoder, and canonical round-trip validator.
 */
class Base64Utils {
public:
    /**
     * @brief Decodes standard Base64 text (A-Z, a-z, 0-9, +, /), stopping at '=' or any non-Base64 character.
     * @param encoded_string String view containing Base64 data.
     * @return Vector of decoded bytes.
     */
    static std::vector<uint8_t> decode(std::string_view encoded_string);

    /**
     * @brief Encodes raw bytes into standard Base64 with '=' padding and no line breaks.
     * @param bytes_to_encode Vector of bytes to encode.
     * @return Base64-encoded string.
     */
    static std::string encode(const std::vector<uint8_t>& bytes_to_encode);

    /**
     * @brief Decodes Base64 only if non-empty, length is a multiple of 4, and re-encoding matches input.
     * @param compact Base64 text without whitespace.
     * @return The decoded bytes, or std::nullopt for empty, malformed, or non-canonical input.
     */
    static std::optional<std::vector<uint8_t>> decode_canonical(std::string_view compact);
};

} // namespace chisel

#endif // CHISEL_BASE64_UTILS_HPP
