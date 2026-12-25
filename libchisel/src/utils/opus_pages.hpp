//
// Created by Giuseppe Francione on 25/12/26.
//

/**
 * @file opus_pages.hpp
 * @brief Ogg Opus files: what they play, and the same packets in fewer pages.
 */

#ifndef CHISEL_OPUS_PAGES_HPP
#define CHISEL_OPUS_PAGES_HPP

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace chisel::opus {

/**
 * @brief Samples at 48 kHz that a packet plays, or nothing when it isn't a valid one.
 */
[[nodiscard]] std::optional<uint32_t> duration(std::span<const uint8_t> packet);

/**
 * @brief A file with one Opus stream, whose pages all agree with its packets.
 */
struct Stream {
    uint32_t serial = 0;
    std::vector<uint8_t> head, tags;
    std::vector<std::vector<uint8_t>> audio;
    /// where the first packet starts and where playback stops, in samples
    int64_t start = 0, end = 0;
    /// the last page says that it's the last
    bool closed = false;

    /// the same sound, whatever the comments say
    [[nodiscard]] bool plays_like(const Stream& other) const {
        return head == other.head && audio == other.audio && start == other.start && end == other.end && closed == other.closed;
    }
};

/**
 * @brief Reads a whole file.
 * @param damage Set when a page's checksum is wrong or pages are missing.
 * @return Nothing for damaged files, several streams, clocks that don't follow the packets, or anything else unusual.
 */
[[nodiscard]] std::optional<Stream> read(std::span<const uint8_t> file, std::string* damage = nullptr);

/**
 * @brief Writes the stream in as few pages as its packets fit in, without the zeros that pad its comments.
 * @return Nothing when the new pages can't say where playback starts or stops.
 */
[[nodiscard]] std::optional<std::vector<uint8_t>> write(const Stream& stream);

} // namespace chisel::opus

#endif // CHISEL_OPUS_PAGES_HPP
