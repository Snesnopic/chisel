//
// Created by Giuseppe Francione on 26/08/26.
//

/**
 * @file sparse_rewrite_util.hpp
 * @brief Offset remapping and 1 MiB buffered stream copying with byte-range removals.
 */

#ifndef CHISEL_SPARSE_REWRITE_UTIL_HPP
#define CHISEL_SPARSE_REWRITE_UTIL_HPP

#include <cstdint>
#include <fstream>
#include <utility>
#include <vector>

namespace chisel {

/**
 * @brief Byte-range removal and offset-shifting helpers shared by Mp4, Asf, and Avi processors.
 *
 * @details ranges must be sorted by start and non-overlapping, as produced
 * by std::sort on a plain vector of (start, length) pairs.
 */
class SparseRewriteUtil {
public:
    /**
     * @brief Subtracts lengths of all removed ranges starting strictly before @p original_pos.
     * @param removed_ranges Sorted, non-overlapping (start, length) pairs.
     * @param original_pos Position (or offset value) in the original file.
     * @return The corresponding position (or value) after removal.
     */
    static uint64_t shift(const std::vector<std::pair<uint64_t, uint64_t>>& removed_ranges,
                          uint64_t original_pos);

    /**
     * @brief Copies @p file_size bytes from @p in to @p out in 1 MiB chunks, skipping @p removed_ranges.
     * @param in Source stream, seekable.
     * @param out Destination stream, positioned at its start.
     * @param file_size Total size of the source.
     * @param removed_ranges Sorted, non-overlapping (start, length) pairs.
     * @throws std::runtime_error if reading from @p in or writing/flushing @p out fails.
     */
    static void stream_copy_with_skips(std::ifstream& in, std::ofstream& out, uint64_t file_size,
                                       const std::vector<std::pair<uint64_t, uint64_t>>& removed_ranges);

    /**
     * @brief Tells whether @p length bytes of @p in from @p start are all zero, as padding is.
     * @param in Source stream, seekable.
     * @param start Position of the first byte.
     * @param length Number of bytes; an empty range counts as zeros.
     * @throws std::runtime_error if reading from @p in fails.
     */
    static bool all_zero(std::ifstream& in, uint64_t start, uint64_t length);
};

} // namespace chisel

#endif //CHISEL_SPARSE_REWRITE_UTIL_HPP
