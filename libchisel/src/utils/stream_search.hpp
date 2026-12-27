//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file stream_search.hpp
 * @brief Smallest stream among a few settings of an encoder.
 */

#ifndef CHISEL_STREAM_SEARCH_HPP
#define CHISEL_STREAM_SEARCH_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace chisel {

/// @brief The smallest frame that level 22 and six variants of it make of a block, checked by decoding it; empty if none.
[[nodiscard]] std::vector<uint8_t> smallest_zstd(std::span<const uint8_t> raw);

/// @brief Content of the one zstd frame in @p packed, of at most @p limit bytes; false when it's damaged or not alone.
[[nodiscard]] bool decode_zstd_frame(std::span<const uint8_t> packed, std::size_t limit, std::vector<uint8_t>& out);

/// @brief The same for a whole file, with its size in the frame and the variants in parallel on the calling thread's pool.
[[nodiscard]] std::vector<uint8_t> smallest_zstd_file(std::span<const uint8_t> raw);

/// @brief The smallest brotli stream that eight settings of quality 11 make of @p raw, in parallel, checked by decoding it.
[[nodiscard]] std::vector<uint8_t> smallest_brotli(std::span<const uint8_t> raw);

/// @brief Content of the one brotli stream in @p packed; nothing, with the reason in @p why, when it isn't whole or alone.
[[nodiscard]] std::optional<std::vector<uint8_t>> decode_brotli_stream(std::span<const uint8_t> packed, std::string& why);

/// @brief The smallest bzip2 stream that blocks of 900 to 600 KB make of @p raw, checked by decoding it; empty if none.
[[nodiscard]] std::vector<uint8_t> smallest_bzip2(std::span<const uint8_t> raw);

/// @brief Content of the one bzip2 stream in @p packed, of at most @p limit bytes; false when it's damaged or not alone.
[[nodiscard]] bool decode_bzip2_stream(std::span<const uint8_t> packed, std::size_t limit, std::vector<uint8_t>& out);

/**
 * @brief The smallest LZMA stream that eight settings make of @p raw, in parallel, checked by decoding it; empty if none.
 * @param dictionary The window's size as the stream declares it.
 * @return The five bytes of settings that a .lzma file starts with, then the stream, with no size between them.
 */
[[nodiscard]] std::vector<uint8_t> smallest_lzma(std::span<const uint8_t> raw, uint32_t dictionary, bool end_marker);

/// @brief The @p size bytes of a stream laid out in the same way, and whether it has an end marker; nothing when damaged or not alone.
[[nodiscard]] std::optional<std::vector<uint8_t>> decode_lzma_stream(std::span<const uint8_t> packed, std::size_t size, bool& end_marker);

/// @brief The smaller of libdeflate's and zopfli's zlib streams of @p raw, checked by decoding it; empty if none.
[[nodiscard]] std::vector<uint8_t> smallest_zlib(std::span<const uint8_t> raw, unsigned iterations);

/// @brief Content of the one zlib stream in @p packed, of at most @p limit bytes; false when it's damaged or not alone.
[[nodiscard]] bool decode_zlib_stream(std::span<const uint8_t> packed, std::size_t limit, std::vector<uint8_t>& out);

} // namespace chisel

#endif // CHISEL_STREAM_SEARCH_HPP
