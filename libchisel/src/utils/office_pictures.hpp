//
// Created by Giuseppe Francione on 27/12/26.
//

/**
 * @file office_pictures.hpp
 * @brief Finds the files held by the streams of a compound file, and puts other ones in their place.
 *
 * Word, Excel and PowerPoint 97-2003 keep pictures as the blips of OfficeArt, and tell where they
 * are and how long they are in several other places. Everything that counts the bytes of a picture
 * or points past it is found first, so that a picture of another length can take its place.
 */

#ifndef CHISEL_OFFICE_PICTURES_HPP
#define CHISEL_OFFICE_PICTURES_HPP

#include "../../include/cfbf_structure.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chisel::office {

using Bytes = std::vector<uint8_t>;
using Path = std::vector<std::u16string>;

/// @brief A 32-bit little endian field of a stream.
struct Field {
    Path stream;
    std::size_t at = 0;

    auto operator<=>(const Field&) const = default;
};

/// @brief A whole file or a zlib stream inside one of the streams.
struct Picture {
    Path stream;
    std::size_t at = 0;
    std::size_t size = 0;
    std::string_view extension{};       ///< of the file, empty for a zlib stream
    std::vector<Field> lengths{};       ///< the fields that count its bytes
};

/// @brief A field that holds a position in a stream.
struct Pointer {
    Field field;
    Path target;
};

/// @brief The records of a workbook that hold its pictures, joined into one.
struct DrawingGroup {
    std::size_t at = 0;                 ///< of the first record
    std::size_t size = 0;               ///< of what they hold
    std::size_t own = 0;                ///< how many are drawing group records, before those that continue them
};

/**
 * @brief The streams that matter, what is in them and what depends on where it is.
 *
 * The workbook of an Excel file is kept with its drawing group joined, and all positions are in
 * the streams as they are here.
 */
struct Document {
    cfbf::Streams streams;
    std::vector<Picture> pictures{};
    std::vector<Pointer> pointers{};
    std::optional<DrawingGroup> group{};
    std::vector<std::string> skipped{}; ///< why some of the streams were left alone
};

/// @brief Whether open() has a use for a stream, given its name and its first bytes.
bool is_wanted(const cfbf::Entry& entry, std::span<const uint8_t> head);

/// @brief Reads the streams that is_wanted() picked; those it can't follow to the last byte are left without pictures.
Document open(cfbf::Streams streams);

/// @brief The streams that change when each picture whose file isn't empty is replaced by it.
/// @throws std::runtime_error when a position or a length can't be kept right.
cfbf::Streams replace(const Document& document, const std::vector<Bytes>& files);

/// @brief The bytes of a picture.
std::span<const uint8_t> bytes_of(const Document& document, const Picture& picture);

} // namespace chisel::office

#endif // CHISEL_OFFICE_PICTURES_HPP
