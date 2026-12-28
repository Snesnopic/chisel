//
// Created by Giuseppe Francione on 28/12/26.
//

#ifndef CHISEL_ISO_IMAGE_HPP
#define CHISEL_ISO_IMAGE_HPP

#include <filesystem>
#include <string>

namespace chisel {

/**
 * @brief What a rebuild has to know of an ISO 9660 image beyond its entries.
 */
struct IsoImage {
    std::string obstacle; ///< what a rebuild from the entries would lose, empty when nothing
    bool joliet = false;  ///< it has a tree of Joliet names
    bool dos_names = true; ///< the names without extensions are all eight characters and three at most
};

/**
 * @brief Looks for the parts of a disc image that aren't in its files.
 *
 * Boot code, the areas consoles check, UDF, data after the volume and the
 * flags of hidden or interleaved files don't come out of an extraction.
 */
IsoImage inspect_iso(const std::filesystem::path& image);

/**
 * @brief Gives a rebuilt image the label, the other names and the dates of its source's volume.
 * @return False when a file can't be read or written.
 */
bool copy_iso_labels(const std::filesystem::path& source, const std::filesystem::path& rebuilt);

} // namespace chisel

#endif // CHISEL_ISO_IMAGE_HPP
