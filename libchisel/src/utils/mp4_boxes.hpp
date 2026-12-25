//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file mp4_boxes.hpp
 * @brief Reads the box structure of MP4 and QuickTime files.
 */
#ifndef CHISEL_MP4_BOXES_HPP
#define CHISEL_MP4_BOXES_HPP

#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace chisel::mp4 {

// ISOBMFF box: [4B size][4B fourcc][8B largesize if size==1][payload...].
// size==0 means "extends to the end of the enclosing range" (only meaningful
// for the last box in a range, e.g. a trailing mdat); such boxes carry no
// size field to patch, so they're never added to size_decrements.
struct Box {
    std::string fourcc;
    uint64_t start = 0;         // absolute offset of the box header
    uint64_t header_size = 0;   // 8 (short) or 16 (size==1, largesize follows)
    uint64_t total_size = 0;    // header + payload
    bool explicit_size = true;  // false if the on-disk size field was 0

    [[nodiscard]] uint64_t payload_start() const { return start + header_size; }
    [[nodiscard]] uint64_t payload_size() const {
        return total_size > header_size ? total_size - header_size : 0;
    }
};

// a file whose boxes don't fit inside it: left as it is with a warning
class Damaged final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::vector<Box> parse_boxes(std::ifstream& in, uint64_t range_start, uint64_t range_end);

/**
 * @brief Whether a file has offsets nothing here updates: a camera's gps index, encryption info, items, a compressed moov.
 *
 * @details Players find offset tables wherever a damaged or unusual structure puts them, so every byte that stays
 * and isn't media is searched, not just the places the standard names. Throws Damaged for a table that isn't in
 * @p tables.
 *
 * @param skipped Ranges (start, length) that aren't searched.
 * @param tables Where the entries of the known chunk offset tables begin.
 */
bool has_fixed_offsets(std::ifstream& in, const std::vector<Box>& top, uint64_t file_size,
                       std::vector<std::pair<uint64_t, uint64_t>> skipped, std::vector<uint64_t> tables);

} // namespace chisel::mp4

#endif // CHISEL_MP4_BOXES_HPP
