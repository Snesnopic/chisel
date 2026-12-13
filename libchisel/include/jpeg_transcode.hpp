//
// Created by Giuseppe Francione on 26/09/26.
//

/**
 * @file jpeg_transcode.hpp
 * @brief Lossless in-memory JPEG coefficient transcoding (mozjpeg + jpegultrascan) and pixel decoding.
 */

#ifndef CHISEL_JPEG_TRANSCODE_HPP
#define CHISEL_JPEG_TRANSCODE_HPP

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace chisel::jpeg {

/**
 * @brief Policy controlling which APP/COM markers and replacement XMP/EXIF survive transcoding.
 */
struct MarkerPolicy {
    bool keep_all = true;                    ///< preserve metadata
    bool keep_links = false;                 ///< without metadata, still keep MPF and ISO gain map segments
    std::optional<std::string> xmp;          ///< replacement standard XMP packet; empty drops it
    std::optional<std::vector<uint8_t>> exif; ///< replacement EXIF payload
};

/**
 * @brief Controls whether transcode() may switch between progressive and baseline scan layouts.
 */
enum class ScanMode {
    Smallest, ///< progressive or sequential, whichever is smaller
    AsSource  ///< progressive only if the source was: for containers that declare it (JNG), and when asked to keep it
};

/**
 * @brief Losslessly transcodes DCT coefficients via mozjpeg, trying progressive, jpegultrascan, and baseline.
 * @throws Interrupted when a stop is requested during the scan search.
 * @param clean Set when libjpeg read the image to exactly the end of @p in, without warnings; otherwise the image
 *        is damaged and @p out is left empty.
 * @return False on a libjpeg error while encoding.
 */
bool transcode(std::span<const uint8_t> in, const MarkerPolicy& policy, ScanMode mode, std::vector<uint8_t>& out,
               bool& clean);

/**
 * @brief Interleaved 8-bit decoded pixel buffer with image width, height, and channel count.
 */
struct Pixels {
    int width = 0;
    int height = 0;
    int channels = 0;
    std::vector<unsigned char> data;
    bool operator==(const Pixels&) const = default;
};

/**
 * @brief Decodes a JPEG from memory into interleaved scanlines in @p px using libjpeg.
 * @return False if it can't be decoded.
 */
bool decode_pixels(std::span<const uint8_t> in, Pixels& px);

} // namespace chisel::jpeg

#endif // CHISEL_JPEG_TRANSCODE_HPP
