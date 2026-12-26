//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file flac_frames.hpp
 * @brief FLAC frames outside a FLAC file: their headers, and giving them another number.
 */
#ifndef CHISEL_FLAC_FRAMES_HPP
#define CHISEL_FLAC_FRAMES_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace chisel::flac {

struct FrameHeader {
    bool variable = false;          ///< the number counts samples rather than frames
    std::uint64_t number = 0;
    std::uint32_t block_size = 0;
    std::uint32_t sample_rate = 0;  ///< 0 for STREAMINFO's
    std::size_t number_length = 0;  ///< bytes the number takes, after the first four
    std::size_t length = 0;         ///< up to the CRC-8, left out
};

inline std::optional<FrameHeader> parse_frame_header(const std::uint8_t* p, const std::size_t n) {
    if (n < 8 || p[0] != 0xFF || (p[1] & 0xFE) != 0xF8) return std::nullopt;
    FrameHeader h;
    h.variable = (p[1] & 1) != 0;
    const unsigned size_code = p[2] >> 4;
    const unsigned rate_code = p[2] & 0x0F;
    const std::uint8_t lead = p[4];
    h.number_length = 1;
    if (lead & 0x80) {
        while (h.number_length < 8 && (lead & (0x80 >> h.number_length))) ++h.number_length;
        if (h.number_length < 2 || h.number_length > 7) return std::nullopt;
    }
    h.length = 4 + h.number_length + (size_code == 6 ? 1 : size_code == 7 ? 2 : 0) + (rate_code == 12 ? 1 : rate_code > 12 ? 2 : 0);
    if (n < h.length + 3 || size_code == 0 || rate_code == 15) return std::nullopt;
    h.number = h.number_length == 1 ? lead : lead & (0x7F >> h.number_length);
    for (std::size_t i = 1; i < h.number_length; ++i) {
        if ((p[4 + i] & 0xC0) != 0x80) return std::nullopt;
        h.number = h.number << 6 | (p[4 + i] & 0x3F);
    }
    const std::uint8_t* extra = p + 4 + h.number_length;
    if (size_code == 1) h.block_size = 192;
    else if (size_code <= 5) h.block_size = 576u << (size_code - 2);
    else if (size_code == 6) h.block_size = extra[0] + 1u;
    else if (size_code == 7) h.block_size = static_cast<unsigned>(extra[0] << 8 | extra[1]) + 1u;
    else h.block_size = 256u << (size_code - 8);
    static constexpr std::array<std::uint32_t, 12> rates = {0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000};
    if (size_code == 6 || size_code == 7) extra += size_code - 5;
    if (rate_code < 12) h.sample_rate = rates[rate_code];
    else if (rate_code == 12) h.sample_rate = extra[0] * 1000u;
    else h.sample_rate = static_cast<unsigned>(extra[0] << 8 | extra[1]) * (rate_code == 14 ? 10u : 1u);
    return h;
}

inline std::uint8_t crc8(const std::uint8_t* p, const std::size_t n) {
    std::uint8_t crc = 0;
    for (std::size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) crc = static_cast<std::uint8_t>(crc & 0x80 ? crc << 1 ^ 0x07 : crc << 1);
    }
    return crc;
}

inline std::uint16_t crc16(const std::uint8_t* p, const std::size_t n) {
    static constexpr auto table = [] {
        std::array<std::uint16_t, 256> t{};
        for (unsigned i = 0; i < 256; ++i) {
            unsigned c = i << 8;
            for (int b = 0; b < 8; ++b) c = c & 0x8000 ? c << 1 ^ 0x8005 : c << 1;
            t[i] = static_cast<std::uint16_t>(c);
        }
        return t;
    }();
    std::uint16_t crc = 0;
    for (std::size_t i = 0; i < n; ++i) crc = static_cast<std::uint16_t>(crc << 8 ^ table[crc >> 8 ^ p[i]]);
    return crc;
}

/**
 * @brief The same frame counted another way, with its checksums recomputed.
 */
inline std::vector<std::uint8_t> renumber_frame(const std::uint8_t* p, const std::size_t n, const FrameHeader& h,
                                                const bool variable, const std::uint64_t number) {
    std::vector<std::uint8_t> out(p, p + 4);
    out[1] = static_cast<std::uint8_t>(0xF8 | (variable ? 1 : 0));
    if (number < 0x80) {
        out.push_back(static_cast<std::uint8_t>(number));
    } else {
        unsigned length = 2;
        while (length < 7 && number >= 1ull << (5 * length + 1)) ++length;
        out.push_back(static_cast<std::uint8_t>(0xFF00u >> length | number >> (6 * (length - 1))));
        for (unsigned i = length - 1; i-- > 0;) out.push_back(static_cast<std::uint8_t>(0x80 | (number >> (6 * i) & 0x3F)));
    }
    out.insert(out.end(), p + 4 + h.number_length, p + h.length);
    out.push_back(crc8(out.data(), out.size()));
    out.insert(out.end(), p + h.length + 1, p + n - 2);
    const std::uint16_t crc = crc16(out.data(), out.size());
    out.push_back(static_cast<std::uint8_t>(crc >> 8));
    out.push_back(static_cast<std::uint8_t>(crc));
    return out;
}

} // namespace chisel::flac

#endif // CHISEL_FLAC_FRAMES_HPP
