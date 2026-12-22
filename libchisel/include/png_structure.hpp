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
 * @brief The PNG with nothing but the chunks that make up its still image: IHDR, PLTE, tRNS, IDAT and IEND.
 * @return The reduced file, or std::nullopt for a malformed stream.
 */
std::optional<std::vector<unsigned char>> image_only(std::span<const unsigned char> png);

/**
 * @brief Raw ancillary PNG chunks grouped by insertion slot (pre-PLTE, pre-IDAT, post-IDAT).
 */
struct CarriedChunks {
    /// before PLTE, between PLTE and IDAT, after IDAT
    std::array<std::vector<std::vector<unsigned char>>, 3> groups;
    /// a kept chunk (hIST, pCAL) is only valid with the source's color type and palette
    bool color_bound = false;
    /// a kept bKGD or sBIT is written for the source's color type; retype_chunks writes it for another
    bool retyped = false;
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
 * @brief The color space an image's ICC profile is for.
 */
enum class IccSpace { None, Rgb, Gray, Other };

/**
 * @brief Reads the color space from the header of an image's iCCP profile.
 * @return IccSpace::None without an iCCP chunk or for a malformed stream, IccSpace::Other for a profile that
 *         doesn't inflate or is neither RGB nor gray.
 */
IccSpace icc_space(std::span<const unsigned char> png);

/**
 * @brief Rewrites the carried bKGD and sBIT for the color type, bit depth and palette an encoder chose.
 *
 * The background keeps its exact color, which result's palette gains as an unused entry when it lacks it and
 * has room; significant bits are clamped to the new sample depth, gray taking the largest of red, green and blue.
 * bKGD moves after the palette and sBIT before it.
 * @param source The image the chunks were carried from.
 * @param result The encoder's output, whose PLTE may gain an entry.
 * @return The chunks to insert into result, or std::nullopt when it can't hold the same background, when its
 *         color type doesn't suit an ICC profile that suited the source's, or when the source's chunks are malformed.
 */
std::optional<CarriedChunks> retype_chunks(const CarriedChunks& carried, std::span<const unsigned char> source,
                                           std::vector<unsigned char>& result);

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
