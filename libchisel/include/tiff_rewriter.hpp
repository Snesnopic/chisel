//
// Created by Giuseppe Francione on 23/10/26.
//

/**
 * @file tiff_rewriter.hpp
 * @brief Structure-preserving TIFF/BigTIFF Deflate rewriter (libtiff, libdeflate, Zopfli) and verifier.
 *
 * Every IFD entry keeps its tag, type, count and value bytes, sub-IFDs (EXIF, GPS, SubIFDs...)
 * included, in the file's own byte order and classic/BigTIFF layout. Only the image data of the IFDs
 * whose decoded samples can be carried over exactly changes, along with Compression, Predictor and
 * the offsets.
 */
#ifndef CHISEL_TIFF_REWRITER_HPP
#define CHISEL_TIFF_REWRITER_HPP

#include <filesystem>
#include <string>

namespace chisel {

struct ProcessingOptions;

/**
 * @brief Result of rewrite_tiff(): whether output was written, read-back mismatch flag, and reason.
 */
struct TiffRewriteResult {
    bool written = false;   ///< the output holds the rewritten file
    bool mismatch = false;  ///< the rewritten file didn't read back as the original, and was discarded
    std::string reason;     ///< why nothing was written
};

/**
 * @brief Recompresses lossless TIFF strips/tiles with libdeflate-12 + Zopfli Deflate and verifies read-back.
 */
TiffRewriteResult rewrite_tiff(const std::filesystem::path& input, const std::filesystem::path& output,
                               const ProcessingOptions& options);

/**
 * @brief Compares two TIFFs' layout, decoded/stored IFD data, thumbnails, and optionally non-encoding tags.
 * @return Empty when they match, otherwise the first difference.
 */
std::string compare_tiff(const std::filesystem::path& a, const std::filesystem::path& b, bool with_tags);

} // namespace chisel

#endif // CHISEL_TIFF_REWRITER_HPP
