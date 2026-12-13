//
// Created by Giuseppe Francione on 24/09/26.
//

/**
 * @file c2pa_manifest.hpp
 * @brief Format-specific C2PA manifest detectors for BMFF, RIFF, TIFF, JXL, ID3v2, and GIF.
 */

#ifndef CHISEL_C2PA_MANIFEST_HPP
#define CHISEL_C2PA_MANIFEST_HPP

#include <filesystem>

namespace chisel::c2pa {

/**
 * @brief Scans top-level ISO BMFF boxes for a uuid box matching the C2PA JUMBF UUID.
 */
bool bmff_has_manifest(const std::filesystem::path& path);

/**
 * @brief Walks top-level chunks of a RIFF container (WAV, AVI, WebP) for a "C2PA" chunk.
 */
bool riff_has_manifest(const std::filesystem::path& path);

/**
 * @brief Walks the main IFD chain of a classic TIFF or BigTIFF file for C2PA tag 52545.
 */
bool tiff_has_manifest(const std::filesystem::path& path);

/**
 * @brief Scans a JXL container for a C2PA jumb/jumd box or a brob box wrapping a jumb box.
 */
bool jxl_has_manifest(const std::filesystem::path& path);

/**
 * @brief Scans a leading ID3v2 tag for the C2PA MIME strings (application/c2pa or manifest-store).
 */
bool id3_has_manifest(const std::filesystem::path& path);

/**
 * @brief Scans a GIF file for the C2PA application extension header (0x21 0xFF 0x0B "C2PA_GIF").
 */
bool gif_has_manifest(const std::filesystem::path& path);

} // namespace chisel::c2pa

#endif // CHISEL_C2PA_MANIFEST_HPP
