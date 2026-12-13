//
// Created by Giuseppe Francione on 23/09/26.
//

/**
 * @file jpeg_structure.hpp
 * @brief JPEG marker, MPF secondary image, IPTC trailer, C2PA, appearance EXIF, and XMP link helpers.
 */

#ifndef CHISEL_JPEG_STRUCTURE_HPP
#define CHISEL_JPEG_STRUCTURE_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace chisel::jpeg {

/**
 * @brief Walks JPEG markers and entropy-coded scans from SOI to find the offset past the first EOI.
 * @return Offset just past the first EOI, or std::nullopt for a malformed stream.
 */
std::optional<std::size_t> first_image_end(std::span<const uint8_t> data);

/**
 * @brief Location and endianness of the MP Entry table (tag 0xB002) in an APP2 "MPF" segment.
 */
struct MpfIndex {
    std::size_t base = 0;    ///< MP Endian field; entry offsets are relative to it
    std::size_t entries = 0; ///< first 16-byte MP entry
    std::size_t count = 0;
    bool little_endian = false;
};

/**
 * @brief Searches JPEG header segments up to @p limit for an APP2 "MPF" tag 0xB002 MP Entry table.
 * @param image The image (or the file starting with it).
 * @param limit Header search bound, usually the image's EOI.
 */
std::optional<MpfIndex> find_mpf_index(std::span<const uint8_t> image, std::size_t limit);

/// @brief Reads a 32-bit unsigned integer from @p d at @p at in little- or big-endian order.
uint32_t read32(std::span<const uint8_t> d, std::size_t at, bool little_endian);
/// @brief Writes a 32-bit unsigned integer to @p d at @p at in little- or big-endian order.
void write32(std::span<uint8_t> d, std::size_t at, uint32_t value, bool little_endian);

/**
 * @brief One MPF secondary JPEG range (MP entry index, start offset, and byte size).
 */
struct SecondaryImage {
    std::size_t entry = 0; ///< MP entry index
    std::size_t start = 0;
    std::size_t size = 0;
};

/**
 * @brief Parsed JPEG file layout: primary end, MPF secondary images, trailing span, and IPTC trailers.
 */
struct Layout {
    std::size_t primary_end = 0;
    std::optional<MpfIndex> mpf;
    std::vector<SecondaryImage> images; ///< sorted by start
    std::size_t trailing_start = 0;     ///< end of the last image, or of the primary
    std::size_t trailers_start = 0;     ///< first byte of the stacked IPTC trailers
};

/**
 * @brief Parses primary EOI, sorted non-overlapping MPF secondary JPEGs, and stacked IPTC trailers.
 * @return std::nullopt if the first image is malformed or an MPF entry is dangling or overlapping.
 */
std::optional<Layout> parse_layout(std::span<const uint8_t> data);

/**
 * @brief Walks stacked AFCP, FotoStation, and Photo Mechanic trailers from EOF down to @p from.
 * @param from Lowest offset the trailers may start at.
 */
std::size_t metadata_trailers_start(std::span<const uint8_t> data, std::size_t from);

/// @brief Returns true if @p bytes is non-empty and consists solely of 0x00 or solely of 0xFF.
bool is_padding(std::span<const uint8_t> bytes);

/**
 * @brief Shifts absolute 32-bit offsets inside AFCP trailers when a trailer block moves to @p new_pos.
 * @param block The trailers as they will be written.
 * @param old_pos Where the block started in the original file.
 * @param new_pos Where it starts in the output.
 */
void relocate_trailers(std::span<uint8_t> block, std::size_t old_pos, std::size_t new_pos);

/// @brief Returns the span between trailing_start and trailers_start, or empty if pure padding.
std::span<const uint8_t> trailing_content(std::span<const uint8_t> data, const Layout& layout);

inline constexpr std::string_view kXmpId{"http://ns.adobe.com/xap/1.0/\0", 29};
inline constexpr std::string_view kExifId{"Exif\0\0", 6};

/// @brief Extracts the first non-empty standard XMP APP1 packet before SOS/EOI within @p limit.
std::optional<std::string> find_xmp(std::span<const uint8_t> image, std::size_t limit);

/// @brief Extracts the first APP1 "Exif\0\0" payload before SOS/EOI within @p limit, if present.
std::optional<std::vector<uint8_t>> find_exif(std::span<const uint8_t> image, std::size_t limit);

/// @brief Checks header APP11 (0xEB) segments within @p limit for a "JP" JUMBF box containing "c2pa".
bool has_c2pa_manifest(std::span<const uint8_t> image, std::size_t limit);

/// @brief Checks an image's XMP for the Apple HDR gain map URI (urn:com:apple:photo:2020:aux:hdrgainmap).
bool is_apple_gain_map(std::span<const uint8_t> image);

/**
 * @brief Builds a minimal EXIF keeping Orientation (2..8), Adobe RGB ColorSpace/R03, and Apple HDR tags.
 * @param exif The original EXIF: a TIFF stream, possibly after the "Exif\0\0" a JPEG segment starts with.
 * @return The new EXIF in the original byte order and with the original's prefix, or std::nullopt if none of
 *         these is there.
 */
std::optional<std::vector<uint8_t>> appearance_exif(std::span<const uint8_t> exif, bool apple_hdr);

/**
 * @brief Rewrites an XMP packet via pugixml keeping only hdrgm, GContainer, GCamera motion, and Apple HDR.
 * @return The reduced packet, or an empty string if nothing is left.
 */
std::string reduce_xmp(std::string_view packet);

/**
 * @brief Updates or adds Item:Length in XMP for all GContainer items matching @p semantic via pugixml.
 * @return The rewritten packet, or std::nullopt if there is no such item.
 */
std::optional<std::string> set_item_length(std::string_view packet, std::string_view semantic, uint64_t length);

/**
 * @brief GContainer Item:Semantic, Item:Mime, and Item:Length entry parsed from XMP.
 */
struct ContainerItem {
    std::string semantic;
    std::string mime;
    uint64_t length = 0;
};

/**
 * @brief Appended-media references parsed from XMP: legacy MicroVideoOffset and GContainer items.
 */
struct XmpLinks {
    std::optional<uint64_t> micro_video_offset; ///< legacy motion photo: video size, counted from the end
    std::vector<ContainerItem> items;
};

/// @brief Parses GCamera:MicroVideoOffset and GContainer Item elements from an XMP packet via pugixml.
XmpLinks parse_xmp_links(std::string_view packet);

} // namespace chisel::jpeg

#endif // CHISEL_JPEG_STRUCTURE_HPP
