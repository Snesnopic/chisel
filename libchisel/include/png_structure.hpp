//
// Created by Giuseppe Francione on 24/09/26.
//

/**
 * @file png_structure.hpp
 * @brief PNG chunk layout parsing, ancillary chunk carrying, and libpng full-frame validation.
 */

#ifndef CHISEL_PNG_STRUCTURE_HPP
#define CHISEL_PNG_STRUCTURE_HPP

#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace chisel::png {

/**
 * @brief Validates the PNG signature and walks chunks to return the byte offset right after IEND.
 * @return Offset just past the IEND chunk, or std::nullopt for a malformed stream.
 */
std::optional<std::size_t> image_end(std::span<const unsigned char> data);

/**
 * @brief Reads a PNG file and returns all bytes appended after its IEND chunk.
 * @return The bytes after the image, possibly none, or std::nullopt for an unreadable or malformed file.
 */
std::optional<std::vector<unsigned char>> trailing_data(const std::filesystem::path& file);

/**
 * @brief Raw ancillary PNG chunks grouped by insertion slot (pre-PLTE, pre-IDAT, post-IDAT).
 */
struct CarriedChunks {
    /// before PLTE, between PLTE and IDAT, after IDAT
    std::array<std::vector<std::vector<unsigned char>>, 3> groups;
    /// a kept chunk (bKGD, sBIT, hIST, pCAL) is only valid with the source's color type and palette
    bool color_bound = false;
    /// an unknown chunk isn't safe to copy once the image data changes, so the image can't be re-encoded
    bool blocked = false;
};

/**
 * @brief Classifies PNG ancillary chunks to carry, reducing eXIf/pHYs when preserve_metadata is false.
 *
 * tRNS is never carried, as encoders write their own; APNG chunks are carried only when
 * keep_animation is set, i.e. when the frames are copied rather than re-encoded. Without
 * preserve_metadata only the chunks that change how the image is shown or used are kept.
 * @param png The whole source image, trailing data excluded.
 * @return The chunks to carry, or std::nullopt for a malformed stream.
 */
std::optional<CarriedChunks> carried_chunks(const std::vector<unsigned char>& png, bool preserve_metadata,
                                            bool keep_animation);

/**
 * @brief Splices the three CarriedChunks groups before PLTE, before IDAT/fcTL, and before IEND.
 * @return false for a malformed image.
 */
bool insert_chunks(std::vector<unsigned char>& png, const CarriedChunks& chunks);

/**
 * @brief Result of check_image(): decode readability, libpng error message, and palette bounds flag.
 */
struct ImageCheck {
    /// every frame decoded, with no CRC mismatch in any chunk
    bool readable = false;
    /// libpng's message when it couldn't read the image
    std::string error;
    /// a palette image uses an index past the end of its palette, in some frame; decoders
    /// disagree on such pixels (most show opaque black, some refuse the file)
    bool palette_out_of_range = false;
};

/**
 * @brief Decodes every PNG/APNG frame via libpng with strict CRCs and palette-index bounds checking.
 * @param png The whole image, trailing data excluded.
 */
ImageCheck check_image(std::span<const unsigned char> png);

} // namespace chisel::png

#endif // CHISEL_PNG_STRUCTURE_HPP
