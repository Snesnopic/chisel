//
// Created by Giuseppe Francione on 26/12/26.
//

/**
 * @file jpeg_huffman.hpp
 * @brief Finds the damage in Huffman-coded JPEG data that libjpeg decodes without a warning.
 */

#ifndef CHISEL_JPEG_HUFFMAN_HPP
#define CHISEL_JPEG_HUFFMAN_HPP

#include <cstdint>
#include <span>

namespace chisel::jpeg {

/**
 * @brief Whether a scan holds a code that isn't in its table, or goes past the last coefficient of a block.
 *
 * Decoders make different pictures of such data. For an image that libjpeg reads without warnings; anything else
 * that is wrong, or can't be followed here, counts as fine.
 */
[[nodiscard]] bool has_invalid_codes(std::span<const uint8_t> image);

} // namespace chisel::jpeg

#endif // CHISEL_JPEG_HUFFMAN_HPP
